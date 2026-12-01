#!/usr/bin/env python3
"""Verify the separate installed x64 auditor and execute its native asset fixtures."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def require(value, message):
    if not value:
        raise ValueError(message)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def inventory(folder):
    result = {}
    for path in sorted(folder.rglob('*')):
        require(not path.is_symlink(), 'Unexpected package link: ' + str(path))
        if path.is_file():
            result[path.relative_to(folder).as_posix()] = sha(path)
    require(len(result) == len({name.casefold() for name in result}), 'Ambiguous package filenames')
    return result


def verify(build, install, output):
    require(os.name == 'nt', 'Auditor package validation requires actual Windows execution')
    require(not sys.flags.optimize, 'Native fixture assertions must not be disabled')
    output.mkdir(parents=True, exist_ok=False)
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    tree = subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=ROOT, text=True).strip()
    require(commit == os.environ['GITHUB_SHA'], 'Checkout differs from workflow source')
    subprocess.run(['git', 'diff', '--exit-code', 'HEAD', '--'], cwd=ROOT, check=True)
    # Git status normalizes CRLF. Compare actual tracked bytes to blobs as well.
    tracked_sources = 0
    for row in subprocess.check_output(['git','ls-files','-s','-z'],cwd=ROOT).split(b'\0'):
        if not row: continue
        metadata, name = row.split(b'\t',1)
        mode, expected_blob, stage = metadata.decode().split()
        path = ROOT / name.decode('utf-8')
        data = path.read_bytes()
        actual_blob = hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
        require(actual_blob == expected_blob, 'Working source bytes differ from reviewed git blob: '+str(path))
        tracked_sources += 1
    cache = (build / 'CMakeCache.txt').read_text(encoding='utf-8-sig')
    flags = {}
    expected = {'BUILD_ASSET_AUDIT': True, 'OPENMW_LOCAL_INSTALL': True, 'USE_LUAJIT': True,
        'OPENMW_USE_VULKAN': False, 'BUILD_OPENMW': False, 'BUILD_OPENCS': False,
        'BUILD_LAUNCHER': False, 'BUILD_WIZARD': False, 'BUILD_NAVMESHTOOL': False}
    for name, enabled in expected.items():
        found = re.search('^' + name + r':BOOL=(\S+)\s*$', cache, re.M)
        accepted = ('ON', 'TRUE', 'YES', '1') if enabled else ('OFF', 'FALSE', 'NO', '0')
        require(found and found[1] in accepted, 'Unexpected standalone build option: ' + name)
        flags[name] = found[1]
    required = ['openmw-asset-audit.exe', 'Run-Asset-Audit.cmd', 'ASSET-AUDIT.txt',
        'openmw.cfg', 'defaults.bin', 'CI-ID.txt', 'Run-Asset-Usage-Review.cmd', 'Trace-Asset-Failures.cmd',
        'asset_usage.py', 'asset_trace.py', 'asset_usage_wizard.py', 'ASSET-USAGE.txt', 'engine-resource-rules.json', 'python/python.exe', 'redist/vc_redist.x64.exe', 'vcruntime140.dll']
    require(all((install / name).is_file() for name in required), 'Incomplete portable auditor package')
    require({p.name for p in install.glob('*.exe')} == {'openmw-asset-audit.exe'},
        'Gameplay or unrelated executable entered the auditor package')
    require(not any((install / name).exists() for name in ('vulkan-1.dll', 'opengl32.dll', 'libgallium_wgl.dll')),
        'Renderer/test runtime entered the auditor package')
    compared = {'openmw-asset-audit.exe': build / 'openmw-asset-audit.exe',
        'Run-Asset-Audit.cmd': ROOT / 'apps/assetaudit/Run-Asset-Audit.cmd',
        'ASSET-AUDIT.txt': ROOT / 'apps/assetaudit/ASSET-AUDIT.txt',
        'openmw.cfg': ROOT / 'files/openmw.cfg.local', 'defaults.bin': build / 'defaults.bin'}
    for name in ('Run-Asset-Usage-Review.cmd','Trace-Asset-Failures.cmd','asset_usage.py','asset_trace.py','asset_usage_wizard.py','ASSET-USAGE.txt','engine-resource-rules.json'):
        compared[name] = ROOT/'apps/assetaudit'/name
    resources = [path for path in (build / 'resources').rglob('*') if path.is_file()]
    require(resources, 'Native auditor resources absent')
    compared.update((path.relative_to(build).as_posix(), path) for path in resources)
    for name, source in compared.items():
        require((install / name).is_file() and sha(install / name) == sha(source),
            'Installed file differs from source/build: ' + name)
    require(any(install.glob('osgPlugins-*/osgdb_dds.dll')) and any(install.glob('osgPlugins-*/osgdb_tga.dll')),
        'Native image reader plugins missing')
    system = Path(os.environ['SystemRoot'])
    imports = {}
    for path in sorted(install.rglob('*')):
        if path.suffix.lower() not in ('.exe', '.dll', '.pyd') or path.parent == install / 'redist':
            continue
        with path.open('rb') as stream:
            header = stream.read(64)
            require(len(header) == 64 and header[:2] == b'MZ', 'Invalid PE: ' + str(path))
            stream.seek(struct.unpack_from('<I', header, 60)[0])
            require(stream.read(6) == b'PE\0\0\x64\x86', 'Non-x64 package module: ' + str(path))
        text = subprocess.check_output(['dumpbin', '/nologo', '/dependents', str(path)], text=True, errors='replace')
        deps = sorted(set(re.findall(r'^\s*([\w.+-]+\.dll)\s*$', text, re.I | re.M)))
        for dll in deps:
            if (path.parent / dll).is_file() or (install / dll).is_file():
                continue
            name = dll.lower()
            if name.startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            crt = name.startswith(('msvcp14', 'vcruntime14', 'concrt14', 'vccorlib14'))
            require(not crt and (system / 'System32' / dll).is_file(),
                path.name + ' imports an unpackaged DLL: ' + dll)
        imports[path.relative_to(install).as_posix()] = deps
    require('vulkan-1.dll' not in {s.lower() for s in imports['openmw-asset-audit.exe']},
        'Auditor unexpectedly imports a Vulkan renderer')
    before = inventory(install)
    env = dict(os.environ)
    env['PATH'] = os.pathsep.join(map(str, (install, system / 'System32', system)))
    for name in list(env):
        if name.startswith(('QT_', 'OSG_', 'VK_')) or name in ('PYTHONOPTIMIZE', 'PYTHONPATH'):
            env.pop(name)
    commands = []
    for argument in ('--version', '--help'):
        command = [str(install / 'openmw-asset-audit.exe'), argument]
        result = subprocess.run(command, cwd=install, env=env, capture_output=True,
            text=True, errors='replace', timeout=30)
        (output / (argument[2:] + '.log')).write_text(result.stdout + result.stderr, encoding='utf-8')
        require(result.returncode == 0, 'Packaged auditor failed ' + argument)
        if argument == '--version':
            require(commit[:10] in result.stdout + result.stderr, 'Auditor version differs from compiled source')
        commands.append({'command': command, 'returncode': result.returncode, 'timed_out': False})
    command = [sys.executable, str(ROOT / 'apps/assetaudit/test_asset_audit.py'),
        '--executable', str(install / 'openmw-asset-audit.exe'), '--output', str(output / 'fixtures')]
    with (output / 'fixtures.log').open('w', encoding='utf-8') as log:
        result = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=600)
    require(result.returncode == 0, 'Installed auditor native asset fixtures failed')
    receipt = json.loads((output / 'fixtures/regression-receipt.json').read_text(encoding='utf-8'))
    require(receipt['result'] == 'PASS', 'Missing native fixture completion')
    commands.append({'command': command, 'returncode': result.returncode, 'timed_out': False})
    # Execute the new analyzer and tracer with the shipped isolated runtime, not the runner's Python.
    # Fixture/test modules are copied outside the installed package to keep it immutable.
    import shutil
    tests = output / 'usage-test-runner'
    tests.mkdir()
    for name in ('test_asset_audit.py','test_asset_usage.py','asset_usage.py','asset_trace.py','engine-resource-rules.json'):
        shutil.copy2(ROOT/'apps/assetaudit'/name, tests/name)
    command = [str(install/'python/python.exe'), '-B', '-c',
        'import sys,runpy; sys.path.insert(0,sys.argv[1]); sys.argv=sys.argv[2:]; runpy.run_path(sys.argv[0],run_name="__main__")',
        str(tests),str(tests/'test_asset_usage.py'),'--executable',str(install/'openmw-asset-audit.exe'),'--output',str(output/'usage-fixtures')]
    with (output/'usage-fixtures.log').open('w',encoding='utf-8') as log:
        result = subprocess.run(command,cwd=install,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=600)
    require(result.returncode == 0,'Installed usage analyzer, trace or native reference fixtures failed')
    usage_receipt = json.loads((output/'usage-fixtures/usage-regression-receipt.json').read_text(encoding='utf-8'))
    require(usage_receipt['result'] == 'PASS','Missing usage fixture completion')
    commands.append({'command':command,'returncode':result.returncode,'timed_out':False})
    require(inventory(install) == before, 'Auditor changed installed inputs during verification')
    result = {'result': 'PASS', 'commit': commit, 'tree': tree, 'run_id': os.environ['GITHUB_RUN_ID'],
        'run_attempt': os.environ['GITHUB_RUN_ATTEMPT'], 'flags': flags, 'files': before,
        'tracked_source_bytes_verified':tracked_sources, 'cmake_sha256': sha(build / 'CMakeCache.txt'), 'imports': imports, 'commands': commands,
        'fixture_receipt': receipt, 'usage_fixture_receipt':usage_receipt, 'evidence_files': inventory(output),
        'scope': 'Actual standalone x64 Windows CLI and declared native asset fixtures. No gameplay or full user modlist scan is claimed.'}
    (output / 'package-verification.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print('Verified standalone auditor:', len(before), 'files; native fixtures passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--install', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    verify(args.build.resolve(), args.install.resolve(), args.output.resolve())


if __name__ == '__main__':
    main()
