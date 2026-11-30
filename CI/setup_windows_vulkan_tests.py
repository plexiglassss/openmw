#!/usr/bin/env python3
"""Stage pinned software Vulkan for disposable Windows CI, after packaging."""
import argparse
import concurrent.futures
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import urllib.request
import xml.etree.ElementTree as ET


SDK_SHA = '81f474711e9042f4cd22b31b2f7a8870db2e428b21586fb43dd80150be97310d'


WGL_SHA = '64e84cf13d67dd354640bf443ed0445e6a83afd06a5729f0750b3744d633b3f1'


LVP_SHA = WGL_SHA


SDK_FILES = {
    'VkLayer_khronos_profiles.dll': '45a441cc988675a85136fdf7e959e95e9120369534add86e17f8a1f788b14e54',
    'VkLayer_khronos_profiles.json': '9b8320d1b29fe17c84053fc479f38b6b2a5455dfa63d5f1eba4bdf531bd32ab1',
    'VkLayer_khronos_validation.dll': '9725ce7a9225f42f8961c433dacae4cc8fae3a16e95ef1d0a7c7e8bc09132c40',
    'VkLayer_khronos_validation.json': '20d3ef44fe96aa41fceefab2308892f9d4b346d23eebfe8b5e1690715f23f472',
    'vulkaninfoSDK.exe': 'a768cb815af3de5366721f4e014d41f5dcb1c8eaa0faeb04d28af1a630a1f04a',
}


LVP_FILES = {
    'vulkan_lvp.dll': 'ed801c8c08f085ddc4b006fbd7f5e5470cfb9a371575b5595aa2d21941687b2f',
    'lvp_icd.x86_64.json': '88e3d37e12ed0947950ee39416f3395bd17cd86d3e18f69d4f834bb0716b082b',
}


WGL_FILES = {
    'opengl32.dll': '2ae2472a335b400bbc0d16b99981feacb3a7653eb4add6f694ac0e6d6351bbb3',
    'libgallium_wgl.dll': '8f6a0670aaf73604ea0ad8241af583a4ebc21d8a0c112102fafe2bf7695ef6c4',
}


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def sha(path, algorithm='sha256'):
    h = hashlib.new(algorithm)
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def download(url, target, expected, headers=None):
    request = urllib.request.Request(url, headers=headers or {'User-Agent': 'OpenMW-native-replay'})
    with urllib.request.urlopen(request, timeout=120) as response, target.open('wb') as output:
        shutil.copyfileobj(response, output)
    if sha(target) != expected:
        raise ValueError('Downloaded bytes do not match pinned SHA256: ' + target.name)


def command(args, log, cwd, env=None, timeout=3600):
    started = time.monotonic()
    with log.open('w', encoding='utf-8') as stream:
        try:
            result = subprocess.run([str(x) for x in args], cwd=cwd, env=env, stdout=stream,
                stderr=subprocess.STDOUT, timeout=timeout)
            code, timed_out = result.returncode, False
        except subprocess.TimeoutExpired:
            code, timed_out = 124, True
    return {'command': [str(x) for x in args], 'returncode': code, 'timed_out': timed_out,
        'seconds': round(time.monotonic() - started, 3)}


def require_command(args, log, cwd, env=None, timeout=3600):
    row = command(args, log, cwd, env, timeout)
    if row['returncode']:
        raise RuntimeError('Command failed; see ' + log.name)
    return row


def module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def register_layers(root, runtime, receipt):
    import winreg
    entries = []
    for key, name in [
        (r'SOFTWARE\Khronos\Vulkan\Drivers', 'lvp_icd.x86_64.json'),
        (r'SOFTWARE\Khronos\Vulkan\ExplicitLayers', 'VkLayer_khronos_validation.json'),
        (r'SOFTWARE\Khronos\Vulkan\ExplicitLayers', 'VkLayer_khronos_profiles.json'),
    ]:
        value = str((runtime / name).resolve())
        with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, key, 0,
                winreg.KEY_READ | winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
            try:
                previous, kind = winreg.QueryValueEx(handle, value)
            except FileNotFoundError:
                previous, kind = None, None
        entries.append({'key': key, 'value': value, 'previous': previous, 'kind': kind})
    state = {'state': 'planned', 'runtime': str(runtime.resolve()), 'entries': entries}
    save(receipt, state)
    for entry in entries:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, entry['key'], 0,
                winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
            winreg.SetValueEx(handle, entry['value'], 0, winreg.REG_DWORD, 0)
    state['state'] = 'registered'
    save(receipt, state)


def cleanup(receipt):
    import winreg
    if not receipt.exists():
        return
    state = json.loads(receipt.read_text(encoding='utf-8'))
    if state['state'] == 'restored':
        return
    for entry in state['entries']:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, entry['key'], 0,
                winreg.KEY_READ | winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
            try:
                current, kind = winreg.QueryValueEx(handle, entry['value'])
            except FileNotFoundError:
                if entry['kind'] is not None:
                    winreg.SetValueEx(handle, entry['value'], 0, entry['kind'], entry['previous'])
                continue
            if (current, kind) not in [(0, winreg.REG_DWORD), (entry['previous'], entry['kind'])]:
                raise ValueError('Private registry value changed during replay; refusing to overwrite it')
            if entry['kind'] is None:
                winreg.DeleteValue(handle, entry['value'])
            else:
                winreg.SetValueEx(handle, entry['value'], 0, entry['kind'], entry['previous'])
    state['state'] = 'restored'
    save(receipt, state)


def cleaned_test_env(root, build, evidence):
    runtime = root / 'deps/windows-vulkan-tests/software-vulkan'
    import vulkan_ci
    # Vulkan's loader, Profiles layer and implicit layers accept additional
    # overrides beyond the donor runner's list. Do not inherit any of them.
    env = {name: value for name, value in vulkan_ci.clean_env().items()
        if not name.upper().startswith(('VK_', 'MESA_VK_', 'GTEST_'))
        and name.upper() not in {'MESA_LOADER_DRIVER_OVERRIDE', 'QT_PLUGIN_PATH',
            'QML2_IMPORT_PATH', 'QML_IMPORT_PATH', 'OSG_LIBRARY_PATH', 'OSG_FILE_PATH'}}
    windows = Path(os.environ['WINDIR'])
    env['PATH'] = os.pathsep.join(str(path) for path in (
        build, windows / 'System32', windows, windows / 'System32/WindowsPowerShell/v1.0'))
    dump = evidence / 'shader-dump'
    dump.mkdir(exist_ok=True)
    env.update(VK_DRIVER_FILES=str(runtime / 'lvp_icd.x86_64.json'), VK_LAYER_PATH=str(runtime),
        OPENMW_TEST_VULKAN_ENTRY='vulkan 1.3', OPENMW_TEST_SHADER_DIR=str(root / 'files/shaders'),
        OPENMW_TEST_SHADER_DUMP_DIR=str(dump), OPENMW_SHADER_DUMP_DIR=str(dump),
        OPENMW_TEST_FRAME_WINDOW='1', OPENMW_TEST_SWAPCHAIN_WINDOW='1', LP_NUM_THREADS='2',
        GALLIUM_DRIVER='llvmpipe', LIBGL_ALWAYS_SOFTWARE='1')
    return env


def stage(root, build, evidence):
    cache = root / 'deps/windows-vulkan-tests'
    cache.mkdir(parents=True, exist_ok=True)
    runtime = cache / 'software-vulkan'
    runtime.mkdir()
    sdk = cache / 'vulkansdk-windows-X64-1.4.357.0.exe'
    download('https://sdk.lunarg.com/sdk/download/1.4.357.0/windows/' + sdk.name, sdk, SDK_SHA,
        {'User-Agent': 'curl/8.0', 'Range': 'bytes=0-287971023'})
    extractor = module(Path(__file__).with_name('extract_vulkan_sdk.py'), 'sdk_extract')
    for payload in extractor.find_archives(sdk):
        embedded = cache / 'sdk-payload.7z'
        embedded.write_bytes(payload)
        require_command(['7z', 'e', '-y', '-o' + str(runtime), embedded,
            *['Bin/' + name for name in SDK_FILES]], evidence / 'sdk-extract.log', root)
    for name, digest in SDK_FILES.items():
        if sha(runtime / name) != digest:
            raise ValueError('SDK test runtime SHA256 mismatch: ' + name)
    # Use the SDK/ICD bytes validated by the previous native Windows run.
    for version, archive_hash, files in [('26.3.1', WGL_SHA, {**WGL_FILES, **LVP_FILES})]:
        mesa = cache / ('mesa3d-' + version + '-release-msvc.7z')
        download('https://github.com/pal1000/mesa-dist-win/releases/download/' + version + '/' + mesa.name,
            mesa, archive_hash)
        require_command(['7z', 'e', '-y', '-o' + str(runtime), mesa,
            *['x64/' + name for name in files]], evidence / ('mesa-' + version + '-extract.log'), root)
        for name, digest in files.items():
            if sha(runtime / name) != digest:
                raise ValueError('Mesa test runtime SHA256 mismatch: ' + name)
    for name in ('vulkaninfoSDK.exe',):
        if (build / name).exists():
            raise ValueError('Refusing to overwrite a package file with a test helper')
        shutil.copy2(runtime / name, build / name)
    save(evidence / 'software-runtime.json', {'sdk_archive_sha256': SDK_SHA,
        'wgl_version': '26.3.1', 'wgl_archive_sha256': WGL_SHA, 'wgl_files': WGL_FILES,
        'vulkan_version': '26.3.1', 'vulkan_archive_sha256': LVP_SHA, 'vulkan_files': LVP_FILES,
        'sdk_files': SDK_FILES, 'scope': 'Test-only; original package ZIP is unchanged.'})
    receipt = evidence / 'registry.json'
    register_layers(root, runtime, receipt)
    env = cleaned_test_env(root, build, evidence)
    require_command(['whoami.exe', '/groups'], evidence / 'token-groups.log', root)
    require_command([build / 'vulkaninfoSDK.exe'], evidence / 'vulkan-capabilities.log', build, env, 120)
    capabilities = (evidence / 'vulkan-capabilities.log').read_text(encoding='utf-8', errors='replace')
    for word in ('VK_LAYER_KHRONOS_validation', 'VK_LAYER_KHRONOS_profiles', 'DRIVER_ID_MESA_LLVMPIPE'):
        if word not in capabilities:
            raise ValueError('Actual Vulkan preflight did not discover ' + word)
    if set(re.findall(r'driverID\s*=\s*(\S+)', capabilities)) != {'DRIVER_ID_MESA_LLVMPIPE'}:
        raise ValueError('The disposable test environment contains an unexpected Vulkan driver')
    for feature in ('fragmentShaderPixelInterlock', 'shaderBufferInt64Atomics', 'shaderInt64',
            'fragmentStoresAndAtomics', 'bufferDeviceAddress'):
        if not re.search(re.escape(feature) + r'\s*=\s*true', capabilities):
            raise ValueError('Required software Vulkan capability absent: ' + feature)

    exported = {key: value for key, value in env.items() if key.startswith(('VK_', 'OPENMW_TEST_', 'OPENMW_SHADER_'))
        or key in ('LP_NUM_THREADS', 'GALLIUM_DRIVER', 'LIBGL_ALWAYS_SOFTWARE')}
    save(evidence / 'environment.json', exported)
    save(evidence / 'setup.json', {'result': 'PASS', 'scope': 'Disposable CI runtime only; packaged files unchanged.'})


def registered_tests(text):
    suite = None
    result = []
    for line in text.splitlines():
        clean = line.split('#', 1)[0].rstrip()
        if clean and not clean.startswith(' ') and clean.endswith('.'):
            suite = clean
        elif clean.startswith('  ') and suite is not None:
            name = clean.strip()
            if name and not any(c.isspace() for c in name):
                result.append(suite + name)
    if not result or len(result) != len(set(result)):
        raise ValueError('Invalid native test registration list')
    return result

def run_windows_shards(binary, evidence, env, runner):
    """Execute both complete GoogleTest partitions with isolated Windows temp/cache paths."""
    started = time.monotonic()
    folder = evidence / 'shards'
    folder.mkdir()
    def run_one(index):
        private = folder / str(index)
        for child in ('tmp', 'cache', 'dump'):
            (private / child).mkdir(parents=True)
        child_env = dict(env)
        child_env.update(GTEST_TOTAL_SHARDS='2', GTEST_SHARD_INDEX=str(index),
            TMP=str(private / 'tmp'), TEMP=str(private / 'tmp'), TMPDIR=str(private / 'tmp'),
            MESA_SHADER_CACHE_DIR=str(private / 'cache'), XDG_CACHE_HOME=str(private / 'cache'),
            OPENMW_TEST_SHADER_DUMP_DIR=str(private / 'dump'), OPENMW_SHADER_DUMP_DIR=str(private / 'dump'))
        row = command([binary, '--gtest_filter=*', '--gtest_color=no',
            '--gtest_output=xml:' + str(folder / ('openmw-' + str(index) + '.xml'))],
            folder / ('openmw-' + str(index) + '.log'), binary.parent, child_env, 3600)
        row['index'] = index
        row['isolation'] = {key: child_env[key] for key in ('GTEST_TOTAL_SHARDS', 'GTEST_SHARD_INDEX', 'TMP', 'TEMP',
            'TMPDIR', 'MESA_SHADER_CACHE_DIR', 'XDG_CACHE_HOME', 'OPENMW_TEST_SHADER_DUMP_DIR', 'OPENMW_SHADER_DUMP_DIR')}
        print('openmw shard ' + str(index) + ' returned ' + str(row['returncode']), flush=True)
        return row
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as executor:
        rows = list(executor.map(run_one, range(2)))
    runner.merge_xml([folder / ('openmw-' + str(index) + '.xml') for index in range(2)], evidence / 'openmw.xml')
    (evidence / 'openmw.log').write_text(''.join((folder / ('openmw-' + str(index) + '.log')).read_text(
        encoding='utf-8', errors='replace') for index in range(2)), encoding='utf-8')
    failures = [row['returncode'] for row in rows if row['returncode']]
    return {'command': rows[0]['command'], 'returncode': failures[0] if failures else 0,
        'timed_out': any(row['timed_out'] for row in rows), 'seconds': round(time.monotonic() - started, 3), 'shards': rows}


def run_suite(root, build, evidence, name):
    if json.loads((evidence / 'setup.json').read_text())['result'] != 'PASS':
        raise ValueError('Software Vulkan staging has not passed')
    env = cleaned_test_env(root, build, evidence)
    binary = build / (name + '.exe')
    listing = evidence / (name + '-registrations.log')
    require_command([binary, '--gtest_list_tests', '--gtest_color=no'], listing, build, env, 120)
    expected = set(registered_tests(listing.read_text(encoding='utf-8', errors='replace')))
    save(evidence / (name + '-registrations.json'), sorted(expected))
    if name == 'openmw-tests':
        import run_vulkan_tests
        row = run_windows_shards(binary, evidence, env, run_vulkan_tests)
        shutil.copy2(evidence / 'openmw.xml', build / (name + '.xml'))
    else:
        row = command([binary, '--gtest_filter=*', '--gtest_color=no',
            '--gtest_output=xml:' + str(build / (name + '.xml'))],
            evidence / (name + '.log'), build, env, 3600)
    save(evidence / (name + '-run.json'), row)
    if row['returncode']:
        raise RuntimeError(name + ' failed; see the preserved native test log')
    cases = list(ET.parse(build / (name + '.xml')).getroot().iter('testcase'))
    observed = [case.get('classname') + '.' + case.get('name') for case in cases]
    if len(observed) != len(set(observed)) or set(observed) != expected:
        raise ValueError('Native suite did not report every registered case exactly once')
    if any(case.find('failure') is not None or case.find('error') is not None for case in cases):
        raise ValueError('Native suite reported a failure')
    required = set(json.loads((root / 'custom/vulkan/required-runtime-tests.json').read_text())['required_tests'])
    completed = {case.get('classname') + '.' + case.get('name') for case in cases
        if case.get('status') == 'run' and case.get('result') == 'completed'
        and all(case.find(tag) is None for tag in ('skipped', 'failure', 'error'))}
    missing = (required & expected) - completed
    if missing:
        raise ValueError('Required native tests did not execute: ' + ', '.join(sorted(missing)))
    print(name + ': all ' + str(len(expected)) + ' registered cases accounted for; raw skips preserved', flush=True)


def verify_required(root, build, evidence):
    required = set(json.loads((root / 'custom/vulkan/required-runtime-tests.json').read_text())['required_tests'])
    registered, completed, surfaces = set(), set(), {}
    for name in ('components-tests', 'openmw-tests'):
        registered.update(json.loads((evidence / (name + '-registrations.json')).read_text()))
        row = json.loads((evidence / (name + '-run.json')).read_text())
        if row['returncode'] or row['timed_out']:
            raise ValueError('Native suite did not exit successfully: ' + name)
        for case in ET.parse(build / (name + '.xml')).getroot().iter('testcase'):
            if (case.get('status') == 'run' and case.get('result') == 'completed'
                    and all(case.find(tag) is None for tag in ('skipped', 'failure', 'error'))):
                completed.add(case.get('classname') + '.' + case.get('name'))
                identity = case.get('classname') + '.' + case.get('name')
                for prop in case.findall('properties/property'):
                    if prop.get('name') == 'swapchain_surface':
                        surfaces[identity] = prop.get('value')
    result = {'required': sorted(required), 'completed_required': sorted(required & completed),
        'missing_registrations': sorted(required - registered), 'not_completed': sorted(required - completed)}
    result['window_surfaces'] = surfaces
    result['missing_windows'] = sorted(name for name in required if name.startswith('VulkanSwapchain.')
        and surfaces.get(name) != 'SDL/windows')
    result['result'] = 'FAIL' if any(result[key] for key in
        ('missing_registrations', 'not_completed', 'missing_windows')) else 'PASS'
    save(evidence / 'required-tests.json', result)
    if result['result'] != 'PASS':
        raise ValueError('Required native test gate failed: ' + json.dumps(result))
    print('All ' + str(len(required)) + ' mandatory native tests registered and completed', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path.cwd())
    parser.add_argument('--build', type=Path, default=Path('build'))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--cleanup', action='store_true')
    mode.add_argument('--verify', action='store_true')
    mode.add_argument('--run', choices=('components-tests', 'openmw-tests', 'openmw-cs-tests'))
    args = parser.parse_args()
    root = args.root.resolve()
    build = args.build.resolve()
    evidence = build / 'windows-vulkan-tests'
    evidence.mkdir(parents=True, exist_ok=True)
    if args.cleanup:
        cleanup(evidence / 'registry.json')
    elif args.verify:
        verify_required(root, build, evidence)
    elif args.run:
        run_suite(root, build, evidence, args.run)
    else:
        try:
            stage(root, build, evidence)
        except BaseException:
            cleanup(evidence / 'registry.json')
            raise


if __name__ == '__main__':
    main()
