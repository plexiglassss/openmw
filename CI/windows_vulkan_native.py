#!/usr/bin/env python3
"""Execute one exact Windows native partition, then verify full cross-platform evidence."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

import check_vulkan_tests as strict
import run_vulkan_tests as runner
import setup_windows_vulkan_tests as native

SHARDS = 8
PARTS = ['other'] + [str(i) for i in range(SHARDS)]
TESTS = ('components-tests', 'openmw-tests', 'openmw-cs-tests')
HEADLESS = {
    'MWRenderGpuSceneVk.discards_terminal_particle_state',
    'MWRenderGpuSceneVk.drains_frames_before_stop',
    'MWRenderGpuSceneVk.retains_failed_particle_detach',
    'MWRenderGpuSceneVk.queues_particle_readbacks',
    'MWRenderGpuSceneVk.stops_after_particle_failure',
    'MWRenderGpuSceneVk.hung_readback_loses_device',
    'MWRenderGpuSceneVk.retries_weather_particle_handoff',
}
EXTRA_REQUIRED = {
    'VulkanLayers.a_profile_constrains_what_the_probe_reads',
    'VulkanLayers.the_floor_refuses_a_push_descriptor',
    'VulkanSwapchain.suspends_when_no_image_is_free',
}
SOURCE_INPUTS = ('CI/windows_vulkan_native.py', 'CI/setup_windows_vulkan_tests.py',
    'CI/setup_windows_gl_tests.ps1', 'CI/check_vulkan_tests.py', 'CI/run_vulkan_tests.py',
    'custom/vulkan/required-runtime-tests.json')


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


def files(root):
    result = {}
    folded = set()
    for path in sorted(root.rglob('*')):
        require(not path.is_symlink(), 'Symbolic link in native artifact: ' + str(path))
        if path.is_file():
            name = path.relative_to(root).as_posix()
            require(name.casefold() not in folded, 'Ambiguous Windows artifact path')
            folded.add(name.casefold())
            result[name] = sha(path)
    return result


def identity(root):
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, text=True).strip()
    tree = subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=root, text=True).strip()
    require(commit == os.environ['GITHUB_SHA'], 'Checkout differs from workflow source')
    subprocess.run(['git', 'diff', '--exit-code', 'HEAD', '--'], cwd=root, check=True)
    return {'commit': commit, 'tree': tree, 'run_id': os.environ['GITHUB_RUN_ID'],
        'run_attempt': os.environ['GITHUB_RUN_ATTEMPT'], 'repository': os.environ['GITHUB_REPOSITORY'],
        'source_blobs': {name: subprocess.check_output(['git', 'rev-parse', commit + ':' + name],
            cwd=root, text=True).strip() for name in SOURCE_INPUTS},
        'source_inputs': {name: sha(root / name) for name in SOURCE_INPUTS}}


def pe64(path):
    with path.open('rb') as stream:
        require(stream.read(2) == b'MZ', 'Not a PE: ' + str(path))
        stream.seek(0x3c)
        offset = struct.unpack('<I', stream.read(4))[0]
        stream.seek(offset)
        require(stream.read(4) == b'PE\0\0' and struct.unpack('<H', stream.read(2))[0] == 0x8664,
            'Native module is not x64: ' + str(path))


def check_xml(path, expected):
    report = ET.parse(path).getroot()
    cases = list(report.iter('testcase'))
    names = [strict.test_name(c) for c in cases]
    require(len(names) == len(set(names)) == len(expected) == int(report.get('tests', '-1'))
        and set(names) == set(expected), 'Missing, extra or duplicate native identities: ' + str(path))
    for node in report.iter():
        if node.tag in ('testsuite', 'testsuites'):
            require(all(int(node.get(k, '0')) == 0 for k in ('failures', 'errors', 'disabled')),
                'XML suite reports unsuccessful cases: ' + str(path))
    for c in cases:
        require(c.get('status') == 'run' and all(c.find(t) is None for t in ('failure', 'error')),
            'Native case failed or did not run: ' + strict.test_name(c))
        require((c.get('result') == 'completed' and c.find('skipped') is None)
            or (c.get('result') == 'skipped' and c.find('skipped') is not None),
            'Invalid completion state: ' + strict.test_name(c))
    return {'reported': len(cases), 'completed': sum(c.get('result') == 'completed' for c in cases),
        'skipped': sum(c.get('result') == 'skipped' for c in cases), 'sha256': sha(path)}


def require_run(row, name, total=None, index=None):
    require(row.get('name') == name and row.get('returncode') == 0 and row.get('timed_out') is False,
        'Native process failed or timed out: ' + name)
    command = row.get('command', [])
    require('--gtest_filter=*' in command and '--gtest_color=no' in command,
        'Native process filter/options changed: ' + name)
    require(Path(command[0]).name.lower() == name + '.exe', 'Unexpected native binary: ' + name)
    require(row.get('timeout_seconds') == 3600, 'Native process timeout changed')
    env = row.get('environment', {})
    if total is None:
        require(not any(k.startswith('GTEST_') for k in env), 'Full suite unexpectedly sharded/filtered')
    else:
        require(env.get('GTEST_TOTAL_SHARDS') == str(total) and env.get('GTEST_SHARD_INDEX') == str(index),
            'Wrong GTest partition')
        require(row.get('shard_acknowledged') is True, 'GTest did not acknowledge sharding')


def required(root):
    names = read(root / 'custom/vulkan/required-runtime-tests.json')['required_tests']
    require(names and len(names) == len(set(names)), 'Empty or duplicated mandatory manifest')
    return set(names)


def check_required(cases, names, surface, surface_names=None):
    by_name = {strict.test_name(c): c for c in cases}
    require(names <= set(by_name), 'Missing mandatory registrations: ' + str(sorted(names - set(by_name))))
    for name in names:
        case = by_name[name]
        require(case.get('result') == 'completed' and case.find('skipped') is None,
            'Mandatory native test did not complete: ' + name)
        if name.startswith('VulkanSwapchain.') and (surface_names is None or name in surface_names):
            witnesses = [p.get('value') for p in case.findall('properties/property')
                if p.get('name') == 'swapchain_surface']
            require(witnesses == [surface], 'Required test did not use actual ' + surface + ': ' + name)


def make_bundle(root, build, install, output):
    bound = identity(root)
    receipt = read(build / 'vulkan-package-verification.json')
    require(receipt['result'] == 'PASS' and receipt['commit'] == bound['commit']
        and receipt['tree'] == bound['tree'], 'Fresh package verification is not bound to this source')
    require(files(install) == receipt['files'], 'Installed package changed after verification')
    require(not output.exists(), 'Refusing to overwrite native bundle')
    payload = output / 'payload'
    shutil.copytree(install, payload)
    for path in list(build.glob('*.dll')) + [build / (name + '.exe') for name in TESTS]:
        require(path.is_file(), 'Missing compiled native test file: ' + str(path))
        pe64(path)
        target = payload / path.name
        require(not target.exists() or sha(target) == sha(path), 'Test runtime differs from packaged runtime')
        shutil.copy2(path, target)
    for suite in ('components_tests', 'openmw_tests'):
        source = build / 'apps' / suite / 'data'
        if source.exists():
            shutil.copytree(source, payload / 'apps' / suite / 'data')
    fixture = payload / 'apps/components_tests/data/template.omwgame'
    require(fixture.is_file(), 'Compiled native fixture is absent')
    for name in ('CMakeCache.txt', 'vulkan-package-verification.json'):
        shutil.copy2(build / name, output / name)
    manifest = {'schema': 1, 'source': bound, 'files': files(payload),
        'package_files': receipt['files'], 'cmake_sha256': sha(output / 'CMakeCache.txt'),
        'package_receipt_sha256': sha(output / 'vulkan-package-verification.json'),
        'source_root': str(root), 'build_root': str(build),
        'native_binaries': {name: sha(build / (name + '.exe')) for name in TESTS}}
    save(output / 'manifest.json', manifest)
    print('Created same-run native bundle:', len(manifest['files']), 'files')


def verify_bundle(root, bundle):
    manifest = read(bundle / 'manifest.json')
    require(manifest['schema'] == 1 and manifest['source'] == identity(root), 'Native bundle source/run differs')
    require(files(bundle / 'payload') == manifest['files'], 'Native bundle bytes/membership changed')
    require(sha(bundle / 'CMakeCache.txt') == manifest['cmake_sha256']
        and sha(bundle / 'vulkan-package-verification.json') == manifest['package_receipt_sha256'],
        'Native bundle provenance changed')
    receipt = read(bundle / 'vulkan-package-verification.json')
    require(receipt['result'] == 'PASS' and receipt['commit'] == manifest['source']['commit']
        and receipt['tree'] == manifest['source']['tree'] and receipt['files'] == manifest['package_files'],
        'Bundled package receipt differs')
    require(all(manifest['files'].get(name) == digest for name, digest in manifest['package_files'].items()),
        'Bundled native package differs from distribution')
    config = (bundle / 'CMakeCache.txt').read_text(encoding='utf-8')
    for key, target in [('CMAKE_HOME_DIRECTORY:INTERNAL', root), ('CMAKE_CACHEFILE_DIR:INTERNAL', root / 'build')]:
        found = re.search('^' + re.escape(key) + r'=(.+)$', config, re.M)
        require(found is not None and Path(found[1].strip()).resolve() == target,
            'Native compiled source/build root differs')
    require(re.search(r'^OPENMW_USE_VULKAN:BOOL=ON\s*$', config, re.M), 'Compiled native backend is absent')
    for name in TESTS:
        path = bundle / 'payload' / (name + '.exe')
        require(sha(path) == manifest['native_binaries'][name], 'Native executable identity differs')
        pe64(path)
    return manifest


def execute(root, bundle, output, part):
    output.mkdir(parents=True, exist_ok=False)
    manifest = verify_bundle(root, bundle)
    build = root / 'build'
    require(not build.exists(), 'Native runner build directory is not fresh')
    shutil.copytree(bundle / 'payload', build)
    shutil.copy2(bundle / 'manifest.json', output / 'bundle-manifest.json')
    shutil.copy2(bundle / 'vulkan-package-verification.json', output / 'vulkan-package-verification.json')
    current = build / 'windows-vulkan-tests'
    current.mkdir()
    result = {'result': 'FAIL', 'source': manifest['source'], 'part': part, 'shards': SHARDS,
        'bundle_sha256': sha(bundle / 'manifest.json'), 'runs': []}
    try:
        native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-BuildDirectory', build, '-DepsDirectory', root / 'deps'], output / 'stage-wgl.log', root)
        native.stage(root, build, current)
        env = native.cleaned_test_env(root, build, current)
        names = ('components-tests', 'openmw-cs-tests') if part == 'other' else ('openmw-tests',)
        for name in names:
            listing = output / (name + '-registrations.log')
            native.require_command([build / (name + '.exe'), '--gtest_list_tests', '--gtest_color=no'],
                listing, build, env, 120)
            ordered = native.registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
            require(not any('DISABLED_' in n for n in ordered), 'Disabled native tests require explicit review')
            save(output / (name + '-registrations.json'), ordered)
            child_env = dict(env)
            if part != 'other':
                child_env.update(GTEST_TOTAL_SHARDS=str(SHARDS), GTEST_SHARD_INDEX=part,
                    GTEST_SHARD_STATUS_FILE=str(output / 'shard-ack'))
                expected = ordered[int(part)::SHARDS]
            else:
                expected = ordered
            xml, log = output / (name + '.xml'), output / (name + '.log')
            row = native.command([build / (name + '.exe'), '--gtest_filter=*', '--gtest_color=no',
                '--gtest_output=xml:' + str(xml)], log, build, child_env, 3600)
            row.update(name=name, expected_cases=expected, timeout_seconds=3600,
                binary_sha256=sha(build / (name + '.exe')), xml_sha256=sha(xml) if xml.exists() else None,
                log_sha256=sha(log), shard_acknowledged=(output / 'shard-ack').is_file(),
                environment={k: v for k, v in child_env.items()
                    if k.startswith(('GTEST_', 'VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_'))
                    or k in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE')})
            save(output / (name + '-run.json'), row)
            require_run(row, name, SHARDS if part != 'other' else None, part)
            row['xml'] = check_xml(xml, expected)
            require(name != 'openmw-cs-tests' or row['xml']['skipped'] == 0, 'Construction Set tests skipped')
            cases = list(ET.parse(xml).getroot().iter('testcase'))
            check_required(cases, (required(root) | EXTRA_REQUIRED) & set(expected),
                'SDL/windows', required(root))
            save(output / (name + '-run.json'), row)
            result['runs'].append(row)
        require(all(sha(build / name) == digest for name, digest in manifest['files'].items()),
            'A compiled/package input changed during native execution')
        require(identity(root) == manifest['source'], 'Source changed during native execution')
        result['result'] = 'PASS_PARTITION_ONLY'
    finally:
        native.cleanup(current / 'registry.json')
        gl = build / 'windows-gl-test-runtime.json'
        if gl.is_file():
            native.require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
                '-Action', 'Clear', '-BuildDirectory', build], output / 'cleanup-wgl.log', root)
            shutil.copy2(gl, output / gl.name)
        shutil.copytree(current, output / 'windows-vulkan-tests', dirs_exist_ok=True)
        result['evidence_files'] = files(output)
        save(output / 'result.json', result)


def aggregate(root, inputs, output):
    output.mkdir(parents=True, exist_ok=False)
    folders = {}
    for path in inputs.rglob('result.json'):
        value = read(path)
        require(value.get('part') in PARTS and value['part'] not in folders, 'Unknown/duplicate native partition')
        folders[value['part']] = path.parent
    require(set(folders) == set(PARTS), 'One or more native partitions are missing')
    common, registered, cases_all, counts, rows = None, None, [], {}, []
    for part in PARTS:
        folder = folders[part]
        result = read(folder / 'result.json')
        require(result['result'] == 'PASS_PARTITION_ONLY' and result['shards'] == SHARDS,
            'Native partition did not pass')
        require(result['source'] == identity(root), 'Native partition source/run differs')
        observed = files(folder); observed.pop('result.json')
        require(observed == result['evidence_files'], 'Native partition evidence changed')
        manifest = read(folder / 'bundle-manifest.json')
        require(sha(folder / 'bundle-manifest.json') == result['bundle_sha256'], 'Native bundle binding changed')
        require(manifest['source'] == result['source'], 'Native bundle source differs from execution source')
        common = manifest if common is None else common
        require(manifest == common, 'Partitions used different compiled bundles')
        registry = read(folder / 'windows-vulkan-tests/registry.json')
        require(registry['state'] == 'restored', 'Temporary Vulkan registry entries remain')
        gl = read(folder / 'windows-gl-test-runtime.json')
        require(gl['state'] == 'removed-before-packaging-or-after-tests', 'Temporary OpenGL runtime remains')
        part_rows = []
        for name in (('components-tests', 'openmw-cs-tests') if part == 'other' else ('openmw-tests',)):
            ordered = read(folder / (name + '-registrations.json'))
            require(ordered and len(ordered) == len(set(ordered)), 'Invalid native registration census')
            require(native.registered_tests((folder / (name + '-registrations.log')).read_text(
                encoding='utf-8', errors='replace')) == ordered, 'Registration catalog differs from actual listing')
            if part != 'other':
                registered = ordered if registered is None else registered
                require(ordered == registered, 'Engine registration order differs between partitions')
                expected = ordered[int(part)::SHARDS]
            else:
                expected = ordered
            row = read(folder / (name + '-run.json'))
            part_rows.append(row)
            require_run(row, name, SHARDS if part != 'other' else None, part)
            require(row['expected_cases'] == expected and row['binary_sha256'] == manifest['native_binaries'][name],
                'Native partition binary/expected census differs')
            require(row['xml_sha256'] == sha(folder / (name + '.xml'))
                and row['log_sha256'] == sha(folder / (name + '.log')), 'Native process output changed')
            counts[part + '/' + name] = check_xml(folder / (name + '.xml'), expected)
            require(row['xml'] == counts[part + '/' + name], 'Process XML summary differs from raw report')
            require(name != 'openmw-cs-tests' or counts[part + '/' + name]['skipped'] == 0,
                'Construction Set tests skipped')
            cases_all.extend(ET.parse(folder / (name + '.xml')).getroot().iter('testcase'))
            rows.append(row)
        require(result['runs'] == part_rows, 'Partition summary differs from actual process receipts')
    names = [strict.test_name(c) for c in cases_all]
    require(len(names) == len(set(names)), 'Cross-partition/suite test identity collision')
    check_required(cases_all, required(root) | EXTRA_REQUIRED, 'SDL/windows', required(root))
    runner.merge_xml([folders[str(i)] / 'openmw-tests.xml' for i in range(SHARDS)], output / 'openmw.xml')
    (output / 'openmw.log').write_text(''.join((folders[str(i)] / 'openmw-tests.log').read_text(
        encoding='utf-8', errors='replace') for i in range(SHARDS)), encoding='utf-8')
    for suffix in ('xml', 'log'):
        shutil.copy2(folders['other'] / ('components-tests.' + suffix), output / ('components.' + suffix))
    save(output / 'runner.json', {'runs': [{'name': name, 'returncode': 0, 'timed_out': False}
        for name in ('components', 'openmw')]})
    errors = strict.check_folder(output)
    headless = {strict.test_name(c) for c in cases_all if strict.skip_text(c) == 'Headless surface unavailable'}
    require(headless <= HEADLESS, 'Unreviewed Windows headless skip')
    expected_errors = {'Unexpected skip: ' + name + ': Headless surface unavailable' for name in headless}
    require(len(errors) == len(expected_errors) and set(errors) == expected_errors,
        'Unexpected strict Windows validation errors: ' + str(errors))
    if headless:
        for folder in folders.values():
            caps = (folder / 'windows-vulkan-tests/vulkan-capabilities.log').read_text(encoding='utf-8')
            require(not re.search(r'VK_EXT_headless_surface\s*:\s*extension revision', caps),
                'Headless skips contradict actual Windows capabilities')
    result = {'result': 'PASS_WINDOWS_PARTITIONS_PENDING_LINUX_COVERAGE', 'source': common['source'],
        'bundle_sha256': sha(folders['other'] / 'bundle-manifest.json'), 'counts': counts,
        'reported': sum(c['reported'] for c in counts.values()),
        'completed': sum(c['completed'] for c in counts.values()),
        'skipped': sum(c['skipped'] for c in counts.values()), 'mandatory_completed': len(required(root)),
        'raw_strict_errors': errors, 'headless_requires_linux_completion': sorted(headless),
        'scope': 'Full unchanged Windows partitions; recorded skips remain skipped. Final acceptance requires same-source Linux coverage.'}
    save(output / 'windows-aggregate.json', result)
    print(json.dumps(result, indent=2))


def bind_linux(root, build):
    bound = identity(root)
    binaries, registrations = {}, {}
    for name in ('components-tests', 'openmw-tests'):
        binary = build / name
        text = subprocess.check_output([str(binary), '--gtest_list_tests', '--gtest_color=no'], cwd=build, text=True)
        ordered = native.registered_tests(text)
        require(not any('DISABLED_' in n for n in ordered), 'Disabled Linux test registration')
        binaries[name] = sha(binary); registrations[name] = ordered
    save(build / 'linux-native-binding.json', {'source': bound, 'binaries': binaries, 'registrations': registrations})


def case_signatures(path):
    return {strict.test_name(c): ET.tostring(c, encoding='unicode').strip()
        for c in ET.parse(path).getroot().iter('testcase')}


def check_linux_reports(folder, binding):
    errors = strict.check_folder(folder)
    require(not errors, 'Linux strict validation failed: ' + str(errors))
    process = read(folder / 'runner.json')
    run_rows = process.get('runs', [])
    require(len(run_rows) == 2 and {r['name'] for r in run_rows} == {'components', 'openmw'},
        'Missing/duplicate Linux process receipts')
    all_cases, counts = [], {}
    for row in run_rows:
        name = row['name']
        binary = 'components-tests' if name == 'components' else 'openmw-tests'
        require(row['returncode'] == 0 and row['timed_out'] is False
            and '--gtest_filter=*' in row['command'] and '--gtest_color=no' in row['command']
            and Path(row['command'][0]).name == binary,
            'Linux full native suite failed/filtered/timed out')
        shards = row.get('shards', [])
        require(len(shards) == 2 and {s['index'] for s in shards} == {0, 1}
            and all(s['returncode'] == 0 and s['timed_out'] is False for s in shards),
            'Linux child process failed/timed out/absent')
        ordered = binding['registrations'][binary]
        counts[name] = check_xml(folder / (name + '.xml'), ordered)
        raw_cases, raw_log = {}, ''
        for index in range(2):
            stem = folder / 'shards' / (name + '-' + str(index))
            check_xml(stem.with_suffix('.xml'), ordered[index::2])
            raw_cases.update(case_signatures(stem.with_suffix('.xml')))
            raw_log += stem.with_suffix('.log').read_text(encoding='utf-8', errors='replace')
        require(raw_cases == case_signatures(folder / (name + '.xml')),
            'Merged Linux XML differs from actual shard reports')
        require(raw_log == (folder / (name + '.log')).read_text(encoding='utf-8'),
            'Merged Linux log differs from actual shard logs')
        all_cases.extend(ET.parse(folder / (name + '.xml')).getroot().iter('testcase'))
    return all_cases, counts, errors


def verify_linux(root, build):
    binding = read(build / 'linux-native-binding.json')
    require(binding['source'] == identity(root), 'Linux source changed during native tests')
    require(all(sha(build / name) == digest for name, digest in binding['binaries'].items()),
        'Linux native binaries changed during execution')
    cases, counts, errors = check_linux_reports(build / 'vulkan-tests', binding)
    check_required(cases, required(root), 'SDL/x11')
    save(build / 'linux-native-completion.json', {'result': 'PASS', 'source': binding['source'],
        'binding_sha256': sha(build / 'linux-native-binding.json'),
        'binaries': binding['binaries'], 'counts': counts, 'strict_errors': errors,
        'evidence_files': files(build / 'vulkan-tests')})


def cross_platform(root, windows, linux, output):
    win = read(windows / 'windows-aggregate.json')
    binding = read(linux / 'linux-native-binding.json')
    want = identity(root)
    # Git checkouts use LF on Linux and CRLF on Windows; the Git tree is the
    # authority. Compare execution-helper bytes through their exact Git blobs.
    keys = ('commit', 'tree', 'run_id', 'run_attempt', 'repository', 'source_blobs')
    require(all(win['source'][k] == binding['source'][k] == want[k] for k in keys),
        'Cross-platform source/run identity differs')
    require(win['result'] == 'PASS_WINDOWS_PARTITIONS_PENDING_LINUX_COVERAGE', 'Windows aggregate failed')
    folder = linux / 'vulkan-tests'
    complete = read(linux / 'linux-native-completion.json')
    require(complete['result'] == 'PASS' and complete['source'] == binding['source']
        and complete['binding_sha256'] == sha(linux / 'linux-native-binding.json')
        and complete['binaries'] == binding['binaries'], 'Linux final execution binding differs')
    require(complete['evidence_files'] == files(folder), 'Linux evidence changed after completion binding')
    all_cases, counts, errors = check_linux_reports(folder, binding)
    require(counts == complete['counts'] and errors == complete['strict_errors'],
        'Linux final summary differs from raw evidence')
    check_required(all_cases, required(root), 'SDL/x11')
    by_name = {strict.test_name(c): c for c in all_cases}
    for name in win['headless_requires_linux_completion']:
        require(name in HEADLESS and name in by_name and by_name[name].get('result') == 'completed'
            and by_name[name].find('skipped') is None, 'Windows headless skip lacks actual Linux coverage: ' + name)
    result = {'result': 'PASS_WITH_EXPLICIT_PLATFORM_SKIPS', 'source': want,
        'windows': win, 'linux_counts': counts, 'linux_strict_errors': errors,
        'linux_binding_sha256': sha(linux / 'linux-native-binding.json'),
        'scope': 'Same-source complete native Windows/Linux executions. Windows skips stay skipped; software Vulkan is not physical GPU or full-modlist acceptance.'}
    save(output, result)
    print(json.dumps(result, indent=2))


def main():
    if sys.flags.optimize:
        raise RuntimeError('Native evidence verifier must run without Python optimization')
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--root', type=Path, default=Path.cwd())
    sub = p.add_subparsers(dest='mode', required=True)
    b = sub.add_parser('bundle'); b.add_argument('--build', type=Path, required=True)
    b.add_argument('--install', type=Path, required=True); b.add_argument('--output', type=Path, required=True)
    e = sub.add_parser('run'); e.add_argument('--bundle', type=Path, required=True)
    e.add_argument('--output', type=Path, required=True); e.add_argument('--part', choices=PARTS, required=True)
    a = sub.add_parser('aggregate'); a.add_argument('--inputs', type=Path, required=True); a.add_argument('--output', type=Path, required=True)
    l = sub.add_parser('bind-linux'); l.add_argument('--build', type=Path, required=True)
    l = sub.add_parser('verify-linux'); l.add_argument('--build', type=Path, required=True)
    c = sub.add_parser('cross-platform'); c.add_argument('--windows', type=Path, required=True)
    c.add_argument('--linux', type=Path, required=True); c.add_argument('--output', type=Path, required=True)
    args = p.parse_args(); root = args.root.resolve()
    paths = {k: v.resolve() if isinstance(v, Path) else v for k, v in vars(args).items()}
    if args.mode == 'bundle': make_bundle(root, paths['build'], paths['install'], paths['output'])
    elif args.mode == 'run':
        try:
            execute(root, paths['bundle'], paths['output'], args.part)
        except BaseException as error:
            output = paths['output']; output.mkdir(parents=True, exist_ok=True)
            result = read(output / 'result.json') if (output / 'result.json').exists() else {'part': args.part}
            result.update(result='FAIL', exception=type(error).__name__ + ': ' + str(error))
            save(output / 'result.json', result)
            raise
    elif args.mode == 'aggregate': aggregate(root, paths['inputs'], paths['output'])
    elif args.mode == 'bind-linux': bind_linux(root, paths['build'])
    elif args.mode == 'verify-linux': verify_linux(root, paths['build'])
    else: cross_platform(root, paths['windows'], paths['linux'], paths['output'])


if __name__ == '__main__':
    main()
