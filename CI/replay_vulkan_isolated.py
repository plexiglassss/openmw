#!/usr/bin/env python3
"""Run every unchanged Windows native test across isolated, bounded GTest partitions."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.request
import xml.etree.ElementTree as ET

from replay_vulkan_windows import api, artifact_download, extract_zip, module, pe, sha, save, require_command, TEST_EXES

SOURCE = '00a0f4d24fb0639d0164fade12bf523d8beb72b1'
TREE = '2e12256d4f308a675e444b9743a244fa599e1562'
RUN = 46500190570
SHARDS = 8
ARTIFACTS = {
    'package': (15425592579, 96976101, '587f0646b39f7648a80daab14d75e730ac89442941217948bbc45ed2efa47468'),
    'symbols': (15425767374, 330208252, 'fed8a0d87cb3672bbcb4f27df2d75260c886816a0d2ab00a15cc89aef3e1ef18'),
    'logs': (15425631601, 377259, '11e712c2ef09977205008d9ddd0639cfd16ea1bd1437f39267fcc6432b6f19d7'),
}


def files(root):
    return {p.relative_to(root).as_posix(): sha(p) for p in root.rglob('*') if p.is_file()}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check_xml(path, expected):
    root = ET.parse(path).getroot()
    cases = list(root.iter('testcase'))
    names = [c.get('classname') + '.' + c.get('name') for c in cases]
    require(len(names) == len(set(names)) == len(expected) == int(root.get('tests', '-1'))
        and set(names) == set(expected), 'Missing, extra or duplicated native test identities')
    for node in root.iter():
        if node.tag in ('testsuites', 'testsuite'):
            require(all(int(node.get(k, '0')) == 0 for k in ('failures', 'errors', 'disabled')),
                'A native XML suite reports unsuccessful cases')
    for case in cases:
        require(case.get('status') == 'run' and case.find('failure') is None and case.find('error') is None,
            'A native case failed or did not run')
        require((case.get('result') == 'completed' and case.find('skipped') is None)
            or (case.get('result') == 'skipped' and case.find('skipped') is not None),
            'Invalid native case completion state')
    return {'cases': len(cases), 'completed': sum(c.get('result') == 'completed' for c in cases),
        'skipped': sum(c.get('result') == 'skipped' for c in cases), 'sha256': sha(path)}


def restore(root, evidence):
    require(subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, text=True).strip() == SOURCE,
        'Source checkout is not the compiled revision')
    require(subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=root, text=True).strip() == TREE,
        'Source checkout tree differs')
    run = api(f'/actions/runs/{RUN}')
    require(run['head_sha'] == SOURCE and run['head_repository']['full_name'] == 'plexiglassss/openmw',
        'Source run identity differs')
    cache = root / 'native-replay-downloads'
    cache.mkdir()
    metadata = {}
    for name, (identity, size, digest) in ARTIFACTS.items():
        item = api(f'/actions/artifacts/{identity}')
        require(item['id'] == identity and not item['expired'] and item['workflow_run']['head_sha'] == SOURCE
            and item['workflow_run']['id'] == RUN and item['size_in_bytes'] == size
            and item['digest'] == 'sha256:' + digest, 'Pinned artifact identity differs: ' + name)
        artifact_download(item, cache / (name + '.zip'))
        metadata[name] = item
    save(evidence / 'source-artifacts.json', metadata)
    build, install = root / 'build', root / 'native-portable'
    extract_zip(cache / 'package.zip', install)
    original = files(install)
    require(len(original) == 661, 'Unexpected original package census')
    shutil.copytree(install, build)
    source_logs = cache / 'source-logs'
    extract_zip(cache / 'logs.zip', source_logs)
    caches = []
    for candidate in source_logs.rglob('CMakeCache.txt'):
        config = candidate.read_text(encoding='utf-8')
        if all((m := re.search('^' + re.escape(key) + r'=(.+)$', config, re.M))
                and Path(m[1].strip()).resolve() == target
                for key, target in [('CMAKE_HOME_DIRECTORY:INTERNAL', root),
                    ('CMAKE_CACHEFILE_DIR:INTERNAL', build)]):
            caches.append(candidate)
    require(len(caches) == 1, 'Original compiled source/build roots are absent or ambiguous')
    config = caches[0].read_text(encoding='utf-8')
    require(re.search(r'^OPENMW_USE_VULKAN:BOOL=ON\s*$', config, re.M), 'Compiled target lacks Vulkan')
    shutil.copy2(caches[0], build / 'CMakeCache.txt')
    shutil.copy2(caches[0], evidence / 'source-CMakeCache.txt')
    save(evidence / 'build-config-binding.json', {'sha256': sha(caches[0]),
        'source_root': str(root), 'build_root': str(build)})
    symbols = cache / 'symbols'
    extract_zip(cache / 'symbols.zip', symbols)
    restored = []
    for cab in symbols.rglob('*'):
        if not cab.is_file() or cab.suffix.lower() not in ('.ex_', '.dl_', '.exe', '.dll'):
            continue
        name = cab.parent.parent.name
        if name not in TEST_EXES and not name.lower().endswith('.dll'):
            continue
        require(name.casefold() not in {r['name'].casefold() for r in restored}, 'Ambiguous stored PE')
        temporary = cache / ('expand-' + name)
        temporary.mkdir()
        decoded = temporary / name
        if cab.suffix.lower() in ('.ex_', '.dl_'):
            require_command(['expand.exe', cab, decoded], evidence / ('expand-' + name + '.log'), root)
        else:
            shutil.copy2(cab, decoded)
        require(pe(decoded).casefold() == cab.parent.name.casefold(), 'Stored PE identity differs')
        target = build / name
        require(not target.exists() or sha(target) == sha(decoded), 'Stored PE differs from packaged PE')
        shutil.copy2(decoded, target)
        restored.append({'name': name, 'member': str(cab.relative_to(symbols)), 'sha256': sha(target),
            'pe_identity': pe(target), 'bytes': target.stat().st_size})
    require(set(TEST_EXES) <= {r['name'] for r in restored}, 'A compiled test executable is absent')
    save(evidence / 'restored-pe-files.json', restored)
    fixture = build / 'apps/components_tests/data/template.omwgame'
    fixture.parent.mkdir(parents=True)
    fixture_url = 'https://gitlab.com/OpenMW/example-suite/-/raw/8966dab24692555eec720c854fb0f73d108070cd/data/template.omwgame'
    with urllib.request.urlopen(fixture_url, timeout=60) as response:
        fixture.write_bytes(response.read())
    expected = '6e38642bcf013c5f496a9cb0bf3ec7c9553b6e86b836e7844824c5a05f556c9391167214469b6318401684b702d7569896bf743c85aee4198612b3315ba778d6'
    require(sha(fixture, 'sha512') == expected, 'Generated fixture hash differs')
    save(evidence / 'fixture.json', {'path': str(fixture), 'source': fixture_url, 'sha512': expected})
    for name in TEST_EXES:
        log = evidence / (name + '-imports.log')
        require_command(['dumpbin.exe', '/dependents', build / name], log, root)
        for dependency in re.findall(r'^\s+([\w.+-]+\.dll)\s*$', log.read_text(), re.M | re.I):
            require(dependency.lower().startswith(('api-ms-win-', 'ext-ms-win-'))
                or (build / dependency).is_file()
                or (Path(os.environ['WINDIR']) / 'System32' / dependency).is_file(),
                'Unresolved native test dependency: ' + dependency)
    require_command([build / 'openmw.exe', '--version'], evidence / 'source-version.log', build)
    require(SOURCE[:10] in (evidence / 'source-version.log').read_text(), 'Compiled version differs')
    save(evidence / 'original-package-files.json', original)
    return build, install, original, restored


def execute(root, evidence, part):
    build, install, original, restored = restore(root, evidence)
    sys.path.insert(0, str(root / 'CI'))
    native = module(root / 'CI/setup_windows_vulkan_tests.py', 'original_windows_native')
    current = build / 'windows-vulkan-tests'
    current.mkdir()
    result = {'result': 'FAIL', 'binary_source_commit': SOURCE, 'source_tree': TREE, 'source_run': RUN,
        'validator_commit': os.environ['GITHUB_SHA'], 'part': part, 'total_engine_shards': SHARDS,
        'validator_sha256': sha(Path(__file__)), 'original_stage_sha256': sha(root / 'CI/setup_windows_vulkan_tests.py'),
        'strict_checker_sha256': sha(root / 'CI/check_vulkan_tests.py'),
        'required_manifest_sha256': sha(root / 'custom/vulkan/required-runtime-tests.json')}
    try:
        require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
            '-BuildDirectory', build, '-DepsDirectory', root / 'deps'], evidence / 'stage-wgl.log', root)
        native.stage(root, build, current)
        env = native.cleaned_test_env(root, build, current)
        required = json.loads((root / 'custom/vulkan/required-runtime-tests.json').read_text())['required_tests']
        require(len(required) == len(set(required)) == 38, 'Mandatory native test manifest changed')
        extra = {'VulkanLayers.a_profile_constrains_what_the_probe_reads',
            'VulkanLayers.the_floor_refuses_a_push_descriptor', 'VulkanSwapchain.suspends_when_no_image_is_free'}
        runs = []
        names = ('components-tests', 'openmw-cs-tests') if part == 'other' else ('openmw-tests',)
        for name in names:
            listing = evidence / (name + '-registrations.log')
            native.require_command([build / (name + '.exe'), '--gtest_list_tests', '--gtest_color=no'],
                listing, build, env, 120)
            ordered = native.registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
            require(not any('DISABLED_' in n for n in ordered), 'Disabled tests require explicit partition review')
            save(evidence / (name + '-registrations.json'), ordered)
            child_env = dict(env)
            if part != 'other':
                child_env.update(GTEST_TOTAL_SHARDS=str(SHARDS), GTEST_SHARD_INDEX=part,
                    GTEST_SHARD_STATUS_FILE=str(evidence / 'shard-ack'))
                expected = ordered[int(part)::SHARDS]
            else:
                expected = ordered
            xml, log = evidence / (name + '.xml'), evidence / (name + '.log')
            row = native.command([build / (name + '.exe'), '--gtest_filter=*', '--gtest_color=no',
                '--gtest_output=xml:' + str(xml)], log, build, child_env, 3600)
            row.update(name=name, expected_cases=expected, binary_sha256=sha(build / (name + '.exe')),
                environment={k: v for k, v in child_env.items() if k.startswith(('GTEST_', 'VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_'))
                    or k in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE')})
            save(evidence / (name + '-run.json'), row)
            require(row['returncode'] == 0 and not row['timed_out'], 'Native partition failed or timed out')
            require(part == 'other' or (evidence / 'shard-ack').is_file(), 'GTest did not acknowledge sharding')
            row['xml'] = check_xml(xml, expected)
            require(name != 'openmw-cs-tests' or row['xml']['skipped'] == 0, 'Construction Set tests skipped')
            for case in ET.parse(xml).getroot().iter('testcase'):
                identity = case.get('classname') + '.' + case.get('name')
                if identity in set(required) | extra:
                    require(case.get('result') == 'completed' and case.find('skipped') is None,
                        'Mandatory native case did not complete: ' + identity)
                if identity in required and identity.startswith('VulkanSwapchain.'):
                    surface = [p.get('value') for p in case.findall('properties/property')
                        if p.get('name') == 'swapchain_surface']
                    require(surface == ['SDL/windows'], 'Mandatory swapchain did not use real SDL/windows')
            save(evidence / (name + '-run.json'), row)
            runs.append(row)
        for name, digest in original.items():
            require(sha(build / name) == digest and sha(install / name) == digest,
                'An original packaged file changed during execution: ' + name)
        require(files(install) == original, 'Original portable membership changed')
        for item in restored:
            require(sha(build / item['name']) == item['sha256'], 'Restored native PE changed')
        subprocess.run(['git', 'diff', '--exit-code', 'HEAD', '--'], cwd=root, check=True)
        result.update(result='PASS_PARTITION_ONLY', runs=runs,
            scope='Original timed-out job remains failed. This is one raw partition; all eight engine partitions, full components/CS, strict logs, mandatory cases and cross-platform coverage require independent aggregate verification.')
    finally:
        native.cleanup(current / 'registry.json')
        gl_receipt = build / 'windows-gl-test-runtime.json'
        if gl_receipt.is_file():
            require_command(['pwsh', '-NoProfile', '-File', root / 'CI/setup_windows_gl_tests.ps1',
                '-Action', 'Clear', '-BuildDirectory', build], evidence / 'cleanup-wgl.log', root)
            shutil.copy2(gl_receipt, evidence / gl_receipt.name)
        if current.is_dir():
            shutil.copytree(current, evidence / 'windows-vulkan-tests', dirs_exist_ok=True)
        save(evidence / 'result.json', result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--part', choices=['other'] + [str(i) for i in range(SHARDS)], required=True)
    args = parser.parse_args()
    evidence = args.root.resolve() / 'native-replay'
    evidence.mkdir()
    try:
        execute(args.root.resolve(), evidence, args.part)
    except BaseException as error:
        path = evidence / 'result.json'
        result = json.loads(path.read_text()) if path.exists() else {
            'binary_source_commit': SOURCE, 'source_tree': TREE, 'source_run': RUN,
            'validator_commit': os.environ.get('GITHUB_SHA'), 'part': args.part, 'total_engine_shards': SHARDS}
        result.update(result='FAIL', exception=type(error).__name__ + ': ' + str(error))
        save(path, result)
        raise


if __name__ == '__main__':
    main()
