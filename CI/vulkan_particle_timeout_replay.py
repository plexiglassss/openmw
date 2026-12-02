#!/usr/bin/env python3
"""Replay the immutable f88 Windows partition; never emit normal-run acceptance."""
import argparse
import hashlib
import importlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
import zipfile

REPOSITORY = 'plexiglassss/openmw'
SOURCE = 'f88d8195fa61ed950092f8ffa6a9eaad498fe861'
TREE = 'a5bd5872cece7beea0b52c5579498b7cf6080327'
RUN = 46691055195
BUILD_JOB = 142798261059
FAILED_JOB = 142855191982
MANIFEST = '0574c6aac12f810cbd5af54fd5ca4fc057a79e0a877db0bc3668f3405d51cad8'
CATALOG = '8f8b7d029d245593045622621ab0be37dbbcf4a7312195868a7655c474d177b8'
PARTITION = '7b50c3c13fb72531ca09c99e7e120a08974f6dddb235341718c951b94266c6e9'
ARTIFACTS = {
    'bundle': (15519960420, 'openmw-windows-2022-vulkan-native-bundle-' + SOURCE,
        122662310, 'f4b8791bd419660b4ecab9d0d1c9ac3dff8e77e5078069b4cedcc54eaf8aff3f'),
    'original-failure': (15523333185, 'vulkan-native-part-2-' + SOURCE,
        207702, '9bd8d07599c40c03870cb10782f39b7383a87e7df7ac38c64c94a3c0db1768f0'),
}
ADDITIONS = {'.github/workflows/vulkan-particle-timeout.yml',
    'CI/vulkan_particle_timeout_replay.py', 'CI/test_vulkan_particle_timeout_replay.py',
    'CI/particle_timeline_layer.cpp', 'CI/test_particle_timeline_layer.cpp'}
SCOPE = 'DIAGNOSTIC_EXACT_WINDOWS_PARTITION_NOT_NORMAL_RUN_OR_RELEASE_ACCEPTANCE'
TARGET = 'MWRenderGpuSceneVk.particle_bounds_lag_two_frames'
NEW_PREFIX = 'MWRenderGpuSceneVk.renders_quantized_groundcover_normals'
OLD_PREFIX = 'MWRenderGpuSceneVk.averages_the_normals_at_an_edge'
COMMON_SUFFIX = ['MWRenderGpuSceneVk.' + name for name in (
    'prepasses_seeded_alpha_once', 'draws_first_person_at_the_main_count',
    'keeps_filtered_shadow_casters', 'occludes_a_depth_step', 'darkens_terrain_at_a_wall',
    'preserves_early_depth_consumers', 'ignores_single_slow_samples', 'keeps_hi_z_off_without_statistics',
    'queues_precipitation_views', 'reuses_sun_fade_states', 'batches_particle_views_exactly',
    'queues_particle_readbacks', 'retires_unresolved_particle_tail', 'stops_after_particle_failure',
    'releases_particle_root', 'draws_particles_in_every_view', 'limits_resident_particle_storage',
    'retries_particle_task_batch', 'sorts_like_bitonic_reference', 'animates_gpu_ripple_tails',
    'particle_bounds_lag_two_frames')]
FOCUSED_SCOPE = 'DIAGNOSTIC_FRESH_PROCESSES_NOT_FULL_PARTITION_OR_RELEASE_ACCEPTANCE'
OBSERVER_NAME = 'VK_LAYER_OPENMW_particle_trace'
HEADER_URL = 'https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz'
HEADER_SHA512 = 'd55c2c18da18e2adbcaa349d305f2c215842d34f020c356d0c1d87806ccb1897c38910a92f5a8b7b1be2b1e1a0dc87ad93bde6493911a9280284a5cdcbe2e776'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def save(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def read(path):
    return json.loads(path.read_text(encoding='utf-8'))


def git(root, *args):
    return subprocess.check_output(['git', *args], cwd=root, text=True).strip()


def identities(root, harness):
    require(git(root, 'rev-parse', 'HEAD') == SOURCE
        and git(root, 'rev-parse', 'HEAD^{tree}') == TREE, 'Wrong compiled-source checkout')
    git(root, 'diff', '--exit-code', 'HEAD', '--')
    commit = git(harness, 'rev-parse', 'HEAD')
    require(commit == os.environ['GITHUB_SHA'] and commit != SOURCE
        and os.environ['GITHUB_REPOSITORY'] == REPOSITORY, 'Wrong diagnostic execution identity')
    git(harness, 'diff', '--exit-code', 'HEAD', '--')
    changes = git(harness, 'diff', '--name-status', SOURCE, 'HEAD').splitlines()
    require({line.split('\t')[-1] for line in changes} == ADDITIONS
        and all(line.startswith('A\t') for line in changes), 'Unapproved diagnostic source difference')
    return {'workflow_commit': commit, 'workflow_tree': git(harness, 'rev-parse', 'HEAD^{tree}'),
        'run_id': os.environ['GITHUB_RUN_ID'], 'run_attempt': os.environ['GITHUB_RUN_ATTEMPT'],
        'repository': REPOSITORY, 'changed_paths': sorted(ADDITIONS)}


def helpers(root):
    sys.path.insert(0, str(root / 'CI'))
    gate = importlib.import_module('windows_vulkan_native')
    for module in (gate, gate.native, gate.runner, gate.strict):
        require(Path(module.__file__).resolve().parent == root / 'CI', 'Helper is not from pinned source')
    return gate


class SafeRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, url):
        require(urllib.parse.urlsplit(url).scheme == 'https', 'Non-HTTPS artifact redirect')
        result = super().redirect_request(request, fp, code, message, headers, url)
        if result and urllib.parse.urlsplit(request.full_url).netloc != urllib.parse.urlsplit(url).netloc:
            result.remove_header('Authorization')
        return result


class GitHub:
    def __init__(self):
        self.token = os.environ.get('GH_TOKEN')
        require(self.token, 'Authenticated artifact lookup required')
        self.opener = urllib.request.build_opener(SafeRedirect())

    def open(self, path):
        require(path.startswith('/repos/' + REPOSITORY + '/actions/'), 'Unexpected API path')
        request = urllib.request.Request('https://api.github.com' + path, headers={
            'Authorization': 'Bearer ' + self.token, 'Accept': 'application/vnd.github+json',
            'X-GitHub-Api-Version': '2022-11-28', 'User-Agent': 'OpenMW-particle-diagnostic'})
        return self.opener.open(request, timeout=60)

    def get(self, path):
        with self.open(path) as response:
            return json.load(response)


def authenticate(api):
    prefix = '/repos/' + REPOSITORY + '/actions/'
    run = api.get(prefix + 'runs/' + str(RUN) + '/attempts/1')
    require(run['id'] == RUN and run['head_sha'] == SOURCE and run['run_attempt'] == 1
        and run['path'] == '.github/workflows/experimental-vulkan.yml'
        and run['repository']['full_name'] == run['head_repository']['full_name'] == REPOSITORY
        and run['status'] == 'completed' and run['conclusion'] == 'failure', 'Wrong original failed run')
    jobs = {}
    for name, job_id, conclusion in [('build', BUILD_JOB, 'success'), ('partition', FAILED_JOB, 'failure')]:
        job = api.get(prefix + 'jobs/' + str(job_id))
        require(job['id'] == job_id and job['run_id'] == RUN and job['head_sha'] == SOURCE
            and job['run_attempt'] == 1 and job['status'] == 'completed'
            and job['conclusion'] == conclusion, 'Wrong original ' + name + ' job')
        jobs[name] = job
    artifacts = {}
    for name, (number, title, size, digest) in ARTIFACTS.items():
        artifact = api.get(prefix + 'artifacts/' + str(number))
        bound = artifact['workflow_run']
        require(artifact['id'] == number and artifact['name'] == title
            and artifact['size_in_bytes'] == size and artifact['digest'] == 'sha256:' + digest
            and artifact['expired'] is False and bound['id'] == RUN and bound['head_sha'] == SOURCE
            and bound['repository_id'] == run['repository']['id']
            and bound['head_repository_id'] == run['head_repository']['id'], 'Wrong ' + name + ' artifact')
        artifacts[name] = artifact
    return {'run': run, 'jobs': jobs, 'artifacts': artifacts}


def unpack(archive, destination):
    members, seen = {}, set()
    with zipfile.ZipFile(archive) as source:
        require(sum(x.file_size for x in source.infolist()) <= 2 * 1024 ** 3, 'Oversized artifact')
        for entry in source.infolist():
            require(entry.orig_filename == entry.filename, 'Archive member name was normalized')
            path, mode = PurePosixPath(entry.filename), entry.external_attr >> 16
            require(not path.is_absolute() and path.parts and '\\' not in entry.filename
                and all(p not in ('.', '..') and ':' not in p for p in path.parts)
                and entry.filename.rstrip('/') == '/'.join(path.parts), 'Unsafe archive path')
            key = entry.filename.rstrip('/').casefold()
            require(key not in seen, 'Duplicate/aliased archive member')
            seen.add(key)
            require(not stat.S_ISLNK(mode) and (not stat.S_IFMT(mode) or stat.S_ISREG(mode)
                or stat.S_ISDIR(mode)), 'Linked/special archive member')
            if entry.is_dir():
                continue
            target = destination.joinpath(*path.parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            with source.open(entry) as stream, target.open('xb') as output:
                shutil.copyfileobj(stream, output, length=1024 * 1024)
            members[entry.filename] = sha(target)
    return members


def catalog_check(ordered):
    digest = lambda value: hashlib.sha256(json.dumps(value, separators=(',', ':')).encode()).hexdigest()
    require(len(ordered) == len(set(ordered)) == 1941 and digest(ordered) == CATALOG,
        'Original full engine registration catalog changed')
    expected = ordered[2::8]
    require(len(expected) == 243 and digest(expected) == PARTITION, 'Original partition census changed')
    return expected


def verify_inputs(root, output, gate):
    bundle, original = output / 'bundle', output / 'original-failure'
    for name, (_, _, size, digest) in ARTIFACTS.items():
        archive = output / (name + '.zip')
        require(archive.stat().st_size == size and sha(archive) == digest, 'Original artifact bytes changed')
    require(sha(bundle / 'manifest.json') == MANIFEST, 'Immutable bundle manifest changed')
    manifest = read(bundle / 'manifest.json')
    source = manifest['source']
    require(manifest['schema'] == 1 and source['commit'] == SOURCE and source['tree'] == TREE
        and source['run_id'] == str(RUN) and source['run_attempt'] == '1'
        and source['repository'] == REPOSITORY, 'Wrong immutable producer identity')
    for name in gate.SOURCE_INPUTS:
        require(git(root, 'rev-parse', SOURCE + ':' + name) == source['source_blobs'][name]
            and sha(root / name) == source['source_inputs'][name], 'Pinned helper input changed: ' + name)
    require(gate.files(bundle / 'payload') == manifest['files'], 'Bundle payload changed')
    require(sha(bundle / 'CMakeCache.txt') == manifest['cmake_sha256']
        and sha(bundle / 'vulkan-package-verification.json') == manifest['package_receipt_sha256'],
        'Bundle build/package provenance changed')
    receipt = read(bundle / 'vulkan-package-verification.json')
    require(receipt['result'] == 'PASS' and receipt['commit'] == SOURCE and receipt['tree'] == TREE
        and receipt['files'] == manifest['package_files']
        and all(manifest['files'].get(n) == d for n, d in manifest['package_files'].items()),
        'Bundle differs from verified distribution')
    require(Path(manifest['source_root']).resolve() == root
        and Path(manifest['build_root']).resolve() == root / 'build', 'Compiled path differs')
    config = (bundle / 'CMakeCache.txt').read_text(encoding='utf-8')
    for key, target in [('CMAKE_HOME_DIRECTORY:INTERNAL', root), ('CMAKE_CACHEFILE_DIR:INTERNAL', root / 'build')]:
        found = re.search('^' + re.escape(key) + r'=(.+)$', config, re.M)
        require(found is not None and Path(found[1].strip()).resolve() == target, 'Compiled CMake root differs')
    require(re.search(r'^OPENMW_USE_VULKAN:BOOL=ON\s*$', config, re.M), 'Vulkan backend absent')
    for name in gate.TESTS:
        binary = bundle / 'payload' / (name + '.exe')
        gate.pe64(binary)
        require(sha(binary) == manifest['native_binaries'][name], 'Native executable changed')
    old = read(original / 'result.json')
    require(old['result'] == 'FAIL' and old['source'] == source and old['part'] == '2'
        and old['shards'] == 8 and old['bundle_sha256'] == MANIFEST, 'Original failure binding differs')
    observed = gate.files(original)
    observed.pop('result.json')
    require(observed == old['evidence_files'], 'Original failure evidence changed')
    catalog_check(read(original / 'openmw-tests-registrations.json'))
    return manifest


def prepare(root, harness, output):
    execution = identities(root, harness)
    output.mkdir(parents=True, exist_ok=False)
    api = GitHub()
    save(output / 'producer-api.json', authenticate(api))
    members = {}
    for name, (number, _, size, digest) in ARTIFACTS.items():
        archive = output / (name + '.zip')
        with api.open('/repos/' + REPOSITORY + '/actions/artifacts/' + str(number) + '/zip') as stream, archive.open('xb') as target:
            shutil.copyfileobj(stream, target, length=1024 * 1024)
        require(archive.stat().st_size == size and sha(archive) == digest, 'Artifact size/digest differs')
        members[name] = unpack(archive, output / name)
    manifest = verify_inputs(root, output, helpers(root))
    save(output / 'prepared.json', {'scope': SCOPE, 'execution': execution,
        'producer': manifest['source'], 'archive_members': members})


def validate_result(gate, root, output, row, expected):
    gate.require_run(row, 'openmw-tests', 8, '2')
    require(row['expected_cases'] == expected, 'Actual expected census differs')
    xml, log = output / 'openmw-tests.xml', output / 'openmw-tests.log'
    counts = gate.check_xml(xml, expected)
    cases = list(ET.parse(xml).getroot().iter('testcase'))
    require([gate.strict.test_name(c) for c in cases] == expected, 'Native XML execution order differs')
    started = re.findall(r'^\[ RUN      \] (\S+)', log.read_text(encoding='utf-8', errors='replace'), re.M)
    require(started == expected, 'Native log execution order differs')
    mandatory = gate.required(root)
    gate.check_required(cases, (mandatory | gate.EXTRA_REQUIRED) & set(expected), 'SDL/windows', mandatory)
    errors = []
    gate.strict.check_cases(cases, errors, {})
    gate.strict.scan_log(log, errors)
    headless = {gate.strict.test_name(c) for c in cases if gate.strict.skip_text(c) == 'Headless surface unavailable'}
    require(headless <= gate.HEADLESS, 'Unreviewed Windows headless skip')
    expected_errors = {'Unexpected skip: ' + name + ': Headless surface unavailable' for name in headless}
    require(len(errors) == len(expected_errors) and set(errors) == expected_errors, 'Strict native error: ' + str(errors))
    if headless:
        caps = (output / 'windows-vulkan-tests/vulkan-capabilities.log').read_text(encoding='utf-8')
        require(not re.search(r'VK_EXT_headless_surface\s*:\s*extension revision', caps), 'Headless skip contradicts capabilities')
    return {'counts': counts, 'raw_strict_errors': errors, 'headless_still_skipped': sorted(headless)}


def cleanup(gate, root, build, current, output):
    errors = []
    actions = [lambda: gate.native.cleanup(current / 'registry.json')]
    if (build / 'windows-gl-test-runtime.json').is_file():
        actions.append(lambda: gate.native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-Action', 'Clear', '-BuildDirectory', build], output / 'cleanup-wgl.log', root))
    for action in actions:
        try:
            action()
        except Exception as error:
            errors.append(type(error).__name__ + ': ' + str(error))
    return errors


def context(native, root, output, name):
    script = "$ErrorActionPreference='Stop'; @{ utc=(Get-Date).ToUniversalTime().ToString('o'); cpu=@(Get-CimInstance Win32_Processor | Select-Object Name,NumberOfCores,NumberOfLogicalProcessors,MaxClockSpeed,CurrentClockSpeed,LoadPercentage); machine=(Get-CimInstance Win32_ComputerSystem | Select-Object TotalPhysicalMemory,HypervisorPresent) } | ConvertTo-Json -Depth 5"
    return native.command(['pwsh', '-NoProfile', '-Command', script], output / name, root, timeout=60)


def runtime_snapshot(gate, root):
    runtime = root / 'deps/windows-vulkan-tests/software-vulkan'
    pins = {**gate.native.SDK_FILES, **gate.native.WGL_FILES, **gate.native.LVP_FILES}
    return {name: sha(runtime / name) if (runtime / name).is_file() else None for name in pins}, pins


def execute(root, harness, output):
    gate = helpers(root)
    prepared = read(output / 'prepared.json')
    execution = identities(root, harness)
    require(prepared['execution'] == execution, 'Diagnostic execution changed since preparation')
    manifest = verify_inputs(root, output, gate)
    build, result_dir = root / 'build', root / 'native-part-2'
    require(not build.exists() and not result_dir.exists(), 'Replay build/result directory is not fresh')
    shutil.copytree(output / 'bundle/payload', build)
    result_dir.mkdir()
    current = build / 'windows-vulkan-tests'
    current.mkdir()
    result = {'scope': SCOPE, 'result': 'DIAGNOSTIC_FAIL', 'producer': manifest['source'],
        'execution': execution, 'partition': '2/8', 'bundle_manifest_sha256': MANIFEST,
        'original_failure_artifact': ARTIFACTS['original-failure'][0], 'runs': [], 'errors': []}
    try:
        result['context_before'] = context(gate.native, root, result_dir, 'cpu-before.json')
        gate.native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-BuildDirectory', build, '-DepsDirectory', root / 'deps'], result_dir / 'stage-wgl.log', root)
        gate.native.stage(root, build, current)
        result['runtime_before'], runtime_pins = runtime_snapshot(gate, root)
        require(result['runtime_before'] == runtime_pins, 'Staged runtime differs from original pins')
        env = gate.native.cleaned_test_env(root, build, current)
        listing = result_dir / 'openmw-tests-registrations.log'
        gate.native.require_command([build / 'openmw-tests.exe', '--gtest_list_tests', '--gtest_color=no'], listing, build, env, 120)
        ordered = gate.native.registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
        expected = catalog_check(ordered)
        save(result_dir / 'openmw-tests-registrations.json', ordered)
        env.update(GTEST_TOTAL_SHARDS='8', GTEST_SHARD_INDEX='2', GTEST_SHARD_STATUS_FILE=str(result_dir / 'shard-ack'))
        xml, log = result_dir / 'openmw-tests.xml', result_dir / 'openmw-tests.log'
        row = gate.native.command([build / 'openmw-tests.exe', '--gtest_filter=*', '--gtest_color=no',
            '--gtest_output=xml:' + str(xml)], log, build, env, 3600)
        row.update(name='openmw-tests', expected_cases=expected, timeout_seconds=3600,
            binary_sha256=sha(build / 'openmw-tests.exe'), xml_sha256=sha(xml) if xml.exists() else None,
            log_sha256=sha(log), shard_acknowledged=(result_dir / 'shard-ack').is_file(),
            environment={k: v for k, v in env.items() if k.startswith(('GTEST_', 'VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_'))
                or k in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE')})
        result['runs'].append(row)
        save(result_dir / 'openmw-tests-run.json', row)
        shutil.copytree(current, result_dir / 'windows-vulkan-tests')
        result['validation'] = validate_result(gate, root, result_dir, row, expected)
    except Exception as error:
        result['errors'].append(type(error).__name__ + ': ' + str(error))
    finally:
        try:
            result['runtime_after'], runtime_pins = runtime_snapshot(gate, root)
            require(result['runtime_after'] == result.get('runtime_before') == runtime_pins,
                'Runtime bytes changed or staging did not finish')
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        result['errors'].extend(cleanup(gate, root, build, current, result_dir))
        try:
            result['context_after'] = context(gate.native, root, result_dir, 'cpu-after.json')
            shutil.copytree(current, result_dir / 'windows-vulkan-tests', dirs_exist_ok=True)
            gl = build / 'windows-gl-test-runtime.json'
            if gl.is_file():
                shutil.copy2(gl, result_dir / gl.name)
            require(read(current / 'registry.json')['state'] == 'restored', 'Vulkan registry was not restored')
            require(read(gl)['state'] == 'removed-before-packaging-or-after-tests', 'OpenGL runtime was not removed')
            require(all(sha(build / n) == d for n, d in manifest['files'].items()), 'Compiled input changed during replay')
            require(identities(root, harness) == execution, 'Source/execution changed during replay')
            verify_inputs(root, output, gate)
            result['inputs_revalidated'] = True
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        if not result['errors'] and 'validation' in result:
            result['result'] = 'DIAGNOSTIC_PARTITION_PASS_NOT_NORMAL_ACCEPTANCE'
        result['evidence_files'] = gate.files(result_dir)
        save(result_dir / 'diagnostic-result.json', result)
    require(result['result'] == 'DIAGNOSTIC_PARTITION_PASS_NOT_NORMAL_ACCEPTANCE',
        'Diagnostic failed; raw disposition retained in diagnostic-result.json')


def focused_plans(ordered):
    original_partition = catalog_check(ordered)
    target_index = original_partition.index(TARGET)
    require(original_partition[target_index - 21:target_index + 1] == [NEW_PREFIX] + COMMON_SUFFIX,
        'Pinned original pre-target suffix differs')
    plans = [('target-alone', [TARGET], 120),
        ('new-groundcover-prefix', [NEW_PREFIX] + COMMON_SUFFIX, 600),
        ('old-normal-prefix', [OLD_PREFIX] + COMMON_SUFFIX, 600)]
    for _, names, _ in plans:
        require(len(names) == len(set(names)) and [n for n in ordered if n in set(names)] == names,
            'Focused selection is missing, duplicated or reordered')
    return plans


def validate_focused(gate, root, folder, current, row, names, timeout):
    require(row['returncode'] == 0 and row['timed_out'] is False, 'Focused native process failed or timed out')
    require(row['timeout_seconds'] == timeout and row['expected_cases'] == names,
        'Focused deadline or selection changed')
    require(row['command'] == [str(root / 'build/openmw-tests.exe'), '--gtest_filter=' + ':'.join(names),
        '--gtest_color=no', '--gtest_output=xml:' + str(folder / 'openmw-tests.xml')],
        'Focused native command differs from exact selection')
    require(not any(k.startswith('GTEST_') for k in row['environment']), 'Focused process unexpectedly sharded')
    counts = gate.check_xml(folder / 'openmw-tests.xml', names)
    cases = list(ET.parse(folder / 'openmw-tests.xml').getroot().iter('testcase'))
    require([gate.strict.test_name(c) for c in cases] == names, 'Focused XML order differs')
    log = folder / 'openmw-tests.log'
    started = re.findall(r'^\[ RUN      \] (\S+)', log.read_text(encoding='utf-8', errors='replace'), re.M)
    require(started == names, 'Focused log order differs')
    mandatory = gate.required(root)
    gate.check_required(cases, ((mandatory | gate.EXTRA_REQUIRED) & set(names)) | {TARGET},
        'SDL/windows', mandatory)
    errors = []
    gate.strict.check_cases(cases, errors, {})
    gate.strict.scan_log(log, errors)
    headless = {gate.strict.test_name(c) for c in cases if gate.strict.skip_text(c) == 'Headless surface unavailable'}
    require(headless <= gate.HEADLESS, 'Unreviewed focused headless skip')
    expected_errors = {'Unexpected skip: ' + name + ': Headless surface unavailable' for name in headless}
    require(len(errors) == len(expected_errors) and set(errors) == expected_errors,
        'Focused strict native error: ' + str(errors))
    if headless:
        caps = (current / 'vulkan-capabilities.log').read_text(encoding='utf-8')
        require(not re.search(r'VK_EXT_headless_surface\s*:\s*extension revision', caps),
            'Focused headless skip contradicts capabilities')
    return {'counts': counts, 'raw_strict_errors': errors, 'headless_still_skipped': sorted(headless)}


def focused_process(gate, root, current, results, base_env, plan):
    name, names, timeout = plan
    folder = results / name
    folder.mkdir()
    private = root / 'particle-isolated-caches' / name
    for child in ('tmp', 'mesa', 'xdg'):
        (private / child).mkdir(parents=True, exist_ok=False)
    (folder / 'shader-dump').mkdir()
    env = dict(base_env, TMP=str(private / 'tmp'), TEMP=str(private / 'tmp'), TMPDIR=str(private / 'tmp'),
        MESA_SHADER_CACHE_DIR=str(private / 'mesa'), XDG_CACHE_HOME=str(private / 'xdg'),
        OPENMW_TEST_SHADER_DUMP_DIR=str(folder / 'shader-dump'), OPENMW_SHADER_DUMP_DIR=str(folder / 'shader-dump'))
    require(not any(k.startswith('GTEST_') for k in env), 'Unexpected inherited GoogleTest control')
    xml, log = folder / 'openmw-tests.xml', folder / 'openmw-tests.log'
    command = [str(root / 'build/openmw-tests.exe'), '--gtest_filter=' + ':'.join(names),
        '--gtest_color=no', '--gtest_output=xml:' + str(xml)]
    row = {'scope': FOCUSED_SCOPE, 'name': name, 'result': 'DIAGNOSTIC_FAIL', 'command': command,
        'expected_cases': names, 'timeout_seconds': timeout, 'returncode': None, 'timed_out': False,
        'binary_sha256': sha(root / 'build/openmw-tests.exe'), 'cache_before': gate.files(private),
        'environment': {k: v for k, v in env.items() if k.startswith(('GTEST_', 'VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_'))
            or k in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE', 'TMP', 'TEMP', 'TMPDIR',
                'MESA_SHADER_CACHE_DIR', 'XDG_CACHE_HOME')}}
    try:
        require(not row['cache_before'], 'Focused process caches were not empty')
        row.update(gate.native.command(command, log, root / 'build', env, timeout))
        save(folder / 'process.json', row)
        row['validation'] = validate_focused(gate, root, folder, current, row, names, timeout)
        row['result'] = 'DIAGNOSTIC_FOCUSED_PASS_NOT_NORMAL_ACCEPTANCE'
    except Exception as error:
        row['exception'] = type(error).__name__ + ': ' + str(error)
    finally:
        row['xml_sha256'] = sha(xml) if xml.is_file() else None
        row['log_sha256'] = sha(log) if log.is_file() else None
        try:
            row['cache_after'] = gate.files(private)
        except Exception as error:
            row['result'] = 'DIAGNOSTIC_FAIL'
            row['cache_error'] = type(error).__name__ + ': ' + str(error)
        save(folder / 'process.json', row)
    return row


def execute_focused(root, harness, output):
    gate = helpers(root)
    execution = identities(root, harness)
    require(read(output / 'prepared.json')['execution'] == execution, 'Focused execution differs from preparation')
    manifest = verify_inputs(root, output, gate)
    build, results = root / 'build', root / 'native-isolated-controls'
    require(not build.exists() and not results.exists(), 'Focused build/result directory is not fresh')
    shutil.copytree(output / 'bundle/payload', build)
    results.mkdir()
    current = build / 'windows-vulkan-tests'
    current.mkdir()
    result = {'scope': FOCUSED_SCOPE, 'result': 'DIAGNOSTIC_FAIL', 'producer': manifest['source'],
        'execution': execution, 'bundle_manifest_sha256': MANIFEST, 'runs': [], 'errors': [],
        'limitations': ['Selected fresh processes do not replace the original failed full partition.',
            'All renderer waits and overlapping particle frames remain unchanged.',
            'Only the selected cases and fresh cache/process boundary differ from the original full execution.']}
    try:
        result['context_before'] = context(gate.native, root, results, 'cpu-before.json')
        gate.native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-BuildDirectory', build, '-DepsDirectory', root / 'deps'], results / 'stage-wgl.log', root)
        gate.native.stage(root, build, current)
        result['runtime_before'], pins = runtime_snapshot(gate, root)
        require(result['runtime_before'] == pins, 'Focused staged runtime differs from original pins')
        env = gate.native.cleaned_test_env(root, build, current)
        listing = results / 'openmw-tests-registrations.log'
        gate.native.require_command([build / 'openmw-tests.exe', '--gtest_list_tests', '--gtest_color=no'],
            listing, build, env, 120)
        ordered = gate.native.registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
        save(results / 'openmw-tests-registrations.json', ordered)
        plans = focused_plans(ordered)
        save(results / 'selected-processes.json', [{'name': n, 'expected_cases': c, 'timeout_seconds': t}
            for n, c, t in plans])
        for plan in plans:
            if result['runs'] and result['runs'][0]['result'] != 'DIAGNOSTIC_FOCUSED_PASS_NOT_NORMAL_ACCEPTANCE':
                result['followups_not_run'] = 'The fresh target-only process did not pass.'
                break
            row = focused_process(gate, root, current, results, env, plan)
            result['runs'].append(row)
        require(all(r['result'] == 'DIAGNOSTIC_FOCUSED_PASS_NOT_NORMAL_ACCEPTANCE' for r in result['runs']),
            'One or more selected native processes failed; all raw outcomes retained')
    except Exception as error:
        result['errors'].append(type(error).__name__ + ': ' + str(error))
    finally:
        try:
            result['runtime_after'], pins = runtime_snapshot(gate, root)
            require(result['runtime_after'] == result.get('runtime_before') == pins, 'Focused runtime input changed')
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        result['errors'].extend(cleanup(gate, root, build, current, results))
        try:
            result['context_after'] = context(gate.native, root, results, 'cpu-after.json')
            shutil.copytree(current, results / 'windows-vulkan-tests', dirs_exist_ok=True)
            gl = build / 'windows-gl-test-runtime.json'
            if gl.is_file():
                shutil.copy2(gl, results / gl.name)
            require(read(current / 'registry.json')['state'] == 'restored', 'Focused Vulkan registry was not restored')
            require(read(gl)['state'] == 'removed-before-packaging-or-after-tests', 'Focused OpenGL runtime remains')
            require(all(sha(build / n) == d for n, d in manifest['files'].items()), 'Focused compiled input changed')
            require(identities(root, harness) == execution, 'Focused source/execution changed')
            verify_inputs(root, output, gate)
            result['inputs_revalidated'] = True
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        if not result['errors'] and len(result['runs']) == 3:
            result['result'] = 'DIAGNOSTIC_SELECTED_PROCESSES_PASS_NOT_NORMAL_ACCEPTANCE'
        result['evidence_files'] = gate.files(results)
        save(results / 'diagnostic-result.json', result)
    require(result['result'] == 'DIAGNOSTIC_SELECTED_PROCESSES_PASS_NOT_NORMAL_ACCEPTANCE',
        'Focused diagnostic failed; raw disposition retained in diagnostic-result.json')


def trace_readback(path, mode, require_pinned=True):
    require(mode in ('full', 'fake-driver', 'smoke', 'dll-lifetimes'), 'Unknown trace validation mode')
    require(path.stat().st_size <= 32 * 1024 * 1024, 'Observer output exceeded its total byte cap')
    rows = [json.loads(line) for line in path.read_text(encoding='utf-8').splitlines()]
    require(rows and rows[0]['event'] == 'trace_start' and rows[-1]['event'] == 'trace_end', 'Incomplete trace session')
    require(sum(r['event'] == 'trace_start' for r in rows) == sum(r['event'] == 'trace_end' for r in rows) == 1,
        'Trace session was reset or appended ambiguously')
    require(rows[0]['schema'] == 1 and rows[0]['max_bytes'] == 32 * 1024 * 1024
        and rows[0]['passive'] is True and rows[0]['sampler'] is False
        and rows[0]['extra_waits_or_counter_queries'] == 0 and rows[-1]['complete'] is True,
        'Trace is incomplete or added active Vulkan observations')
    require(not require_pinned or rows[0]['module_pinned'] is True, 'Observer module is not retained across instance lifetimes')
    require(not require_pinned or rows[0]['local_timezone_available'] is True, 'Native XML local-time offset is unknown')
    events = rows[1:-1]
    require([r.get('sequence') for r in events] == list(range(1, len(events) + 1))
        and rows[-1]['events'] == len(events), 'Trace event sequence/count differs')
    require(not any(r['event'] in ('trace_truncated', 'array_truncated', 'observer_error') for r in events),
        'Observer omitted or failed to record events')
    enters = {r['call']: r for r in events if r['event'] in ('submit', 'wait', 'idle_wait')}
    exits = {r['call']: r for r in events if r['event'] == 'call_return'}
    require(len(enters) == sum(r['event'] in ('submit', 'wait', 'idle_wait') for r in events)
        and len(exits) == sum(r['event'] == 'call_return' for r in events) and set(enters) == set(exits),
        'Missing/duplicate original call entry or return')
    for number, row in exits.items():
        require(row['sequence'] > enters[number]['sequence'] and row['api'] == enters[number]['api']
            and row['actual_device_lost'] == (row['result'] == -4),
            'Original Vulkan result was mislabeled')
    for row in events:
        if row['event'] == 'submit':
            require(row['count'] == len(row['submits']), 'Submission array incomplete')
            for entry in row['submits']:
                require(all(entry[k + '_count'] == len(entry[k + 's']) for k in ('wait', 'command', 'signal')),
                    'Submission dependencies/commands incomplete')
        if row['event'] == 'wait':
            require(row['count'] == len(row['semaphores']), 'Wait semaphore array incomplete')
    counts = {name: sum(r['event'] == name for r in events) for name in {r['event'] for r in events}}
    require(counts.get('instance_create', 0) > 0 and counts.get('instance_destroy', 0) > 0, 'Layer did not observe real instance lifetimes')
    if mode == 'dll-lifetimes':
        require(counts.get('instance_create') == counts.get('instance_destroy') == 2, 'Both DLL reference lifetimes were not retained')
    else:
        require(all(counts.get(n, 0) > 0 for n in ('device_create', 'device_destroy', 'queue', 'submit', 'counter', 'idle_wait')),
            'Layer did not observe device/queue/timeline/idle dispatch')
        names = {r['name'] for r in events if r['event'] == 'object_name'}
        require('frame timeline' in names and any(n.startswith('frame commands ') for n in names), 'Frame names/mappings missing')
    if mode in ('full', 'fake-driver'):
        require(any(r['event'] == 'wait' and r['timeout_ns'] == 5000000000 for r in events), 'Original five-second waits absent')
    timeouts = []
    for number, row in exits.items():
        entry = enters[number]
        if entry['event'] != 'wait' or entry['timeout_ns'] == 0 or row['result'] != 2:
            continue
        semaphores = {s['semaphore']['handle'] for s in entry['semaphores']}
        timeouts.append({'entry': entry, 'return': row,
            'subsequent_application_counters': [r for r in events if r['event'] == 'counter'
                and r['device'] == entry['device'] and r['semaphore']['handle'] in semaphores and r['sequence'] > row['sequence']][:4],
            'subsequent_idle_returns': [r for r in events if r['event'] == 'call_return'
                and r['api'] in ('vkDeviceWaitIdle', 'vkQueueWaitIdle') and enters[r['call']]['device'] == entry['device']
                and r['sequence'] > row['sequence']][:2]})
    return {'scope': 'PASSIVE_TRACE_COMPLETENESS_NOT_NATIVE_TEST_ACCEPTANCE', 'sha256': sha(path),
        'bytes': path.stat().st_size, 'header': rows[0], 'counts': counts, 'timeouts': timeouts,
        'limits': ['Last observed counters are prior application queries, not fresh wait-entry or timeout queries.',
            'Subsequent application counter calls occur after the timeout-only OS snapshot; they are not values at timeout.',
            'Logging and timeout-only OS observations can change host scheduling.',
            'Trace timestamps use the captured wall/monotonic anchor; native XML retains case timestamps separately.']}


def observer_manifest(library):
    # The Vulkan loader reads implementation_version as a JSON string.
    # A numeric 1 silently excludes the layer from the actual call chain.
    return {'file_format_version': '1.2.0', 'layer': {
        'name': OBSERVER_NAME, 'type': 'GLOBAL', 'library_path': str(library),
        'api_version': '1.4.357', 'implementation_version': '1',
        'description': 'Diagnostic passive queue and timeline observation; no extra GPU waits or counter queries',
        'functions': {'vkNegotiateLoaderLayerInterfaceVersion': 'vkNegotiateLoaderLayerInterfaceVersion'}}}


def build_observer(root, harness):
    execution = identities(root, harness)
    gate = helpers(root)
    folder = root / 'particle-observer'
    folder.mkdir()
    binding = {'scope': 'DIAGNOSTIC_OBSERVER_BUILD_AND_CPU_CONTROLS_NOT_NATIVE_ACCEPTANCE',
        'execution': execution, 'result': 'FAIL', 'commands': []}
    try:
        require(os.environ.get('VSCMD_ARG_TGT_ARCH') == 'x64', 'Observer requires the selected x64 MSVC environment')
        cmake = (root / 'cmake/OpenMWVulkan.cmake').read_text(encoding='utf-8')
        require(HEADER_URL in cmake and HEADER_SHA512 in cmake, 'Header pin differs from compiled source')
        archive = folder / 'vulkan-headers.tar.gz'
        with urllib.request.urlopen(HEADER_URL, timeout=120) as source, archive.open('xb') as target:
            shutil.copyfileobj(source, target)
        with archive.open('rb') as stream:
            require(hashlib.file_digest(stream, 'sha512').hexdigest() == HEADER_SHA512, 'Observer header archive differs')
        with tarfile.open(archive) as source:
            source.extractall(folder / 'headers', filter='data')
        headers = folder / 'headers/Vulkan-Headers-1.4.357/include'
        common = ['cl', '/nologo', '/O2', '/EHsc', '/std:c++17', '/W4', '/WX', '/D_CRT_SECURE_NO_WARNINGS',
            '/UNDEBUG', '/I' + str(headers)]
        binding['compiler'] = str(Path(shutil.which('cl')).resolve())
        binding['compiler_version'] = gate.native.command(['cl', '/Bv'], folder / 'compiler-version.log', folder, timeout=30)
        for name, command in [
            ('layer-compile', common + ['/LD', str(harness / 'CI/particle_timeline_layer.cpp'), '/Fe:particle_observer.dll', '/link', '/MACHINE:X64', '/EXPORT:vkNegotiateLoaderLayerInterfaceVersion']),
            ('control-compile', common + [str(harness / 'CI/test_particle_timeline_layer.cpp'), '/Fe:observer-controls.exe', '/link', '/MACHINE:X64']),
            ('exports', ['dumpbin', '/exports', folder / 'particle_observer.dll']),
            ('imports', ['dumpbin', '/imports', folder / 'particle_observer.dll']),
            ('fake-driver', [folder / 'observer-controls.exe', folder / 'fake-driver.jsonl']),
            ('byte-cap', [folder / 'observer-controls.exe', folder / 'byte-cap.jsonl', '--cap']),
            ('dll-lifetimes', [folder / 'observer-controls.exe', folder / 'dll-lifetimes.jsonl', folder / 'particle_observer.dll'])]:
            row = gate.native.command(command, folder / (name + '.log'), folder, timeout=120)
            binding['commands'].append(dict(row, name=name))
            require(row['returncode'] == 0 and row['timed_out'] is False, 'Observer build/control failed: ' + name)
        for name in ('particle_observer.dll', 'observer-controls.exe'):
            gate.pe64(folder / name)
        require('vulkan-1.dll' not in (folder / 'imports.log').read_text().lower(), 'Observer unexpectedly links a Vulkan loader')
        exports = (folder / 'exports.log').read_text()
        require(all(n in exports for n in ('vkNegotiateLoaderLayerInterfaceVersion', 'vkGetInstanceProcAddr', 'vkGetDeviceProcAddr')),
            'Observer loader exports absent')
        binding['fake_driver'] = trace_readback(folder / 'fake-driver.jsonl', 'fake-driver')
        binding['dll_lifetimes'] = trace_readback(folder / 'dll-lifetimes.jsonl', 'dll-lifetimes')
        capped = folder / 'byte-cap.jsonl'
        cap_rows = [json.loads(line) for line in capped.read_text().splitlines()]
        require(capped.stat().st_size <= 32 * 1024 * 1024 and cap_rows[-1]['event'] == 'trace_end'
            and cap_rows[-1]['complete'] is False and sum(r['event'] == 'trace_truncated' for r in cap_rows) == 1,
            'Observer output cap did not retain an incomplete terminal state')
        binding['byte_cap'] = {'bytes': capped.stat().st_size, 'sha256': sha(capped), 'complete': False}
        save(folder / 'VkLayer_openmw_particle_trace.json', observer_manifest(folder / 'particle_observer.dll'))
        binding['files'] = {name: sha(folder / name) for name in ('particle_observer.dll', 'observer-controls.exe',
            'VkLayer_openmw_particle_trace.json', 'vulkan-headers.tar.gz')}
        binding['sources'] = {name: sha(harness / name) for name in ('CI/particle_timeline_layer.cpp', 'CI/test_particle_timeline_layer.cpp')}
        binding['header_files'] = gate.files(headers)
        binding['result'] = 'PASS_BUILD_CONTROLS_ONLY'
    finally:
        save(folder / 'build-binding.json', binding)


def register_observer(manifest, receipt):
    import winreg
    key = r'SOFTWARE\Khronos\Vulkan\ExplicitLayers'
    value = str(manifest.resolve())
    with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, key, 0,
            winreg.KEY_READ | winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
        try:
            previous, kind = winreg.QueryValueEx(handle, value)
        except FileNotFoundError:
            previous, kind = None, None
        state = {'state': 'planned', 'entries': [{'key': key, 'value': value, 'previous': previous, 'kind': kind}]}
        save(receipt, state)
        winreg.SetValueEx(handle, value, 0, winreg.REG_DWORD, 0)
    state['state'] = 'registered'
    save(receipt, state)


def check_observer(root, harness, gate, execution):
    folder = root / 'particle-observer'
    binding = read(folder / 'build-binding.json')
    require(binding['result'] == 'PASS_BUILD_CONTROLS_ONLY' and binding['execution'] == execution, 'Observer producer differs')
    require(all(sha(folder / n) == d for n, d in binding['files'].items())
        and all(sha(harness / n) == d for n, d in binding['sources'].items()), 'Observer bytes changed')
    require(gate.files(folder / 'headers/Vulkan-Headers-1.4.357/include') == binding['header_files'], 'Observer headers changed')
    return binding


def execute_observed(root, harness, output):
    gate = helpers(root)
    execution = identities(root, harness)
    require(read(output / 'prepared.json')['execution'] == execution, 'Observed execution differs from preparation')
    manifest = verify_inputs(root, output, gate)
    observer = root / 'particle-observer'
    binding = check_observer(root, harness, gate, execution)
    build, results = root / 'build', root / 'native-part-2'
    require(not build.exists() and not results.exists(), 'Observed build/result directory is not fresh')
    shutil.copytree(output / 'bundle/payload', build)
    results.mkdir()
    current = build / 'windows-vulkan-tests'
    current.mkdir()
    result = {'scope': 'DIAGNOSTIC_PASSIVE_OBSERVED_FULL_PARTITION_NOT_NORMAL_ACCEPTANCE',
        'result': 'DIAGNOSTIC_FAIL', 'producer': manifest['source'], 'execution': execution,
        'bundle_manifest_sha256': MANIFEST, 'observer_build_binding_sha256': sha(observer / 'build-binding.json'),
        'runs': [], 'errors': []}
    try:
        result['context_before'] = context(gate.native, root, results, 'cpu-before.json')
        gate.native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-BuildDirectory', build, '-DepsDirectory', root / 'deps'], results / 'stage-wgl.log', root)
        gate.native.stage(root, build, current)
        result['runtime_before'], pins = runtime_snapshot(gate, root)
        require(result['runtime_before'] == pins, 'Observed runtime differs from original pins')
        base_env = gate.native.cleaned_test_env(root, build, current)
        listing = results / 'openmw-tests-registrations.log'
        gate.native.require_command([build / 'openmw-tests.exe', '--gtest_list_tests', '--gtest_color=no'], listing, build, base_env, 120)
        ordered = gate.native.registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
        expected = catalog_check(ordered)
        save(results / 'openmw-tests-registrations.json', ordered)
        register_observer(observer / 'VkLayer_openmw_particle_trace.json', results / 'observer-registry.json')
        env = dict(base_env, VK_LAYER_PATH=str(observer) + os.pathsep + base_env['VK_LAYER_PATH'],
            VK_INSTANCE_LAYERS=OBSERVER_NAME, OPENMW_PARTICLE_TRACE_FILE=str(results / 'timeline.jsonl'))
        result['observer_environment_changes'] = {k: {'original': base_env.get(k), 'observed': v}
            for k, v in env.items() if base_env.get(k) != v}
        # Actual loader smoke uses an immutable empty-frame test, in a separate child and private caches.
        smoke = results / 'loader-smoke'
        smoke.mkdir()
        private = observer / 'smoke-private'
        for name in ('tmp', 'mesa', 'xdg'):
            (private / name).mkdir(parents=True)
        require(not gate.files(private), 'Loader smoke cache is not empty')
        smoke_env = dict(env, TMP=str(private / 'tmp'), TEMP=str(private / 'tmp'), TMPDIR=str(private / 'tmp'),
            MESA_SHADER_CACHE_DIR=str(private / 'mesa'), XDG_CACHE_HOME=str(private / 'xdg'),
            OPENMW_PARTICLE_TRACE_FILE=str(smoke / 'timeline.jsonl'),
            OPENMW_TEST_SHADER_DUMP_DIR=str(smoke / 'shader-dump'), OPENMW_SHADER_DUMP_DIR=str(smoke / 'shader-dump'))
        (smoke / 'shader-dump').mkdir()
        smoke_case = 'VulkanFrame.submits_ten_empty_frames'
        smoke_row = gate.native.command([build / 'components-tests.exe', '--gtest_filter=' + smoke_case, '--gtest_color=no',
            '--gtest_output=xml:' + str(smoke / 'components.xml')], smoke / 'components.log', build, smoke_env, 120)
        smoke_row.update(binary_sha256=sha(build / 'components-tests.exe'), timeout_seconds=120,
            scope='ACTUAL_LOADER_SMOKE_ONLY_NOT_ENGINE_PARTITION', private_cache_before={},
            private_cache_after=gate.files(private), environment={k: smoke_env[k] for k in
                ('TMP', 'TEMP', 'TMPDIR', 'MESA_SHADER_CACHE_DIR', 'XDG_CACHE_HOME', 'VK_LAYER_PATH', 'VK_INSTANCE_LAYERS', 'OPENMW_PARTICLE_TRACE_FILE')})
        save(smoke / 'process.json', smoke_row)
        require(smoke_row['returncode'] == 0 and smoke_row['timed_out'] is False, 'Actual observer loader smoke failed')
        smoke_counts = gate.check_xml(smoke / 'components.xml', [smoke_case])
        require(smoke_counts['completed'] == 1 and smoke_counts['skipped'] == 0, 'Loader smoke did not execute')
        smoke_errors = []
        gate.strict.scan_log(smoke / 'components.log', smoke_errors)
        require(not smoke_errors, 'Loader smoke validation failed: ' + str(smoke_errors))
        result['loader_smoke'] = trace_readback(smoke / 'timeline.jsonl', 'smoke')
        save(smoke / 'trace-readback.json', result['loader_smoke'])
        # Full process keeps the original TEMP/cache policy, partition/filter and 3600s deadline.
        env.update(GTEST_TOTAL_SHARDS='8', GTEST_SHARD_INDEX='2', GTEST_SHARD_STATUS_FILE=str(results / 'shard-ack'))
        xml, log = results / 'openmw-tests.xml', results / 'openmw-tests.log'
        row = gate.native.command([build / 'openmw-tests.exe', '--gtest_filter=*', '--gtest_color=no',
            '--gtest_output=xml:' + str(xml)], log, build, env, 3600)
        row.update(name='openmw-tests', expected_cases=expected, timeout_seconds=3600,
            binary_sha256=sha(build / 'openmw-tests.exe'), xml_sha256=sha(xml) if xml.is_file() else None,
            log_sha256=sha(log), shard_acknowledged=(results / 'shard-ack').is_file(),
            environment={k: v for k, v in env.items() if k.startswith(('GTEST_', 'VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_', 'OPENMW_PARTICLE_'))
                or k in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE', 'TMP', 'TEMP', 'TMPDIR', 'MESA_SHADER_CACHE_DIR', 'XDG_CACHE_HOME')})
        result['runs'].append(row)
        save(results / 'openmw-tests-run.json', row)
        shutil.copytree(current, results / 'windows-vulkan-tests')
        result['validation'] = validate_result(gate, root, results, row, expected)
    except Exception as error:
        result['errors'].append(type(error).__name__ + ': ' + str(error))
    finally:
        if (results / 'timeline.jsonl').is_file():
            try:
                result['trace'] = trace_readback(results / 'timeline.jsonl', 'full')
                save(results / 'trace-readback.json', result['trace'])
            except Exception as error:
                result['errors'].append('Trace: ' + type(error).__name__ + ': ' + str(error))
        try:
            result['runtime_after'], pins = runtime_snapshot(gate, root)
            require(result['runtime_after'] == result.get('runtime_before') == pins, 'Observed runtime changed')
            check_observer(root, harness, gate, execution)
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        # The observer, ordinary registry and WGL restorations are independent attempts.
        try:
            gate.native.cleanup(results / 'observer-registry.json')
        except Exception as error:
            result['errors'].append('Observer cleanup: ' + type(error).__name__ + ': ' + str(error))
        result['errors'].extend(cleanup(gate, root, build, current, results))
        try:
            result['context_after'] = context(gate.native, root, results, 'cpu-after.json')
            shutil.copytree(current, results / 'windows-vulkan-tests', dirs_exist_ok=True)
            gl = build / 'windows-gl-test-runtime.json'
            if gl.is_file(): shutil.copy2(gl, results / gl.name)
            require(read(current / 'registry.json')['state'] == 'restored'
                and read(results / 'observer-registry.json')['state'] == 'restored', 'Observed registry remains')
            require(read(gl)['state'] == 'removed-before-packaging-or-after-tests', 'Observed WGL runtime remains')
            require(all(sha(build / n) == d for n, d in manifest['files'].items()), 'Observed compiled input changed')
            require(identities(root, harness) == execution, 'Observed source/execution changed')
            verify_inputs(root, output, gate)
            result['inputs_revalidated'] = True
        except Exception as error:
            result['errors'].append(type(error).__name__ + ': ' + str(error))
        if not result['errors'] and 'validation' in result and 'trace' in result:
            result['result'] = 'DIAGNOSTIC_OBSERVED_PARTITION_PASS_NOT_NORMAL_ACCEPTANCE'
        result['evidence_files'] = gate.files(results)
        save(results / 'diagnostic-result.json', result)
    require(result['result'] == 'DIAGNOSTIC_OBSERVED_PARTITION_PASS_NOT_NORMAL_ACCEPTANCE',
        'Observed diagnostic failed; original result and trace retained')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('prepare', 'run', 'run-isolated', 'build-observer', 'run-observed'))
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--harness', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    require(os.name == 'nt', 'This replay requires its actual Windows runner')
    if args.action == 'build-observer':
        build_observer(args.source.resolve(), args.harness.resolve())
        return
    function = {'prepare': prepare, 'run': execute, 'run-isolated': execute_focused, 'run-observed': execute_observed}[args.action]
    function(args.source.resolve(), args.harness.resolve(), args.output.resolve())


if __name__ == '__main__':
    main()
