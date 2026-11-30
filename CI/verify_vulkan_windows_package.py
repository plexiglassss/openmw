#!/usr/bin/env python3
"""Verify and start the installed Vulkan Windows distribution with an isolated DLL path."""

import argparse
import base64
import ctypes
from ctypes import wintypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def smoke_gui(install, name, titles, env, log_path):
    user = ctypes.WinDLL('user32', use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.EnumWindows.argtypes = (callback_type, wintypes.LPARAM)
    user.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    user.IsWindowVisible.argtypes = (wintypes.HWND,)
    user.GetWindowTextW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
    with log_path.open('wb') as log:
        process = subprocess.Popen([str(install / (name + '.exe'))], cwd=install, env=env,
                                   stdout=log, stderr=subprocess.STDOUT)
        seen, accepted, closed = set(), [], set()
        observed_titles = []
        unexpected = set()
        try:
            @callback_type
            def inspect(hwnd, _):
                pid = wintypes.DWORD()
                user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                if pid.value == process.pid and user.IsWindowVisible(hwnd):
                    title = ctypes.create_unicode_buffer(512)
                    user.GetWindowTextW(hwnd, title, len(title))
                    seen.add(title.value)
                    if title.value in titles:
                        accepted.append((hwnd, title.value))
                    elif title.value:
                        unexpected.add(title.value)
                return True

            deadline = time.monotonic() + 60
            while process.poll() is None and time.monotonic() < deadline:
                accepted.clear()
                user.EnumWindows(inspect, 0)
                if unexpected:
                    raise ValueError(name + ' opened unexpected windows: ' + repr(sorted(unexpected)))
                for hwnd, title in accepted:
                    if hwnd not in closed:
                        observed_titles.append(title)
                        closed.add(hwnd)
                        user.PostMessageW(hwnd, 0x0010, 0, 0)  # Close only this owned test window.
                time.sleep(0.2)
            if observed_titles and process.poll() == 0:
                return {'startup_windows': observed_titles, 'exit': 0}
            raise ValueError(name + ' startup window missing; observed ' + repr(sorted(seen)))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--install', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This verification requires actual Windows execution')
    build, install = args.build.resolve(), args.install.resolve()
    cache = (build / 'CMakeCache.txt').read_text(encoding='utf-8-sig')
    flags = {}
    for name in ('OPENMW_USE_VULKAN', 'USE_LUAJIT', 'OPENMW_LOCAL_INSTALL'):
        match = re.search(r'^' + name + r':BOOL=(\S+)\s*$', cache, re.M)
        if not match or match.group(1) not in ('ON', 'TRUE', 'YES', '1'):
            raise ValueError('Required native backend/runtime was not built: ' + name)
        flags[name] = match.group(1)
    spec = importlib.util.spec_from_file_location('distribution', ROOT / 'custom/combined-performance/complete-windows-distribution.py')
    distribution = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(distribution)
    required = [*(name + '.exe' for name in distribution.PUBLIC), *distribution.RUNTIME,
                'redist/vc_redist.x64.exe', 'vulkan-1.dll', 'SDL2.dll', 'lua51.dll',
                'defaults.bin', 'defaults-cs.bin', 'openmw.cfg', 'gamecontrollerdb.txt',
                'platforms/qwindows.dll', 'Run-Vulkan.cmd', 'VULKAN-EXPERIMENTAL.txt',
                'licenses/VulkanRT-License.txt', 'licenses/SDL2-License.txt',
                'vulkan-dependencies.json']
    missing = [name for name in required if not (install / name).is_file()]
    if missing:
        raise ValueError('Incomplete Windows package: ' + ', '.join(missing))
    for name in ('opengl32.dll', 'libgallium_wgl.dll'):
        if (install / name).exists():
            raise ValueError('Test-only OpenGL runtime entered the installed package: ' + name)

    compared = {}
    for name in ('Run-Vulkan.cmd', 'VULKAN-EXPERIMENTAL.txt'):
        compared[name] = ROOT / 'custom/vulkan' / name
    compared['openmw.cfg'] = ROOT / 'files/openmw.cfg.local'
    for name in ('VulkanRT-License.txt', 'SDL2-License.txt'):
        compared['licenses/' + name] = build / 'licenses' / name
    for name in ('vulkan-dependencies.json', 'defaults.bin', 'defaults-cs.bin'):
        compared[name] = build / name
    compared['SDL2.dll'] = Path(os.environ['OPENMW_VULKAN_SDL_ROOT']) / 'bin/SDL2.dll'
    compared['vulkan-1.dll'] = Path(os.environ['OPENMW_VULKAN_ROOT']) / 'bin/vulkan-1.dll'
    resources = sorted(path for path in (build / 'resources').rglob('*') if path.is_file())
    if not resources:
        raise ValueError('Build has no engine resources')
    for path in resources:
        compared[path.relative_to(build).as_posix()] = path
    for name, source in compared.items():
        target = install / name
        if not target.is_file() or digest(target) != digest(source):
            raise ValueError('Installed file differs from build/source: ' + name)
    for name, source in [('defaults.bin', 'settings-default.cfg'), ('defaults-cs.bin', 'openmw-cs.cfg')]:
        decoded = base64.b64decode(b''.join((install / name).read_bytes().split()), validate=True)
        if decoded != (ROOT / 'files' / source).read_bytes():
            raise ValueError('Encoded defaults differ from source: ' + name)
    builtin = distribution.confirm_builtin_lua(install)

    system = Path(os.environ['SystemRoot'])
    imports = {}
    for binary in sorted(install.rglob('*')):
        if binary.suffix.lower() not in ('.exe', '.dll') or binary.parent == install / 'redist':
            continue
        with binary.open('rb') as stream:
            header = stream.read(64)
            if len(header) != 64 or header[:2] != b'MZ':
                raise ValueError('Invalid PE file: ' + str(binary))
            stream.seek(struct.unpack_from('<I', header, 60)[0])
            if stream.read(6) != b'PE\0\0\x64\x86':
                raise ValueError('Expected x64 PE file: ' + str(binary))
        output = subprocess.check_output(['dumpbin', '/nologo', '/dependents', str(binary)], text=True, errors='replace')
        deps = sorted(set(re.findall(r'^\s*([\w.+-]+\.dll)\s*$', output, re.I | re.M)))
        for dll in deps:
            name = dll.lower()
            if (binary.parent / dll).is_file() or (install / dll).is_file():
                continue
            if name.startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            crt = name.startswith(('msvcp14', 'vcruntime14', 'concrt14', 'vccorlib14'))
            if not crt and (system / 'System32' / dll).is_file():
                continue
            raise ValueError(binary.name + ' imports an unpackaged DLL: ' + dll)
        imports[binary.relative_to(install).as_posix()] = deps
    if 'vulkan-1.dll' not in {name.lower() for name in imports['openmw.exe']}:
        raise ValueError('Packaged engine has no native Vulkan loader import')

    env = os.environ.copy()
    env['PATH'] = os.pathsep.join(map(str, (install, system / 'System32', system)))
    for name in ('QT_PLUGIN_PATH', 'QT_QPA_PLATFORM_PLUGIN_PATH', 'QT_QPA_PLATFORM', 'OSG_LIBRARY_PATH'):
        env.pop(name, None)
    version = subprocess.run([str(install / 'openmw.exe'), '--version'], cwd=install, env=env,
                             capture_output=True, text=True, errors='replace', timeout=30)
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    if version.returncode != 0 or commit[:10] not in version.stdout + version.stderr:
        raise ValueError('Packaged engine version/startup does not match this commit')
    # Reuse the existing real CLI sample and editor-window smoke checks.
    observed = distribution.smoke_tools(install)
    observed['openmw'] = {'argument': '--version', 'exit': version.returncode}
    for name in ('openmw-iniimporter', 'openmw-navmeshtool'):
        help_result = subprocess.run([str(install / (name + '.exe')), '--help'], cwd=install, env=env,
                                     capture_output=True, timeout=30)
        if help_result.returncode != 0 or b'--help' not in help_result.stdout + help_result.stderr:
            raise ValueError(name + ' --help did not complete successfully')
        observed[name] = {'argument': '--help', 'exit': help_result.returncode}
    observed['openmw-launcher'] = smoke_gui(install, 'openmw-launcher', {'OpenMW Launcher', 'First run'}, env,
                                          build / 'vulkan-package-launcher.log')
    observed['openmw-wizard'] = smoke_gui(install, 'openmw-wizard', {'OpenMW Wizard'}, env,
                                        build / 'vulkan-package-wizard.log')
    if set(observed) != set(distribution.PUBLIC):
        raise ValueError('Public application startup coverage is incomplete')
    result = {'result': 'PASS', 'commit': commit, 'build_flags': flags,
              'tree': subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=ROOT, text=True).strip(),
              'engine_version': version.stdout + version.stderr, 'public_application_startup': observed,
              'imports': imports, 'resource_files_compared': len(resources), 'builtin_lua': builtin,
              'files': {p.relative_to(install).as_posix(): digest(p) for p in sorted(install.rglob('*')) if p.is_file()},
              'scope': 'Actual Windows packaged application startup, x64/import closure and exact resources. Hardware Vulkan gameplay and user-modlist compatibility are separate.'}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print('PASS: installed Windows applications start; runtime closure and resources match the built package')


if __name__ == '__main__':
    main()
