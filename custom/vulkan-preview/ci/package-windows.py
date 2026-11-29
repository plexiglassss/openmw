"""Stage and exercise an isolated experimental x64 preview distribution.

No game assets, configuration, plugins or saves are used. Native Windows parser
tests run from the staged package; Vulkan rendering evidence belongs to Linux.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess

from shaders import digest, revision, verify

ROOT = Path(__file__).resolve().parents[3]
PREVIEW = ROOT / 'custom/vulkan-preview'
DECODERS = ('dds', 'tga', 'png', 'jpeg', 'bmp')


def copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.is_file() and digest(source) != digest(destination):
        raise ValueError('Conflicting package file: ' + str(destination))
    shutil.copy2(source, destination)


def imports(binary):
    with binary.open('rb') as stream:
        if stream.read(2) != b'MZ':
            raise ValueError('Not a Windows executable: ' + str(binary))
        stream.seek(60)
        stream.seek(struct.unpack('<I', stream.read(4))[0])
        if stream.read(6) != b'PE\0\0\x64\x86':
            raise ValueError('Not an x64 Windows executable: ' + str(binary))
    output = subprocess.check_output(['dumpbin', '/nologo', '/dependents', str(binary)],
                                     text=True, errors='replace')
    return sorted(set(re.findall(r'^\s*([\w.+-]+\.dll)\s*$', output, flags=re.I | re.M)))


def stage_runtime(package, deps):
    triplet = deps / 'vcpkg/installed/x64-windows'
    root_bin = triplet / 'bin'
    candidates = {}
    for path in root_bin.rglob('*.dll'):
        candidates.setdefault(path.name.lower(), []).append(path)
    plugin_dirs = list(root_bin.glob('osgPlugins-*'))
    if len(plugin_dirs) != 1:
        raise ValueError('Expected exactly one release OSG plugin directory')
    plugins = plugin_dirs[0]
    for decoder in DECODERS:
        source = plugins / ('osgdb_' + decoder + '.dll')
        if not source.is_file():
            raise ValueError('Missing image decoder: ' + str(source))
        copy(source, package / plugins.name / source.name)
    copy(deps / 'vulkan/bin/vulkan-1.dll', package / 'vulkan-1.dll')
    crt = Path(os.environ['VCToolsRedistDir']) / 'x64/Microsoft.VC143.CRT'
    if not (crt / 'vcruntime140.dll').is_file():
        raise ValueError('The selected MSVC toolchain has no x64 redistributable runtime')
    for path in crt.glob('*.dll'):
        copy(path, package / path.name)
    system = Path(os.environ['SystemRoot']) / 'System32'
    checked = {}
    queue = [path for path in package.rglob('*') if path.suffix.lower() in ('.dll', '.exe')]
    while queue:
        binary = queue.pop()
        relative = binary.relative_to(package).as_posix()
        if relative in checked:
            continue
        dependencies = imports(binary)
        checked[relative] = dependencies
        for dll in dependencies:
            name = dll.lower()
            local = package / dll
            if local.is_file() or (binary.parent / dll).is_file():
                continue
            if name.startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            possible = candidates.get(name, [])
            if possible:
                if len({digest(path) for path in possible}) != 1:
                    raise ValueError('Ambiguous runtime dependency: ' + dll)
                copy(possible[0], local)
                queue.append(local)
            elif name.startswith(('msvcp14', 'vcruntime14', 'concrt14', 'vccorlib14')) or not (system / dll).is_file():
                raise ValueError('Missing package runtime dependency: ' + dll)
    return triplet, plugins.name, checked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--deps', required=True, type=Path)
    parser.add_argument('--shaders', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if os.name != 'nt':
        raise ValueError('This packaging and launch check must execute on Windows')
    build, deps, package = args.build.resolve(), args.deps.resolve(), args.output.resolve()
    if package.exists():
        raise ValueError('Use a fresh preview package directory')
    shader_report = verify(args.shaders)
    lock = json.loads((PREVIEW / 'ci/dependency-lock.json').read_text())
    dependency_report = json.loads((deps / 'dependency-receipt.json').read_text(encoding='utf-8-sig'))
    if dependency_report.get('result') != 'PASS' or dependency_report.get('dependencies') != lock:
        raise ValueError('Dependency receipt does not match the reviewed lock')
    if digest(deps / 'vulkan/bin/vulkan-1.dll') != dependency_report.get('loader_sha256'):
        raise ValueError('The compiled loader differs from its dependency receipt')
    cmake_source = (PREVIEW / 'CMakeLists.txt').read_text()
    if lock['vsg']['commit'] not in cmake_source or lock['vsg']['sha256'] not in cmake_source:
        raise ValueError('The VSG dependency differs from the reviewed source lock')
    subprocess.run(['cmake', '--install', str(build), '--prefix', str(package),
                    '--component', 'VulkanPreview'], check=True)
    for name, row in shader_report['spirv'].items():
        if digest(package / 'shaders' / name) != row['sha256']:
            raise ValueError('Packaged shader differs from Linux validated binary: ' + name)
    triplet, plugins, dependency_imports = stage_runtime(package, deps)
    # Retain copyright texts from the verified dependency archive. Some describe
    # libraries not needed by this small preview; no additional binaries are copied.
    copyrights = list((triplet / 'share').glob('*/copyright'))
    if not copyrights:
        raise ValueError('The OpenMW dependency copyright texts are missing')
    for path in copyrights:
        copy(path, package / 'licenses/dependencies' / (path.parent.name + '.txt'))
    for item in lock['khronos']:
        source = deps / 'source' / (item['repository'] + '-' + item['commit'])
        for path in source.glob('LICENSE*'):
            if path.is_file():
                copy(path, package / 'licenses' / (item['repository'] + '-' + path.name))
            elif path.is_dir():
                shutil.copytree(path, package / 'licenses' / (item['repository'] + '-' + path.name))
    (package / 'licenses/MSVC-RUNTIME-NOTICE.txt').write_text(
        'Microsoft Visual C++ 2022 x64 redistributable runtime files were supplied by the Microsoft toolchain '
        'on the GitHub windows-2022 runner. Their exact hashes are recorded in PREVIEW-PACKAGE-SHA256.json.\n'
        'Microsoft license terms: https://visualstudio.microsoft.com/license-terms/vs2022-ga-enterprise/\n')
    environment = dict(os.environ)
    system = Path(os.environ['SystemRoot'])
    environment['PATH'] = os.pathsep.join(map(str, (package, system / 'System32', system)))
    environment['OSG_LIBRARY_PATH'] = str(package / plugins)
    for name in ('OSG_FILE_PATH', 'VULKAN_SDK', 'VK_DRIVER_FILES', 'VK_ICD_FILENAMES', 'VK_LAYER_PATH'):
        environment.pop(name, None)
    work = build / 'packaged-cpu-fixtures'
    result = subprocess.run([os.sys.executable, str(PREVIEW / 'tests/smoke.py'),
        '--exe', str(package / 'openmw-vulkan-preview.exe'), '--work', str(work), '--cpu-only'],
        env=environment, cwd=package, capture_output=True, text=True, timeout=300)
    print(result.stdout, end='')
    if result.returncode:
        raise RuntimeError('Packaged Windows asset tests failed:\n' + result.stdout + result.stderr)
    summary = json.loads(result.stdout)
    if summary.get('result') != 'passed' or summary.get('vulkan_pixels_executed') is not False:
        raise ValueError('Missing actual Windows CPU execution receipt')
    for name in ('fixture.nif', 'strips.nif', 'tint.nif'):
        copy(work / 'base/meshes' / name, package / 'examples/meshes' / name)
    copy(work / 'base/textures/fixture/checker.tga', package / 'examples/textures/fixture/checker.tga')
    copy(work / 'fixture.bsa', package / 'examples/fixture.bsa')
    wrapper = '@echo off\r\nsetlocal\r\nset "OSG_LIBRARY_PATH=%~dp0' + plugins + '"\r\n"%~dp0openmw-vulkan-preview.exe" %*\r\n'
    (package / 'Preview.cmd').write_bytes(wrapper.encode('ascii'))
    (package / 'Preview-Example.cmd').write_bytes(
        b'@echo off\r\ncall "%~dp0Preview.cmd" --data "%~dp0examples" --model meshes/fixture.nif\r\n')
    (package / 'Inspect-Example.cmd').write_bytes(
        b'@echo off\r\ncall "%~dp0Preview.cmd" --data "%~dp0examples" --model meshes/fixture.nif --inspect\r\n')
    (package / 'EXPERIMENTAL-PREVIEW.txt').write_text(
        'EXPERIMENTAL OpenMW Vulkan asset preview\n\n'
        'Extract this archive into its own new folder. Launch Preview-Example.cmd to view the authored sample.\n'
        'Use Inspect-Example.cmd for parsing without a Vulkan device. Preview.cmd forwards additional arguments.\n'
        'This is a separate static-asset preview, not a playable OpenMW engine. Do not copy it over the RC1 game folder.\n'
        'It does not load or modify game configuration, plugins, Lua or saves.\n'
        'Windows CI executed the parser/asset tests. GPU pixels and validation were executed on Linux lavapipe.\n'
        'A working Vulkan graphics driver is required for rendering on your PC. The package includes the loader, not a GPU driver.\n'
        'See README.md and PROVENANCE.md for supported geometry and remaining renderer work.\n')
    evidence = package / 'verification'
    evidence.mkdir()
    copy(work / 'execution.json', evidence / 'windows-asset-tests.json')
    copy(args.shaders / 'SHADERS.json', evidence / 'linux-shaders.json')
    copy(deps / 'dependency-receipt.json', evidence / 'dependency-receipt.json')
    commit, tree = revision()
    report = {'result': 'PASS', 'experimental': True, 'playable_engine': False,
              'commit': commit, 'tree': tree, 'run_id': os.environ.get('GITHUB_RUN_ID'),
              'source_url': 'https://github.com/' + os.environ.get('GITHUB_REPOSITORY', 'plexiglassss/openmw') + '/tree/' + commit,
              'windows_asset_cases': summary['executed_cases'], 'windows_gpu_execution': False,
              'linux_gpu_cases': shader_report['gpu_cases'], 'imports': dependency_imports,
              'runtime_search_path': 'package and Windows system directories; package-local OSG plugins',
              'authored_examples': True, 'game_assets_included': False}
    (evidence / 'PREVIEW-BUILD.json').write_text(json.dumps(report, indent=2) + '\n')
    files = {}
    for path in sorted(package.rglob('*')):
        if not path.is_file():
            continue
        if path.suffix.lower() in ('.esm', '.esp', '.omwaddon', '.omwgame', '.omwsave'):
            raise ValueError('Unexpected game content in preview package: ' + str(path))
        files[path.relative_to(package).as_posix()] = {'bytes': path.stat().st_size, 'sha256': digest(path)}
    (package / 'PREVIEW-PACKAGE-SHA256.json').write_text(json.dumps({'commit': commit, 'files': files}, indent=2) + '\n')
    print(f'PASS: experimental package, {len(dependency_imports)} verified x64 modules, '
          f'{summary["executed_cases"]} Windows asset cases, {len(files)} inventoried payload files')


if __name__ == '__main__':
    main()
