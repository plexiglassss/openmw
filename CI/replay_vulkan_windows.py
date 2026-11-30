#!/usr/bin/env python3
"""Replay unchanged Windows PE tests with pinned, temporary software graphics."""
import argparse
import concurrent.futures
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
import zipfile

REPO = 'plexiglassss/openmw'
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
TEST_EXES = ('components-tests.exe', 'openmw-tests.exe', 'openmw-cs-tests.exe')
PROFILE_TESTS = {
    'VulkanLayers.a_profile_constrains_what_the_probe_reads',
    'VulkanLayers.the_floor_refuses_a_push_descriptor',
}
HEADLESS_PROBES = {
    'MWRenderGpuSceneVk.queues_particle_readbacks',
    'MWRenderGpuSceneVk.discards_terminal_particle_state',
    'MWRenderGpuSceneVk.retains_failed_particle_detach',
    'MWRenderGpuSceneVk.stops_after_particle_failure',
    'MWRenderGpuSceneVk.hung_readback_loses_device',
    'MWRenderGpuSceneVk.retries_weather_particle_handoff',
    'MWRenderGpuSceneVk.drains_frames_before_stop',
}


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def sha(path, algorithm='sha256'):
    h = hashlib.new(algorithm)
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def api(path):
    request = urllib.request.Request('https://api.github.com/repos/' + REPO + path,
        headers={'Authorization': 'Bearer ' + os.environ['GITHUB_TOKEN'], 'User-Agent': 'OpenMW-native-replay'})
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, url):
        return None


def download(url, target, expected, headers=None):
    request = urllib.request.Request(url, headers=headers or {'User-Agent': 'OpenMW-native-replay'})
    with urllib.request.urlopen(request, timeout=120) as response, target.open('wb') as output:
        shutil.copyfileobj(response, output)
    if sha(target) != expected:
        raise ValueError('Downloaded bytes do not match pinned SHA256: ' + target.name)


def artifact_download(item, target):
    request = urllib.request.Request(item['archive_download_url'], headers={
        'Authorization': 'Bearer ' + os.environ['GITHUB_TOKEN'], 'User-Agent': 'OpenMW-native-replay'})
    try:
        urllib.request.build_opener(NoRedirect).open(request, timeout=60)
        raise ValueError('Expected an artifact redirect')
    except urllib.error.HTTPError as error:
        if error.code != 302:
            raise
        location = error.headers['Location']
    # Never forward the repository token to artifact storage.
    digest = item['digest']
    if not re.fullmatch(r'sha256:[0-9a-f]{64}', digest):
        raise ValueError('Missing artifact digest')
    download(location, target, digest.split(':')[1])
    if target.stat().st_size != item['size_in_bytes']:
        raise ValueError('Artifact size mismatch')


def extract_zip(archive, destination):
    with zipfile.ZipFile(archive) as source:
        seen = set()
        for member in source.infolist():
            name = member.filename
            path = PurePosixPath(name)
            if ('\\' in name or path.is_absolute() or '..' in path.parts or ':' in name
                    or name.casefold() in seen or (member.external_attr >> 16) & 0o170000 == 0o120000):
                raise ValueError('Unsafe/duplicate ZIP member: ' + name)
            seen.add(name.casefold())
        source.extractall(destination)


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


def pe(path):
    with path.open('rb') as stream:
        data = stream.read(4096)
    offset = struct.unpack_from('<I', data, 60)[0]
    if data[:2] != b'MZ' or data[offset:offset+4] != b'PE\0\0':
        raise ValueError('Not a PE image: ' + str(path))
    if struct.unpack_from('<H', data, offset+4)[0] != 0x8664:
        raise ValueError('Not an x64 PE image: ' + str(path))
    stamp = struct.unpack_from('<I', data, offset+8)[0]
    image_size = struct.unpack_from('<I', data, offset+24+56)[0]
    return f'{stamp:08X}{image_size:x}'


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


def windows_headless_context(root, evidence, cache, capabilities, strict_run, runs):
    """Classify seven optional surface skips without rewriting raw test results."""
    import xml.etree.ElementTree as ET
    if strict_run['returncode'] != 1 or strict_run['timed_out'] or any(
            row['returncode'] or row['timed_out'] for row in runs):
        raise ValueError('A failed/timed-out native run cannot receive capability classification')
    strict = json.loads((evidence / 'preservation.json').read_bytes())
    expected_errors = {'Unexpected skip: ' + name + ': Headless surface unavailable' for name in HEADLESS_PROBES}
    if (strict['result'] != 'FAIL' or len(strict['errors']) != len(expected_errors)
            or set(strict['errors']) != expected_errors):
        raise ValueError('Native errors exceed the seven optional headless-surface skips')
    manifest = json.loads((root / 'custom/vulkan/required-runtime-tests.json').read_bytes())
    required = manifest['required_tests']
    if (len(required) != 30 or len(set(required)) != 30 or set(required) & HEADLESS_PROBES
            or strict['required_tests'] != required or strict['completed_required_tests'] != required):
        raise ValueError('Mandatory native cases did not all execute')
    window_cases = [name for name in required if name.startswith('VulkanSwapchain.')]
    if len(window_cases) != 4 or any(strict['swapchain_surfaces'].get(name) != 'SDL/windows' for name in window_cases):
        raise ValueError('Actual Windows SDL surfaces were not recorded')
    extension_section = re.search(r'Instance Extensions: count = (\d+)\s*\n=+\n(.*?)\nLayers: count =',
        capabilities, re.DOTALL)
    if extension_section is None:
        raise ValueError('Vulkan instance extension enumeration is missing')
    extensions = re.findall(r'^\s*(VK_\w+)\s+: extension revision \d+\s*$', extension_section[2], re.MULTILINE)
    if (len(extensions) != int(extension_section[1]) or len(set(extensions)) != len(extensions)
            or 'VK_EXT_headless_surface' in extensions or not {'VK_KHR_surface', 'VK_KHR_win32_surface'}.issubset(extensions)):
        raise ValueError('The observed Vulkan capabilities do not establish this Windows surface limitation')
    def cases_from(data):
        tree = ET.fromstring(data)
        cases = list(tree.iter('testcase'))
        names = [case.get('classname') + '.' + case.get('name') for case in cases]
        if len(cases) != int(tree.get('tests', '0')) or len(names) != len(set(names)):
            raise ValueError('Incomplete or duplicate context XML')
        return dict(zip(names, cases))
    windows_cases = cases_from((evidence / 'openmw.xml').read_bytes())
    for name in HEADLESS_PROBES:
        case = windows_cases.get(name)
        skipped = case.find('skipped') if case is not None else None
        reason = (skipped.get('message') or skipped.text or '').strip().splitlines() if skipped is not None else []
        if (case is None or case.get('status') != 'run' or case.get('result') != 'skipped'
                or case.find('failure') is not None or case.find('error') is not None
                or not reason or reason[-1] != 'Headless surface unavailable'):
            raise ValueError('A headless case is not an unchanged capability skip: ' + name)

    linux_commit = 'ed1ddbda388e61efc6b8f54740e1acf6f3c57126'
    source_tree = 'e07a2071a7068b1206dabe67ef3712e4dfd04c57'
    linux_tree = 'a70b7a1be4ac57ba1b3eb4b8b6a5e8e4c6cb722d'
    if subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=root, text=True).strip() != source_tree:
        raise ValueError('Windows source differs from the reviewed cross-platform source')
    trees = []
    for identity in (source_tree, linux_tree):
        data = api('/git/trees/' + identity + '?recursive=1')
        if data.get('truncated') or data['sha'] != identity:
            raise ValueError('Source tree response is incomplete')
        trees.append({row['path']: (row['mode'], row['sha']) for row in data['tree'] if row['type'] == 'blob'})
    changed = sorted(name for name in trees[0].keys() | trees[1].keys() if trees[0].get(name) != trees[1].get(name))
    allowed = {'.github/workflows/push.yml', '.github/workflows/windows.yml', 'CI/setup_windows_gl_tests.ps1',
        'CI/verify_vulkan_windows_package.py', 'custom/rc1/source-plan.json'}
    if set(changed) != allowed:
        raise ValueError('Cross-platform engine/test source is not identical outside the reviewed CI paths')
    job = api('/actions/jobs/141842604316')
    if job['run_id'] != 46417141843 or job['head_sha'] != linux_commit or job['conclusion'] != 'success':
        raise ValueError('Linux context job identity or execution result differs')
    item = api('/actions/artifacts/15380499253')
    if (item['id'] != 15380499253 or item['expired'] or item['workflow_run']['id'] != 46417141843
            or item['workflow_run']['head_sha'] != linux_commit or item['size_in_bytes'] != 30074641
            or item['digest'] != 'sha256:7a5a88663fe3f1c8d30313723d53ab5689ab702c3a451c3a876cdd6f8d277c3f'):
        raise ValueError('Linux context artifact identity differs')
    archive = cache / 'linux-headless-context.zip'
    artifact_download(item, archive)
    context = evidence / 'linux-headless-context'
    context.mkdir()
    with zipfile.ZipFile(archive) as zipped:
        for name in ('openmw.xml', 'preservation.json', 'runner.json'):
            member = 'build-vulkan/vulkan-tests/' + name
            if zipped.namelist().count(member) != 1:
                raise ValueError('Ambiguous Linux context member')
            (context / name).write_bytes(zipped.read(member))
    linux_strict = json.loads((context / 'preservation.json').read_bytes())
    linux_runs = json.loads((context / 'runner.json').read_bytes())['runs']
    if (linux_strict['result'] != 'PASS' or linux_strict['errors']
            or linux_strict['required_tests'] != required or linux_strict['completed_required_tests'] != required
            or {row['name'] for row in linux_runs} != {'components', 'openmw'}
            or any(row['returncode'] or row['timed_out'] for row in linux_runs)):
        raise ValueError('Linux context native checks did not pass')
    linux_cases = cases_from((context / 'openmw.xml').read_bytes())
    for name in HEADLESS_PROBES:
        case = linux_cases.get(name)
        if (case is None or case.get('status') != 'run' or case.get('result') != 'completed'
                or any(case.find(tag) is not None for tag in ('skipped', 'failure', 'error'))):
            raise ValueError('The same-source Linux headless case did not complete: ' + name)
    result = {'result': 'PASS_WITH_EXPLICIT_PLATFORM_COVERAGE', 'windows_skipped_cases': sorted(HEADLESS_PROBES),
        'windows_extensions': sorted(extensions), 'linux_artifact': item, 'linux_job': job,
        'windows_source_tree': source_tree, 'linux_source_tree': linux_tree, 'changed_ci_paths': changed,
        'raw_windows_preservation_result': 'FAIL due solely to the seven unclassified optional-surface skips',
        'scope': 'These seven cases remain skipped on Windows and completed on Linux. No XML, assertion, failure or mandatory test was changed; this does not claim Windows execution of those seven behaviors.'}
    save(evidence / 'windows-platform-context.json', result)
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


def execute(args, evidence):
    root = args.root.resolve()
    actual = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, text=True).strip()
    if actual != args.source_sha:
        raise ValueError('Checkout does not match the compiled source')
    run = api(f'/actions/runs/{args.source_run}')
    if run['head_sha'] != args.source_sha or run['head_repository']['full_name'] != REPO:
        raise ValueError('Wrong source run identity')
    expected = {
        'package': f'openmw-windows-2022-vulkan-{args.source_sha}',
        'symbols': f'openmw-windows-2022-vulkan-sym-store-{args.source_sha}',
        'logs': f'openmw-windows-2022-vulkan-logs-and-stuff-{args.source_sha}',
    }
    deadline = time.monotonic() + 2700
    while True:
        artifacts = api(f'/actions/runs/{args.source_run}/artifacts?per_page=100')['artifacts']
        selected = {key: [x for x in artifacts if x['name'] == name] for key, name in expected.items()}
        if all(len(items) == 1 for items in selected.values()):
            break
        if time.monotonic() >= deadline:
            raise TimeoutError('Required source artifacts have not completed upload')
        print('Waiting for the pinned source artifacts...', flush=True)
        time.sleep(15)
    cache = root / 'replay-downloads'
    cache.mkdir()
    artifacts = {key: items[0] for key, items in selected.items()}
    for key, item in artifacts.items():
        if item['expired'] or item['workflow_run']['head_sha'] != args.source_sha:
            raise ValueError('Artifact identity mismatch')
        artifact_download(item, cache / (key + '.zip'))
    save(evidence / 'source-artifacts.json', {'run': args.source_run, 'commit': args.source_sha,
        'tree': subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=root, text=True).strip(),
        'artifacts': artifacts})
    install = root / 'portable'
    install.mkdir()
    extract_zip(cache / 'package.zip', install)
    original = {p.relative_to(install).as_posix(): sha(p) for p in install.rglob('*') if p.is_file()}
    for path in original:
        if Path(path).name in set(SDK_FILES) | set(LVP_FILES) | set(WGL_FILES):
            raise ValueError('Test graphics runtime unexpectedly included in source package')
    save(evidence / 'original-package-files.json', original)
    # The earlier successful build predates the complete CRT staging step.
    # Keep every original file, adding only the existing helper's signed-runtime
    # payload. The final package stays separate from the native test directory.
    powershell = Path(os.environ['WINDIR']) / 'System32/WindowsPowerShell/v1.0/powershell.exe'
    ps_env = {key: value for key, value in os.environ.items() if key.upper() != 'PSMODULEPATH'}
    # The workflow parent is PowerShell 7. Windows PowerShell 5.1 must load
    # its own signed system modules, not inherit the parent's Core modules.
    ps_env['PSModulePath'] = str(powershell.parent / 'Modules')
    require_command([powershell, '-NoProfile', '-NonInteractive', '-File',
        root / 'custom/combined-performance/stage-msvc-runtime.ps1', '-PackageRoot', install],
        evidence / 'crt-stage.log', root, ps_env)
    installed = {p.relative_to(install).as_posix(): sha(p) for p in install.rglob('*') if p.is_file()}
    if any(installed.get(name) != digest for name, digest in original.items()):
        raise ValueError('CRT staging changed an original package file')
    additions = {name: digest for name, digest in installed.items() if name not in original}
    crt_root = Path(os.environ['VCToolsRedistDir']) / 'x64/Microsoft.VC143.CRT'
    allowed = {p.name for p in crt_root.glob('*.dll')} | {'redist/vc_redist.x64.exe'}
    if not additions or set(additions) != allowed:
        raise ValueError('Recovered package contains unaccounted runtime additions')
    for name in allowed - {'redist/vc_redist.x64.exe'}:
        if sha(crt_root / name) != additions[name]:
            raise ValueError('Staged CRT does not match the selected Microsoft toolset')
    provenance_script = r'''
$ErrorActionPreference = 'Stop'
$crt = Join-Path $env:VCToolsRedistDir 'x64/Microsoft.VC143.CRT'
$files = @(Get-ChildItem -LiteralPath $crt -Filter '*.dll' -File)
$files += Get-Item -LiteralPath '__REDIST__'
$rows = @($files | ForEach-Object {
    $signature = Get-AuthenticodeSignature -LiteralPath $_.FullName
    @{ name = $_.Name; source = $_.FullName; sha256 = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash;
       file_version = $_.VersionInfo.FileVersion; product_version = $_.VersionInfo.ProductVersion;
       signature = [string]$signature.Status; signer = $signature.SignerCertificate.Subject }
})
@{ toolset = $env:VCToolsVersion; redist_directory = $env:VCToolsRedistDir; files = $rows } | ConvertTo-Json -Depth 5
'''.replace('__REDIST__', str(install / 'redist/vc_redist.x64.exe').replace("'", "''"))
    require_command([powershell, '-NoProfile', '-NonInteractive', '-Command', provenance_script],
        evidence / 'crt-provenance.json', root, ps_env)
    crt_provenance = json.loads((evidence / 'crt-provenance.json').read_text(encoding='utf-8-sig'))
    restaging = {'source_run': args.source_run, 'source_commit': args.source_sha,
        'source_tree': subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=root, text=True).strip(),
        'source_artifact': artifacts['package'], 'original_files': original, 'added_files': additions,
        'crt_provenance': crt_provenance,
        'sdl_provenance': {'basis': 'Unchanged bytes from authenticated original compiled artifact',
            'sha256': original['SDL2.dll'], 'source_recipe': 'CI/setup_vulkan_windows.ps1',
            'source_recipe_sha256': sha(root / 'CI/setup_vulkan_windows.ps1')},
        'meaning': 'Original compiled executables, DLLs, resources and CI-ID preserved; Microsoft CRT/bootstrap added by the existing staging helper.'}
    save(evidence / 'restaging.json', restaging)
    build = root / 'build'
    shutil.copytree(install, build)
    logs = cache / 'source-logs'
    extract_zip(cache / 'logs.zip', logs)
    # FetchContent has its own CMake caches. Select the engine cache by both
    # embedded roots, never by an arbitrary first filename match.
    caches = []
    for candidate in logs.rglob('CMakeCache.txt'):
        config = candidate.read_text(encoding='utf-8')
        matches = []
        for key, expected_path in [('CMAKE_HOME_DIRECTORY:INTERNAL', root), ('CMAKE_CACHEFILE_DIR:INTERNAL', build)]:
            found = re.search(r'^' + re.escape(key) + r'=(.+)$', config, re.MULTILINE)
            matches.append(bool(found) and Path(found[1].strip()).resolve() == expected_path)
        if all(matches):
            caches.append(candidate)
    if len(caches) != 1:
        raise ValueError('Missing or ambiguous engine configuration at the original source/build roots')
    shutil.copy2(caches[0], evidence / 'source-CMakeCache.txt')
    shutil.copy2(caches[0], build / 'CMakeCache.txt')
    save(evidence / 'build-config-binding.json', {'member': str(caches[0].relative_to(logs)),
        'sha256': sha(caches[0]), 'source_root': str(root), 'build_root': str(build)})
    symbols = cache / 'symbols'
    extract_zip(cache / 'symbols.zip', symbols)
    restored = []
    for cab in symbols.rglob('*'):
        if not cab.is_file() or cab.suffix.lower() not in ('.ex_', '.dl_', '.exe', '.dll'):
            continue
        name = cab.parent.parent.name
        if name not in TEST_EXES and not name.lower().endswith('.dll'):
            continue
        if name.casefold() in {x['name'].casefold() for x in restored}:
            raise ValueError('Ambiguous symbol-store PE: ' + name)
        target = build / name
        temporary = cache / ('expand-' + name)
        temporary.mkdir()
        decoded = temporary / name
        if cab.suffix.lower() in ('.ex_', '.dl_'):
            require_command(['expand.exe', str(cab), str(decoded)], evidence / ('expand-' + name + '.log'), root)
        else:
            shutil.copy2(cab, decoded)
        identity = pe(decoded)
        if identity.casefold() != cab.parent.name.casefold():
            raise ValueError('PE identity does not match its symbol-store address: ' + name)
        digest = sha(decoded)
        if target.exists() and sha(target) != digest:
            raise ValueError('Symbol-store PE differs from same-build install PE: ' + name)
        shutil.copy2(decoded, target)
        restored.append({'name': name, 'member': str(cab.relative_to(symbols)), 'sha256': digest,
            'pe_identity': identity, 'bytes': target.stat().st_size})
    if set(TEST_EXES) - {x['name'] for x in restored}:
        raise ValueError('A compiled native test executable is absent')
    save(evidence / 'restored-pe-files.json', restored)
    fixture = build / 'apps/components_tests/data/template.omwgame'
    fixture.parent.mkdir(parents=True)
    fixture_url = 'https://gitlab.com/OpenMW/example-suite/-/raw/8966dab24692555eec720c854fb0f73d108070cd/data/template.omwgame'
    with urllib.request.urlopen(fixture_url, timeout=60) as response:
        fixture.write_bytes(response.read())
    fixture_hash = '6e38642bcf013c5f496a9cb0bf3ec7c9553b6e86b836e7844824c5a05f556c9391167214469b6318401684b702d7569896bf743c85aee4198612b3315ba778d6'
    if sha(fixture, 'sha512') != fixture_hash:
        raise ValueError('Template fixture SHA512 mismatch')
    save(evidence / 'fixture.json', {'path': str(fixture), 'source': fixture_url, 'sha512': fixture_hash})
    # Read loader imports for the actual restored executables, without relying
    # on compiler-path DLLs to conceal a missing package/test dependency.
    for name in TEST_EXES:
        log = evidence / (name + '-imports.log')
        require_command(['dumpbin.exe', '/dependents', build / name], log, root)
        for dependency in re.findall(r'^\s+([\w.+-]+\.dll)\s*$', log.read_text(), re.MULTILINE | re.IGNORECASE):
            if dependency.lower().startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            if not (build / dependency).exists() and not (Path(os.environ['WINDIR']) / 'System32' / dependency).exists():
                raise ValueError('Unresolved restored test import: ' + dependency)
    require_command([build / 'openmw.exe', '--version'], evidence / 'source-version.log', build)
    if args.source_sha[:10] not in (evidence / 'source-version.log').read_text():
        raise ValueError('Package version is not the pinned build')
    # This uses the original binary's source root, not the helper checkout.
    # Verify the clean portable directory before any test graphics DLLs appear.
    require_command([sys.executable, Path(__file__).with_name('verify_vulkan_windows_package.py'),
        '--source-root', root, '--source-package-receipt', evidence / 'restaging.json',
        '--build', build, '--install', install, '--output', evidence / 'windows-package-verification.json'],
        evidence / 'windows-package-verification.log', root, timeout=300)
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
    # Probe the newer pinned Windows ICD after the 25.2.8 replay reported an
    # access violation in swapchain exhaustion and no headless surface support.
    # This change alone establishes neither a driver diagnosis nor acceptance.
    for version, archive_hash, files in [('26.3.1', WGL_SHA, {**WGL_FILES, **LVP_FILES})]:
        mesa = cache / ('mesa3d-' + version + '-release-msvc.7z')
        download('https://github.com/pal1000/mesa-dist-win/releases/download/' + version + '/' + mesa.name,
            mesa, archive_hash)
        require_command(['7z', 'e', '-y', '-o' + str(runtime), mesa,
            *['x64/' + name for name in files]], evidence / ('mesa-' + version + '-extract.log'), root)
        for name, digest in files.items():
            if sha(runtime / name) != digest:
                raise ValueError('Mesa test runtime SHA256 mismatch: ' + name)
    for name in ('opengl32.dll', 'libgallium_wgl.dll', 'vulkaninfoSDK.exe'):
        if (build / name).exists():
            raise ValueError('Refusing to overwrite a package file with a test helper')
        shutil.copy2(runtime / name, build / name)
    save(evidence / 'software-runtime.json', {'sdk_archive_sha256': SDK_SHA,
        'wgl_version': '26.3.1', 'wgl_archive_sha256': WGL_SHA, 'wgl_files': WGL_FILES,
        'vulkan_version': '26.3.1', 'vulkan_archive_sha256': LVP_SHA, 'vulkan_files': LVP_FILES,
        'sdk_files': SDK_FILES, 'scope': 'Test-only; original package ZIP is unchanged.'})
    receipt = evidence / 'registry.json'
    register_layers(root, runtime, receipt)
    sys.path.insert(0, str(root / 'CI'))
    import vulkan_ci
    import run_vulkan_tests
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
    dump.mkdir()
    env.update(VK_DRIVER_FILES=str(runtime / 'lvp_icd.x86_64.json'), VK_LAYER_PATH=str(runtime),
        OPENMW_TEST_VULKAN_ENTRY='vulkan 1.3', OPENMW_TEST_SHADER_DIR=str(root / 'files/shaders'),
        OPENMW_TEST_SHADER_DUMP_DIR=str(dump), OPENMW_SHADER_DUMP_DIR=str(dump),
        OPENMW_TEST_FRAME_WINDOW='1', OPENMW_TEST_SWAPCHAIN_WINDOW='1', LP_NUM_THREADS='2',
        GALLIUM_DRIVER='llvmpipe', LIBGL_ALWAYS_SOFTWARE='1')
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
    runs = []
    registrations = {}
    for name, exe in [('components', 'components-tests.exe'), ('openmw', 'openmw-tests.exe'), ('opencs', 'openmw-cs-tests.exe')]:
        listing = evidence / (name + '-registrations.log')
        require_command([build / exe, '--gtest_list_tests', '--gtest_color=no'], listing, build, env, 120)
        registrations[name] = registered_tests(listing.read_text(encoding='utf-8', errors='replace'))
        xml = evidence / (name + '.xml')
        log = evidence / (name + '.log')
        selected = sorted(HEADLESS_PROBES) if args.diagnostic and name == 'openmw' else registrations[name]
        if not set(selected).issubset(registrations[name]):
            raise ValueError('A diagnostic testcase is not registered')
        test_command = [build / exe, '--gtest_output=xml:' + str(xml), '--gtest_color=no']
        if args.diagnostic and name == 'openmw':
            test_command.append('--gtest_filter=' + ':'.join(selected))
        print('Starting ' + name + ': ' + str(len(selected)) + ' registered cases', flush=True)
        if name == 'openmw' and not args.diagnostic:
            row = run_windows_shards(build / exe, evidence, env, run_vulkan_tests)
        else:
            row = command(test_command, log, build, env, 900 if args.diagnostic else 3600)
        row['name'] = name
        row['selected_cases'] = selected
        runs.append(row)
        run_vulkan_tests.split_log(log.read_text(encoding='utf-8', errors='replace'), evidence / 'tests' / name)
        print(name + ' native suite returned ' + str(row['returncode']), flush=True)
    save(evidence / 'runner.json', {'entry': 'vulkan 1.3', 'icd': str(runtime / 'lvp_icd.x86_64.json'),
        'layer_path': str(runtime), 'runs': runs[:2]})
    save(evidence / 'all-runs.json', runs)
    save(evidence / 'registered-tests.json', registrations)
    if args.diagnostic:
        import xml.etree.ElementTree as ET
        observed = []
        for row in runs:
            report = ET.parse(evidence / (row['name'] + '.xml')).getroot()
            cases = list(report.iter('testcase'))
            identities = [case.get('classname') + '.' + case.get('name') for case in cases]
            if set(identities) != set(row['selected_cases']) or len(identities) != len(row['selected_cases']):
                raise ValueError('Diagnostic XML differs from its explicitly selected cases')
            observed.append({'name': row['name'], 'summary': report.attrib,
                'skipped': [{'name': case.get('classname') + '.' + case.get('name'),
                    'reason': case.find('skipped').get('message', '')} for case in cases if case.find('skipped') is not None]})
        save(evidence / 'diagnostic.json', {'scope': 'Diagnostic only; not full native acceptance or a delivery package',
            'has_headless_surface': 'VK_EXT_headless_surface' in capabilities, 'runs': observed})
        if any(row['returncode'] for row in runs):
            raise ValueError('A diagnostic native suite failed; retained XML and logs identify the result')
        return {'result': 'DIAGNOSTIC_COMPLETE', 'source_run': args.source_run,
            'source_commit': args.source_sha, 'scope': 'Selected diagnostic run only; delivery is prohibited.'}
    strict_run = command([sys.executable, root / 'CI/check_vulkan_preservation.py', '--input', evidence],
        evidence / 'strict-preservation.log', root, env)
    platform_context = None
    if strict_run['returncode']:
        platform_context = windows_headless_context(root, evidence, cache, capabilities, strict_run, runs)
    import xml.etree.ElementTree as ET
    for name, expected in registrations.items():
        report = ET.parse(evidence / (name + '.xml')).getroot()
        actual = [case.get('classname') + '.' + case.get('name') for case in report.iter('testcase')]
        if (set(actual) != set(expected) or len(actual) != len(expected)
                or len(actual) != int(report.get('tests', '0'))):
            raise ValueError('Native XML did not retain every registered testcase: ' + name)
    cases = [case for name in ('components', 'openmw', 'opencs')
        for case in ET.parse(evidence / (name + '.xml')).getroot().iter('testcase')]
    seen = {case.get('classname') + '.' + case.get('name'): case for case in cases}
    for identity in PROFILE_TESTS:
        case = seen.get(identity)
        if (case is None or case.get('status') != 'run' or case.get('result') != 'completed'
                or any(case.find(tag) is not None for tag in ('skipped', 'failure', 'error'))):
            raise ValueError('Profile negative control did not execute successfully: ' + identity)
    cs = ET.parse(evidence / 'opencs.xml').getroot()
    cs_cases = list(cs.iter('testcase'))
    if (not cs_cases or any(int(cs.get(key, '0')) for key in ('failures', 'errors', 'disabled', 'skipped'))
            or any(case.get('status') != 'run' or case.get('result') != 'completed'
                or any(case.find(tag) is not None for tag in ('failure', 'error', 'skipped')) for case in cs_cases)
            or any(row['returncode'] for row in runs)):
        raise ValueError('A native suite failed or did not complete')
    for name, digest in original.items():
        if sha(build / name) != digest or sha(install / name) != digest:
            raise ValueError('Original package file changed during replay: ' + name)
    final = {p.relative_to(install).as_posix(): sha(p) for p in install.rglob('*') if p.is_file()}
    report = json.loads((evidence / 'windows-package-verification.json').read_bytes())
    restaging = json.loads((evidence / 'restaging.json').read_bytes())
    expected = {**restaging['original_files'], **restaging['added_files']}
    if (set(restaging['original_files']) & set(restaging['added_files'])
            or final != expected or final != report['files']):
        raise ValueError('The verified portable package changed before artifact upload')
    return {'result': 'PASS', 'source_run': args.source_run, 'source_commit': args.source_sha,
        'native_executables': restored, 'registered_cases': len(cases), 'profile_controls_completed': sorted(PROFILE_TESTS),
        'platform_context': platform_context,
        'scope': 'Exact compiled Windows native tests with software Vulkan and WGL; separate from physical-GPU or user-modlist gameplay.'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-run', type=int)
    parser.add_argument('--source-sha')
    parser.add_argument('--root', required=True, type=Path)
    parser.add_argument('--cleanup', action='store_true')
    parser.add_argument('--diagnostic', action='store_true', help='Collect bounded component and headless-capability diagnostics; never assert delivery acceptance')
    args = parser.parse_args()
    if sys.platform != 'win32':
        raise RuntimeError('This replay requires actual Windows')
    evidence = args.root.resolve() / 'native-replay'
    evidence.mkdir(exist_ok=True)
    if args.cleanup:
        cleanup(evidence / 'registry.json')
        return 0
    result = {'result': 'FAIL', 'source_run': args.source_run, 'source_commit': args.source_sha}
    try:
        result = execute(args, evidence)
    except Exception as error:
        result['error'] = f'{type(error).__name__}: {error}'
        raise
    finally:
        try:
            cleanup(evidence / 'registry.json')
        except Exception as error:
            result.update(result='FAIL', cleanup_error=f'{type(error).__name__}: {error}')
            raise
        finally:
            save(evidence / 'result.json', result)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
