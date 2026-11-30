#!/usr/bin/env python3
"""Complete missing RC1 modes using the exact preserved Windows executables."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

import replay_vulkan_windows as shared

SOURCE = 'ed1ddbda388e61efc6b8f54740e1acf6f3c57126'
RUN = 46417141843
ARTIFACTS = {
    'compiled': (15385183037, 84203496, '06cdca900b1d4e07fd294667a41512acd0dbd324a81ba0c8877a41e3d0cc1d19', SOURCE, RUN),
    'native': (15384754094, 641458, 'e0c29aa2d2fc6a035dc79b2272a44112e6ec47838c0d69ffeb24579803d3154c', SOURCE, RUN),
    'resources': (15379223540, 70838327, '6925986c10097939b3884d8ce4836cb0c57854a2c154bb0a7b44f58c321d3eb1',
        '65fad808787054e2ee8c495ced3a9172caff1fa1', 46409046262),
}
STEPS = [
    'Compare actor and HUD updates with the previous paths in the same executable',
    'Compare sparse and complete HUD refreshes with earlier town improvements enabled',
    'Compare ordinary active-spell reads in the same Windows executable',
    'Compare the three parallel query features on the same engine',
    'Verify world and local marker selection, size caps and native controls',
    'Require executed native tooltip tests',
    'Require executed native Smart Map tests',
]
NEW_XML = {
    'town-previous-components.xml', 'town-previous-engine.xml', 'previous-hud-tests.xml',
    'previous-spell-reads.xml', 'previous-parallel-queries.xml', 'location-rendering-profile-tests.xml',
}


def extract_step(text, title):
    marker = '      - name: ' + title + '\n'
    if text.count(marker) != 1:
        raise ValueError('Missing/ambiguous original workflow step: ' + title)
    block = text.split(marker, 1)[1].split('\n      - ', 1)[0]
    script = block.split('        run: |\n', 1)[1]
    lines = script.splitlines()
    if any(line and not line.startswith('          ') for line in lines):
        raise ValueError('Unexpected original workflow indentation')
    return '\n'.join(line[10:] if line else '' for line in lines) + '\n'


def completed(path):
    root = ET.parse(path).getroot()
    cases = list(root.iter('testcase'))
    names = [case.get('classname') + '.' + case.get('name') for case in cases]
    if (not cases or len(cases) != int(root.get('tests', '0')) or len(names) != len(set(names))
            or any(case.get('status') != 'run' or case.get('result') != 'completed'
                or any(case.find(tag) is not None for tag in ('failure', 'error', 'skipped')) for case in cases)
            or any(int(element.get(key, '0')) for element in root.iter()
                if element.tag in ('testsuites', 'testsuite') for key in ('failures', 'errors', 'disabled', 'skipped'))):
        raise ValueError('An execution record is incomplete: ' + str(path))
    return {'sha256': shared.sha(path), 'cases': names}


def execute(root, evidence):
    def git(*args):
        return subprocess.check_output(['git', *args], cwd=root, text=True).strip()
    if git('rev-parse', 'HEAD') != SOURCE:
        raise ValueError('Wrong original source checkout')
    git('diff', '--exit-code')
    cache = root / 'preservation-downloads'
    cache.mkdir()
    metadata = {}
    for name, (identity, size, digest, commit, run) in ARTIFACTS.items():
        item = shared.api('/actions/artifacts/' + str(identity))
        if (item['id'] != identity or item['size_in_bytes'] != size or item['digest'] != 'sha256:' + digest
                or item['expired'] or item['workflow_run']['id'] != run or item['workflow_run']['head_sha'] != commit):
            raise ValueError('Wrong recovery artifact: ' + name)
        archive = cache / (name + '.zip')
        shared.artifact_download(item, archive)
        destination = cache / name
        shared.extract_zip(archive, destination)
        metadata[name] = item
    shared.save(evidence / 'source-artifacts.json', metadata)
    diagnostic = json.loads((cache / 'compiled/UNVERIFIED-MANIFEST.json').read_text(encoding='utf-8-sig'))
    if (diagnostic['commit'] != SOURCE or diagnostic['run_id'] != str(RUN)
            or diagnostic['status'] != 'UNVERIFIED_FAILED_RUN_DIAGNOSTICS_ONLY' or not diagnostic['not_a_distribution']):
        raise ValueError('Wrong diagnostic executable provenance')
    members = {p.relative_to(cache / 'compiled').as_posix(): shared.sha(p)
        for p in (cache / 'compiled').rglob('*') if p.is_file() and p.name != 'UNVERIFIED-MANIFEST.json'}
    declared = {row['path']: row['sha256'] for row in diagnostic['files']}
    if members != declared or len(declared) != len(diagnostic['files']):
        raise ValueError('Compiled diagnostic census differs from its manifest')
    build = root / 'build'
    shutil.copytree(cache / 'compiled/build', build)
    config = (build / 'CMakeCache.txt').read_text(encoding='utf-8-sig')
    if 'OPENMW_USE_VULKAN:BOOL=OFF' not in config or 'USE_LUAJIT:BOOL=ON' not in config:
        raise ValueError('Wrong cumulative compiled configuration')
    for key, expected in [('CMAKE_HOME_DIRECTORY:INTERNAL', root), ('CMAKE_CACHEFILE_DIR:INTERNAL', build)]:
        match = re.search(r'^' + re.escape(key) + r'=(.+)$', config, re.MULTILINE)
        if not match or Path(match[1].strip()).resolve() != expected:
            raise ValueError('Compiled absolute fixture root differs from replay checkout: ' + key)
    originals = {name: digest for name, digest in members.items() if name.startswith('build/')}
    for name in ('components-tests.exe', 'openmw-tests.exe', 'openmw.exe'):
        shared.pe(build / name)
    env = {key: value for key, value in os.environ.items()
        if not key.upper().startswith(('OPENMW_', 'GTEST_', 'VK_', 'MESA_VK_'))}
    env.update(OPENMW_TEST_SHADER_DIR=str(root / 'files/shaders'),
        OPENMW_SHADER_DUMP_DIR=str(build / 'shader-test-dump'), GALLIUM_DRIVER='llvmpipe')
    shared.save(evidence / 'base-test-environment.json', {key: value for key, value in env.items()
        if key.upper().startswith(('OPENMW_', 'GTEST_', 'VK_', 'MESA_VK_')) or key == 'GALLIUM_DRIVER'})
    (build / 'shader-test-dump').mkdir(exist_ok=True)
    shared.require_command([build / 'openmw.exe', '--version'], evidence / 'source-version.log', root, env)
    if SOURCE[:10] not in (evidence / 'source-version.log').read_text():
        raise ValueError('Compiled engine does not identify the original source')
    old_xml = {}
    for path in (cache / 'native').glob('*.xml'):
        target = root / path.name
        if target.exists() or path.name in NEW_XML:
            raise ValueError('A supposedly missing mode already has an execution record')
        shutil.copy2(path, target)
        old_xml[path.name] = completed(path)
    shared.save(evidence / 'inherited-native-records.json', old_xml)
    shared.require_command([sys.executable, Path(__file__).resolve().parents[1] / 'custom/cell-streaming/verify-tests.py',
        '--root', root], evidence / 'cell-streaming-verifier.log', root, env)
    workflow = (root / '.github/workflows/push.yml').read_text(encoding='utf-8')
    scripts = []
    for index, title in enumerate(STEPS):
        body = extract_step(workflow, title)
        script = evidence / f'mode-{index}.ps1'
        script.write_text(body, encoding='utf-8')
        execution = shared.require_command(['pwsh', '-NoProfile', '-NonInteractive', '-File', script],
            evidence / f'mode-{index}.log', root, env, 600)
        scripts.append({'step': title, 'script_sha256': shared.sha(script), 'execution': execution})
    # The original package step combines installation with this native mode.
    # Run its exact native command/exit assertion, then separately verify the
    # already-built Vulkan resource package against identical source resources.
    body = extract_step(workflow, 'Package only after Smart Map and cumulative test success')
    lines = body.splitlines()
    matches = [i for i, line in enumerate(lines) if '--gtest_output=xml:location-rendering-profile-tests.xml' in line]
    if len(matches) != 1 or not lines[matches[0] + 1].startswith('if ($LASTEXITCODE)'):
        raise ValueError('Original profile mode is ambiguous')
    script = evidence / 'mode-profiles.ps1'
    script.write_text('\n'.join(lines[matches[0]:matches[0] + 2]) + '\n', encoding='utf-8')
    execution = shared.require_command(['pwsh', '-NoProfile', '-NonInteractive', '-File', script],
        evidence / 'mode-profiles.log', root, env, 600)
    scripts.append({'step': 'Native profile mode from original package step', 'script_sha256': shared.sha(script),
        'execution': execution})
    resources = cache / 'resources'
    shared.require_command([sys.executable, Path(__file__).resolve().parents[1] / 'custom/combined-performance/tests/verify-rendering-profile.py',
        resources, '--source-root', root, '--allow-crlf'],
        evidence / 'profile-resource-verification.log', root, env)
    for name in NEW_XML:
        if not (root / name).is_file():
            raise ValueError('Missing replayed execution record: ' + name)
    all_xml = {p.name: completed(p) for p in root.glob('*.xml')}
    if set(all_xml) != set(old_xml) | NEW_XML or any(all_xml[name] != row for name, row in old_xml.items()):
        raise ValueError('Inherited execution records changed or replay output coverage differs')
    for name, digest in originals.items():
        if shared.sha(root / name) != digest:
            raise ValueError('Compiled source artifact changed during replay: ' + name)
    git('diff', '--exit-code')
    for path in root.glob('*.xml'):
        shutil.copy2(path, evidence / path.name)
    for name in ('cell-streaming-tests.json', 'town-frame-updates.json', 'sparse-hud-tests.json',
            'active-spell-reads.json', 'map-icon-skin-tests.json',
            'native-tooltip-tests.json', 'smart-map-native-tests.json'):
        if (root / name).is_file():
            shutil.copy2(root / name, evidence / name)
    shutil.copy2(resources / 'verification/location-rendering-profile.json', evidence / 'location-rendering-profile.json')
    return {'result': 'PASS', 'binary_source_commit': SOURCE, 'source_run': RUN,
        'validator_commit': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=Path(__file__).resolve().parents[1], text=True).strip(),
        'validator_sha256': shared.sha(Path(__file__)),
        'cell_checker_sha256': shared.sha(Path(__file__).resolve().parents[1] / 'custom/cell-streaming/verify-tests.py'),
        'source_workflow_sha256': hashlib.sha256(workflow.encode()).hexdigest(), 'scripts': scripts,
        'inherited_records': len(old_xml), 'new_modes': sorted(NEW_XML), 'records': all_xml,
        'timing_scope': 'Inherited and replayed benchmark medians come from separate runner instances and are diagnostic only. Acceptance compares semantic states, values and work counts; no speedup is claimed.',
        'scope': 'Unchanged compiled Windows executables; original successful raw records plus newly executed missing modes. Original failed job remains failed. Not a redistributable OpenGL package.'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    args = parser.parse_args()
    if sys.platform != 'win32':
        raise RuntimeError('Actual Windows execution required')
    root = args.root.resolve()
    evidence = root / 'preservation-replay'
    evidence.mkdir()
    result = {'result': 'FAIL', 'binary_source_commit': SOURCE, 'source_run': RUN}
    try:
        result = execute(root, evidence)
    except Exception as error:
        result['error'] = f'{type(error).__name__}: {error}'
        raise
    finally:
        for path in root.glob('*.xml'):
            shutil.copy2(path, evidence / path.name)
        shared.save(evidence / 'result.json', result)


if __name__ == '__main__':
    main()
