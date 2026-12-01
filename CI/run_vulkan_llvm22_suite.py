#!/usr/bin/env python3
"""Full unchanged a3 native suites on an explicitly separate LLVM22 runtime.

This does not satisfy or bypass the original same-source/same-run package gate.
"""
import argparse
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import time
import urllib.request
import zipfile

import vulkan_gi_replay as replay

require, sha, save = replay.require, replay.sha, replay.save
COMPILED_SOURCE = Path('/home/runner/work/openmw/openmw/source')
COMPONENTS_SHA = 'c5a02df50e585d30637085b3c69973b37be1f7af6f61dfcf9b24c4a885f262b1'
LLVM_SHA = '3f02d721ee01ce618a2317fe5552ab3bbd44331cd6d65e602dae2876fbf35e2e'
FIXTURE_URL = 'https://gitlab.com/OpenMW/example-suite/-/raw/8966dab24692555eec720c854fb0f73d108070cd/data/template.omwgame'
FIXTURE_SHA512 = '6e38642bcf013c5f496a9cb0bf3ec7c9553b6e86b836e7844824c5a05f556c9391167214469b6318401684b702d7569896bf743c85aee4198612b3315ba778d6'
NATIVE_HASHES = {'components-tests': COMPONENTS_SHA, 'openmw-tests': replay.ENGINE_SHA}
CHECK_FILES = ('run_vulkan_tests.py', 'check_vulkan_tests.py', 'check_vulkan_preservation.py',
               'windows_vulkan_native.py', 'setup_windows_vulkan_tests.py', 'vulkan_ci.py')
FEATURES = ('fragmentShaderPixelInterlock', 'shaderBufferInt64Atomics', 'shaderInt64',
            'fragmentStoresAndAtomics', 'bufferDeviceAddress')
PREFIXES = ('VK_', 'MESA_', 'GALLIVM_', 'GALLIUM_', 'LP_', 'LLVM_', 'GTEST_', 'OPENMW_', 'SDL_', 'LD_', 'LIBGL_')
SCOPE = 'FULL_RETAINED_A3_LINUX_EXECUTION_ON_CHANGED_RUNTIME_NOT_DEFAULT_SAME_RUN_PACKAGE_ACCEPTANCE'


def read(path):
    return json.loads(Path(path).read_text())


def execution_identity():
    result = {key: os.environ.get(env) for key, env in (
        ('workflow_commit', 'GITHUB_SHA'), ('run_id', 'GITHUB_RUN_ID'),
        ('run_attempt', 'GITHUB_RUN_ATTEMPT'), ('repository', 'GITHUB_REPOSITORY'))}
    require(result['repository'] == replay.REPOSITORY and re.fullmatch(r'[0-9a-f]{40}', result['workflow_commit'] or '')
            and all(re.fullmatch(r'[1-9][0-9]*', result[key] or '') for key in ('run_id', 'run_attempt')),
            'Missing or invalid actual workflow execution identity')
    workflow = Path(__file__).resolve().parents[1]
    require(replay.common.git(workflow, 'rev-parse', 'HEAD') == result['workflow_commit'],
            'Workflow checkout differs from real GITHUB_SHA')
    require(not replay.common.git(workflow, 'status', '--porcelain', '--untracked-files=no'),
            'Tracked workflow/helper source changed')
    return result


def manifest(folder):
    result = {}
    for path in sorted(folder.rglob('*')):
        require(not path.is_symlink(), 'Unexpected symbolic link: ' + str(path))
        if path.is_file():
            result[path.relative_to(folder).as_posix()] = sha(path)
    return result


def elf_interpreter(path):
    data = Path(path).read_bytes()
    require(len(data) >= 64 and data[:6] == b'\x7fELF\x02\x01'
            and struct.unpack_from('<H', data, 18)[0] == 62, 'Expected x86_64 little-endian ELF: ' + str(path))
    offset, size, count = struct.unpack_from('<Q', data, 32)[0], *struct.unpack_from('<HH', data, 54)
    require(size >= 56 and count < 1024 and offset + size * count <= len(data), 'Invalid ELF program table')
    values = []
    for index in range(count):
        start = offset + size * index
        if struct.unpack_from('<I', data, start)[0] == 3:
            position, length = struct.unpack_from('<Q', data, start + 8)[0], struct.unpack_from('<Q', data, start + 32)[0]
            require(1 < length < 4096 and position + length <= len(data), 'Invalid ELF interpreter range')
            raw = data[position:position + length]
            require(raw.endswith(b'\0') and b'\0' not in raw[:-1], 'Invalid ELF interpreter string')
            values.append(Path(os.fsdecode(raw[:-1])))
    require(len(values) == 1 and values[0].is_absolute(), 'Missing/ambiguous ELF interpreter')
    return values[0]


def verify_host_loader(binaries, retained_loader):
    expected = sha(retained_loader)
    result = {}
    for binary in binaries:
        interpreter = elf_interpreter(binary)
        require(interpreter.is_file() and sha(interpreter) == expected,
                'Host ELF loader differs from captured loader; direct unchanged ELF execution is unavailable')
        result[binary.name] = {'interpreter': str(interpreter), 'resolved': str(interpreter.resolve()), 'sha256': expected}
    return result


def needed(path):
    text = subprocess.check_output(['readelf', '-d', str(path)], text=True)
    return re.findall(r'\(NEEDED\).*?\[([^\]]+)\]', text)


def verify_runtime(evidence, execution):
    binding = read(evidence / 'build-binding.json')
    require(binding.get('schema') == 1 and binding.get('scope') ==
            'ISOLATED_LLVM22_LAVAPIPE_RUNTIME_NOT_GAME_PACKAGE_OR_TEST_ACCEPTANCE', 'Wrong runtime build receipt')
    require(binding['execution'] == execution, 'Runtime build belongs to another workflow/run/attempt')
    require(binding['mesa']['version'] == '26.3.1'
            and binding['mesa']['sha256'] == replay.DEBUG_GROUNDING['archive_sha256']
            and binding['llvm']['version'] == '22.1.8'
            and binding['llvm']['shared_library_sha256'] == LLVM_SHA, 'Unexpected Mesa/LLVM build pins')
    expected = {'libvulkan_lvp.so', 'libLLVM.so.22.1', 'lvp_icd.json'}
    require(set(binding['runtime_files']) == expected and set(manifest(evidence / 'payload')) == expected,
            'Missing/extra runtime payload files')
    for name, row in binding['runtime_files'].items():
        path = evidence / 'payload' / name
        require(path.stat().st_size == row['bytes'] and sha(path) == row['sha256'], 'Runtime payload changed: ' + name)
    require(sha(evidence / 'payload/libLLVM.so.22.1') == LLVM_SHA, 'LLVM22 shared library differs from independent pin')
    require(needed(evidence / 'payload/libvulkan_lvp.so') == binding['driver_needed']
            and needed(evidence / 'payload/libLLVM.so.22.1') == binding['llvm_needed'], 'Actual DT_NEEDED differs from receipt')
    require('libLLVM.so.22.1' in binding['driver_needed']
            and not any(name.startswith('libLLVM') and name != 'libLLVM.so.22.1' for name in binding['driver_needed']),
            'Lavapipe does not depend exclusively on LLVM22')
    return binding


def verify_system_gl(evidence):
    path = evidence / 'software-gl-system-inputs.json'
    row = read(path)
    files = row.get('files', {})
    require(files and any(Path(name).name == 'swrast_dri.so' for name in files)
            and any(Path(name).name.startswith('libGLX_mesa.so') for name in files), 'System GL dependency receipt is incomplete')
    checked = {}
    for name, value in files.items():
        item = Path(name)
        resolved = str(item.resolve(strict=True))
        require(resolved == value['resolved'] and item.stat().st_size == value['bytes'], 'System GL path/size changed')
        if resolved not in checked:
            checked[resolved] = sha(item)
        require(checked[resolved] == value['sha256'], 'Declared system OpenGL module changed')
    return {'receipt_sha256': sha(path), 'scope': 'Separately declared system OpenGL inputs; no producer byte-equivalence claim.',
            'files': files}


class RecordedAPI:
    def __init__(self, rows):
        self.rows = rows

    def get(self, path):
        for suffix, key in (('/runs/' + str(replay.RUN), 'run'), ('/jobs/' + str(replay.JOB), 'job'),
                            ('/artifacts/' + str(replay.ARTIFACT), 'artifact')):
            if path.endswith(suffix):
                return self.rows[key]
        raise ValueError('Unexpected saved provenance lookup')


def verify_prepared(source, prepared, execution):
    current = replay.common.source_identity(source)
    require({key: current[key] for key in execution} == execution, 'Source/execution identity differs')
    row = read(prepared / 'prepared.json')
    require(row['current_replay'] == current and row['producer'] == replay.producer_source()
            and row['artifact_id'] == replay.ARTIFACT and row['archive_sha256'] == replay.ARCHIVE_SHA,
            'Prepared artifact/source binding differs')
    replay.authenticate(RecordedAPI(read(prepared / 'producer-api.json')))
    archive = prepared / 'input-artifact.zip'
    require(archive.stat().st_size == replay.ARCHIVE_BYTES and sha(archive) == replay.ARCHIVE_SHA,
            'Pinned original input archive changed')
    actual = {}
    with zipfile.ZipFile(archive) as handle:
        for entry in handle.infolist():
            if not entry.is_dir():
                require(entry.filename not in actual, 'Duplicate authenticated input member')
                with handle.open(entry) as stream:
                    actual[entry.filename] = hashlib.file_digest(stream, 'sha256').hexdigest()
    require(actual == row['members'] == manifest(prepared / 'authenticated-inputs'),
            'Extracted input bytes differ from pinned archive members')
    require(manifest(prepared / 'replay-inputs') == row['copied_input_hashes'], 'Prepared replay copy changed')
    original = prepared / 'authenticated-inputs/evidence/inputs'
    require(read(original / 'input-binding.json')['unmodified_binaries'] == NATIVE_HASHES,
            'Unexpected pristine binary binding')
    for name, digest in NATIVE_HASHES.items():
        require(sha(original / name) == digest, 'Original native binary changed')
    require(manifest(original / 'shaders') == manifest(source / 'files/shaders'), 'Source/captured shaders differ')
    return original, row


def stage_fixture(source):
    require(source.resolve() == COMPILED_SOURCE, 'Checkout is not at the embedded source/data path')
    path = source / 'build-vulkan/apps/components_tests/data/template.omwgame'
    expected = 'EXPECTED_HASH SHA512=' + FIXTURE_SHA512
    require(expected in (source / 'apps/components_tests/CMakeLists.txt').read_text(), 'Fixture source pin changed')
    if not path.exists():
        with urllib.request.urlopen(FIXTURE_URL, timeout=60) as response:
            data = response.read(1024 * 1024 + 1)
        require(len(data) <= 1024 * 1024 and hashlib.sha512(data).hexdigest() == FIXTURE_SHA512,
                'Downloaded native data fixture differs')
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open('xb') as output:
            output.write(data)
    require(path.is_file() and not path.is_symlink()
            and hashlib.sha512(path.read_bytes()).hexdigest() == FIXTURE_SHA512, 'Existing native fixture differs')
    (source / 'build-vulkan/apps/openmw_tests/data').mkdir(parents=True, exist_ok=True)
    return {'path': str(path), 'sha256': sha(path), 'sha512': FIXTURE_SHA512}


def prepare(args):
    execution = execution_identity()
    original, retained = verify_prepared(args.source, args.prepared, execution)
    runtime = verify_runtime(args.runtime_evidence, execution)
    system_gl = verify_system_gl(args.runtime_evidence)
    require(not args.output.exists(), 'Refusing to overwrite suite evidence')
    args.output.mkdir(parents=True)
    native = args.output / 'native'
    native.mkdir()
    for name, digest in NATIVE_HASHES.items():
        shutil.copy2(original / name, native / name)
        (native / name).chmod(0o755)
        require(sha(native / name) == digest, 'Pristine staged binary differs')
    shutil.copytree(original / 'runtime-libs', native / 'runtime-libs')
    before = manifest(native / 'runtime-libs')
    for name in ('libvulkan_lvp.so', 'libLLVM.so.22.1'):
        shutil.copy2(args.runtime_evidence / 'payload' / name, native / 'runtime-libs' / name)
    after = manifest(native / 'runtime-libs')
    require(set(after) - set(before) == {'libLLVM.so.22.1'}
            and {name for name in before if after.get(name) != before[name]} == {'libvulkan_lvp.so'},
            'Runtime composition changed more than the reviewed driver/LLVM addition')
    host_loader = verify_host_loader([native / name for name in NATIVE_HASHES], native / 'runtime-libs/ld-linux-x86-64.so.2')
    shutil.copytree(original / 'shaders', native / 'resources/shaders')
    icd = read(args.runtime_evidence / 'payload/lvp_icd.json')
    icd['ICD']['library_path'] = str((native / 'runtime-libs/libvulkan_lvp.so').resolve())
    save(native / 'icd/lvp.json', icd)
    layer = read(original / 'original-validation-layer.json')
    layer['layer']['library_path'] = str((native / 'runtime-libs/libVkLayer_khronos_validation.so').resolve())
    save(native / 'layers/validation.json', layer)
    fixture = stage_fixture(args.source)
    inputs = {name: sha(args.source / 'CI' / name) for name in CHECK_FILES}
    require(len(read(args.source / 'custom/vulkan/required-runtime-tests.json')['required_tests']) == 42,
            'Mandatory native census is not the pinned 42 cases')
    save(args.output / 'prepared.json', {
        'schema': 1, 'scope': SCOPE, 'execution': execution, 'compiled_source': replay.common.source_identity(args.source),
        'original_binary_producer': replay.producer_source(), 'original_artifact': {'id': replay.ARTIFACT, 'sha256': replay.ARCHIVE_SHA},
        'prepared_input_path': str(args.prepared), 'prepared_input_receipt_sha256': sha(args.prepared / 'prepared.json'),
        'original_members': retained['members'], 'runtime_evidence_path': str(args.runtime_evidence),
        'runtime_build_receipt_sha256': sha(args.runtime_evidence / 'build-binding.json'),
        'system_opengl': system_gl,
        'runtime_build': runtime, 'runtime_original_hashes': before, 'runtime_composed_hashes': after,
        'host_loader': host_loader, 'native_files': manifest(native), 'fixture': fixture,
        'unchanged_checks': inputs, 'mandatory_manifest_sha256': sha(args.source / 'custom/vulkan/required-runtime-tests.json'),
        'helper_sha256': sha(__file__), 'default_same_run_gate': 'Unchanged and not invoked; current workflow source differs from retained compiled source.',
    })
    print('Prepared unchanged native binaries with an explicitly separate LLVM22 runtime')


def environment(native):
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(PREFIXES) and key not in ('GH_TOKEN', 'GITHUB_TOKEN')}
    require(bool(env.get('DISPLAY')), 'Full SDL/X11 execution requires an actual X display')
    env.update({'LD_LIBRARY_PATH': str(native / 'runtime-libs'), 'SDL_VIDEODRIVER': 'x11',
                'OPENMW_TEST_FRAME_WINDOW': '1', 'OPENMW_TEST_SWAPCHAIN_WINDOW': '1',
                'VK_DRIVER_FILES': str(native / 'icd/lvp.json'), 'VK_LAYER_PATH': str(native / 'layers'),
                'LP_NUM_THREADS': '2', 'LIBGL_ALWAYS_SOFTWARE': '1'})
    return env


def selected_environment(env):
    return {key: value for key, value in env.items() if key.startswith(PREFIXES)
            or key in ('DISPLAY', 'TMPDIR', 'XDG_CACHE_HOME', 'LIBGL_ALWAYS_SOFTWARE')}


def load_checks(source):
    sys.path.insert(0, str(source / 'CI'))
    native = importlib.import_module('windows_vulkan_native')
    for name in CHECK_FILES:
        module = sys.modules.get(Path(name).stem)
        if module is not None:
            require(sha(module.__file__) == sha(source / 'CI' / name), 'Loaded checker is not the unchanged source checker')
    return native


def run_command(command, log, env, cwd, timeout):
    started = time.monotonic()
    with log.open('w') as stream:
        process = subprocess.Popen(command, env=env, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT,
                                   start_new_session=True)
    timed_out = False
    try:
        process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        stop_group(process.pid)
        process.wait(timeout=5)
    return {'command': command, 'returncode': process.returncode, 'timed_out': timed_out,
            'seconds': time.monotonic() - started, 'log_sha256': sha(log)}


def stop_group(pid):
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(pid, sig)
        except ProcessLookupError:
            return
        if sig == signal.SIGTERM:
            time.sleep(0.1)


def runner_command(source, output):
    native = output / 'native'
    return [sys.executable, str(source / 'CI/run_vulkan_tests.py'), '--components', str(native / 'components-tests'),
            '--openmw', str(native / 'openmw-tests'), '--shaders', str(native / 'resources/shaders'),
            '--output', str(output / 'vulkan-tests'), '--entry', 'vulkan 1.3', '--icd', str(native / 'icd/lvp.json'),
            '--layer-path', str(native / 'layers'), '--timeout', '3600', '--cache', str(output / 'cache'), '--all', '--shards', '2']


def child_identity(proc, parent, native, output):
    status = (proc / 'status').read_text()
    require(int(re.search(r'^PPid:\s*(\d+)', status, re.M)[1]) == parent, 'Unowned native child')
    actual = [os.fsdecode(part) for part in (proc / 'cmdline').read_bytes().rstrip(b'\0').split(b'\0')]
    require(actual and Path(actual[0]).name in NATIVE_HASHES, 'Unexpected runner child executable')
    binary = native / Path(actual[0]).name
    require(actual[0] == str(binary) and (proc / 'exe').resolve() == binary.resolve(), 'Native child is not the actual pristine ELF')
    env = dict(os.fsdecode(row).split('=', 1) for row in (proc / 'environ').read_bytes().split(b'\0') if b'=' in row)
    require(env.get('GTEST_TOTAL_SHARDS') == '2' and env.get('GTEST_SHARD_INDEX') in ('0', '1'), 'Wrong native shard environment')
    name = 'components' if binary.name == 'components-tests' else 'openmw'
    label = name + '-' + env['GTEST_SHARD_INDEX']
    expected = [str(binary), '--gtest_output=xml:' + str(output / 'vulkan-tests/shards' / (label + '.xml')),
                '--gtest_filter=*', '--gtest_color=no']
    require(actual == expected, 'Changed native child command/filter')
    fields = (proc / 'stat').read_text().rsplit(')', 1)[1].split()
    require(int(fields[2]) == int(proc.name), 'Native child does not own its isolated process group')
    return {'label': label, 'pid': int(proc.name), 'parent': parent, 'start_ticks': fields[19],
            'command': actual, 'environment': selected_environment(env), 'executable': str(binary)}


def process_stamp(proc):
    fields = (proc / 'stat').read_text().rsplit(')', 1)[1].split()
    return {'pid': int(proc.name), 'parent': int(fields[1]), 'group': int(fields[2]),
            'state': fields[0], 'start_ticks': fields[19], 'exe': str((proc / 'exe').resolve(strict=True))}


def stop_owned(row, native, proc_root=Path('/proc')):
    """Never signal a recycled PID; tracking precedes detailed command validation."""
    allowed = {row['exe'], *(str((native / name).resolve()) for name in NATIVE_HASHES)}
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            current = process_stamp(proc_root / str(row['pid']))
        except (FileNotFoundError, ProcessLookupError):
            return 'absent'
        except OSError as error:
            return 'ownership_unreadable_not_signalled: ' + str(error)
        if current['start_ticks'] != row['start_ticks'] or current['group'] not in (row['group'], row['pid']) or current['exe'] not in allowed:
            return 'identity_changed_not_signalled'
        if current['state'] == 'Z':
            return 'exited'
        try:
            if current['group'] == row['pid']:
                os.killpg(row['pid'], sig)
            else:
                if current['parent'] != row['parent']:
                    return 'identity_changed_not_signalled'
                os.kill(row['pid'], sig)
        except ProcessLookupError:
            return 'absent'
        if sig == signal.SIGTERM:
            time.sleep(0.1)
    return 'owned_group_terminated'


def collect_after_pause(process, owned, proc_root=Path('/proc')):
    """Failure-only stop of the known runner closes the fork/rescan cleanup race."""
    if process.poll() is not None:
        return
    try:
        os.kill(process.pid, signal.SIGSTOP)
        root = proc_root / str(process.pid)
        deadline = time.monotonic() + 2
        while not re.search(r'^State:\s*[Tt]', (root / 'status').read_text(), re.M):
            require(time.monotonic() < deadline, 'Runner did not stop before final child rescan')
            time.sleep(0.01)
        for pid in (root / 'task' / str(process.pid) / 'children').read_text().split():
            try:
                row = process_stamp(proc_root / pid)
                if row['parent'] == process.pid:
                    if pid in owned:
                        require(owned[pid]['start_ticks'] == row['start_ticks'], 'Cleanup child PID changed')
                    else:
                        owned[pid] = {**row, 'first_observed_monotonic': time.monotonic(), 'cleanup_only': True}
            except (FileNotFoundError, ProcessLookupError):
                continue
    except (FileNotFoundError, ProcessLookupError):
        pass


def mapped_libraries(text, native):
    result = {}
    for row in text.splitlines():
        fields = row.split(maxsplit=5)
        if len(fields) != 6 or not fields[5].startswith('/'):
            continue
        path = Path(fields[5])
        if '.so' not in path.name and 'ld-linux' not in path.name:
            continue
        if str(path) in result:
            continue
        try:
            result[str(path)] = {'sha256': sha(path), 'inside_composed_runtime': path.parent == native / 'runtime-libs'}
        except OSError as error:
            result[str(path)] = {'unavailable': str(error)}
    return result


def validate_observations(records):
    require(set(records) == {'components-0', 'components-1', 'openmw-0', 'openmw-1'}, 'Missing native process ownership witnesses')
    require(all(set(row['runtime_maps']) == {'libvulkan_lvp.so', 'libLLVM.so.22.1'} for row in records.values()),
            'New Lavapipe and LLVM22 were not both observed in every native child')


def map_witness(text, native, expected):
    mapped = {row.split(maxsplit=5)[5] for row in text.splitlines()
              if len(row.split(maxsplit=5)) == 6 and row.split(maxsplit=5)[5].startswith('/')}
    result = {}
    for name in ('libvulkan_lvp.so', 'libLLVM.so.22.1'):
        matches = [path for path in mapped if Path(path).name == name]
        require(all(Path(path).resolve() == (native / 'runtime-libs' / name).resolve() for path in matches),
                'Native child mapped the wrong runtime module: ' + name)
        if matches:
            path = native / 'runtime-libs' / name
            require(sha(path) == expected[name], 'Mapped runtime file changed: ' + name)
            result[name] = {'path': str(path), 'sha256': expected[name]}
    return result


def monitor_runner(command, source, output, env, expected):
    records, owned, process, timed_out, failure = {}, {}, None, False, None
    started = time.monotonic()
    with (output / 'runner.log').open('w') as log:
        process = subprocess.Popen(command, cwd=source, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        while process.poll() is None:
            require(time.monotonic() - started < 3660, 'Outer native runner exceeded its 3660-second bound')
            children = (Path('/proc') / str(process.pid) / 'task' / str(process.pid) / 'children').read_text().split()
            for pid in children:
                proc = Path('/proc') / pid
                try:
                    stamp = process_stamp(proc)
                    require(stamp['parent'] == process.pid, 'Native child lost direct parent ownership')
                    if stamp['group'] != stamp['pid']:
                        continue  # Popen's start_new_session has not run yet.
                    if pid in owned:
                        require(owned[pid]['start_ticks'] == stamp['start_ticks'], 'Direct child PID was reused')
                    else:
                        owned[pid] = {**stamp, 'first_observed_monotonic': time.monotonic()}
                    if stamp['exe'] not in {str((output / 'native' / name).resolve()) for name in NATIVE_HASHES}:
                        require(time.monotonic() - owned[pid]['first_observed_monotonic'] < 10,
                                'Runner child did not exec a pristine native binary')
                        continue
                    row = child_identity(proc, process.pid, output / 'native', output)
                    label = row['label']
                    if label in records:
                        require(records[label]['pid'] == row['pid'] and records[label]['start_ticks'] == row['start_ticks'],
                                'Duplicate/replaced native shard process')
                    else:
                        records[label] = {**row, 'runtime_maps': {}, 'first_observed_unix': time.time()}
                    if len(records[label]['runtime_maps']) != 2:
                        maps = (proc / 'maps').read_text()
                        witness = map_witness(maps, output / 'native', expected)
                        if witness:
                            folder = output / 'observations' / label
                            folder.mkdir(parents=True, exist_ok=True)
                            (folder / 'maps.txt').write_text(maps)
                            records[label]['runtime_maps'].update(witness)
                            records[label]['sampled_libraries'] = mapped_libraries(maps, output / 'native')
                            records[label]['maps_sha256'] = sha(folder / 'maps.txt')
                            save(folder / 'ownership-and-runtime.json', records[label])
                except (FileNotFoundError, ProcessLookupError):
                    continue
            time.sleep(0.05 if len(records) != 4 or any(len(row['runtime_maps']) != 2 for row in records.values()) else 0.5)
        process.wait(timeout=5)
    except BaseException as error:
        failure = repr(error)
        timed_out = time.monotonic() - started >= 3660
    finally:
        if failure is not None:
            try:
                collect_after_pause(process, owned)
            except BaseException as error:
                failure += '; final ownership rescan: ' + repr(error)
        cleanup = {pid: stop_owned(row, output / 'native') for pid, row in owned.items()}
        if process.poll() is None:
            stop_group(process.pid)
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            failure = (failure or '') + '; native runner could not be reaped'
    receipt = {'command': command, 'returncode': process.returncode, 'timed_out': timed_out,
               'seconds': time.monotonic() - started, 'children': records, 'owned_direct_children': owned,
               'cleanup': cleanup, 'observer_failure': failure, 'log_sha256': sha(output / 'runner.log'),
               'mapping_scope': 'Sampled critical Vulkan module witnesses and hashes of other libraries present at those observations; not exhaustive mapping history or total equivalence with the producer host.'}
    try:
        require(failure is None, 'Native observer/runner failed: ' + str(failure))
        validate_observations(records)
    except ValueError as error:
        receipt['validation_failure'] = str(error)
    save(output / 'observed-runner.json', receipt)
    require('validation_failure' not in receipt, receipt.get('validation_failure', ''))
    return receipt


def verify_results(source, output, binding, native):
    cases, counts, errors = native.check_linux_reports(output / 'vulkan-tests', binding)
    required = native.required(source)
    require(len(required) == 42, 'Changed mandatory test census')
    native.check_required(cases, required, 'SDL/x11')
    preservation = read(output / 'vulkan-tests/preservation.json')
    require(preservation['result'] == 'PASS' and set(preservation['required_tests']) == required
            and set(preservation['completed_required_tests']) == required and not preservation['errors'],
            'Original preservation checker did not complete all 42 required cases')
    return {'counts': counts, 'strict_errors': errors, 'mandatory_completed': len(required),
            'preservation_sha256': sha(output / 'vulkan-tests/preservation.json')}


def run(args):
    execution = execution_identity()
    prepared = read(args.output / 'prepared.json')
    require(prepared['execution'] == execution and prepared['compiled_source'] == replay.common.source_identity(args.source),
            'Prepared source/run/attempt identity changed')
    require(sha(__file__) == prepared['helper_sha256'], 'Suite helper changed after preparation')
    require(manifest(args.output / 'native') == prepared['native_files'], 'Staged runtime/native files changed')
    require(all(sha(args.source / 'CI' / name) == digest for name, digest in prepared['unchanged_checks'].items()),
            'Original source checker/runner changed')
    require(sha(args.source / 'custom/vulkan/required-runtime-tests.json') == prepared['mandatory_manifest_sha256'],
            'Required manifest changed')
    require(sha(prepared['fixture']['path']) == prepared['fixture']['sha256'], 'Compiled native fixture changed')
    require(verify_system_gl(Path(prepared['runtime_evidence_path'])) == prepared['system_opengl'],
            'System OpenGL inputs changed since preparation')
    verify_host_loader([args.output / 'native' / name for name in NATIVE_HASHES], args.output / 'native/runtime-libs/ld-linux-x86-64.so.2')
    require(not (args.output / 'llvm22-native-completion.json').exists() and not (args.output / 'vulkan-tests').exists(),
            'Refusing to reuse native results or caches')
    require(not (args.output / 'cache').exists(), 'Native cache must start empty')
    env = environment(args.output / 'native')
    native = load_checks(args.source)
    completion = {'schema': 1, 'result': 'FAIL_CHANGED_RUNTIME_EXECUTION', 'scope': SCOPE,
                  'execution': execution, 'compiled_source': prepared['compiled_source'],
                  'original_binary_producer': prepared['original_binary_producer'],
                  'original_artifact': prepared['original_artifact'], 'runtime_build': prepared['runtime_build'],
                  'system_opengl': prepared['system_opengl'],
                  'prepared_sha256': sha(args.output / 'prepared.json'), 'environment': selected_environment(env),
                  'default_same_run_gate': 'Unmodified; this separately named result does not satisfy it.'}
    try:
        probes = {}
        probe_env = dict(env, GALLIUM_DUMP_CPU='1')
        for label, extra in (('summary', ['--summary']), ('full', [])):
            probes[label] = run_command(['vulkaninfo', *extra], args.output / ('vulkan-capabilities-' + label + '.log'),
                                        probe_env, args.source, 120)
            probes[label]['environment'] = selected_environment(probe_env)
            require(probes[label]['returncode'] == 0 and not probes[label]['timed_out'], 'Runtime Vulkan capability probe failed')
        capabilities = (args.output / 'vulkan-capabilities-full.log').read_text()
        require(all(re.search(r'\b' + name + r'\s*=\s*true\b', capabilities) for name in FEATURES),
                'Changed runtime lacks an original mandatory Vulkan capability')
        completion['capability_probes'] = probes
        completion['required_capabilities'] = list(FEATURES)
        folder = args.output / 'registrations'
        folder.mkdir()
        binding = {'scope': SCOPE, 'compiled_source': prepared['compiled_source'], 'execution': execution,
                   'binaries': dict(NATIVE_HASHES), 'registrations': {}, 'catalog_commands': {}}
        for name in NATIVE_HASHES:
            command = [str(args.output / 'native' / name), '--gtest_list_tests', '--gtest_color=no']
            row = run_command(command, folder / (name + '.txt'), env, args.source, 60)
            require(row['returncode'] == 0 and not row['timed_out'], 'Native registration failed')
            ordered = native.native.registered_tests((folder / (name + '.txt')).read_text())
            require(ordered and len(ordered) == len(set(ordered)) and not any('DISABLED_' in name for name in ordered),
                    'Empty/duplicate/disabled native registration')
            binding['registrations'][name] = ordered
            binding['catalog_commands'][name] = row
        save(args.output / 'retained-native-binding.json', binding)
        binding_digest = sha(args.output / 'retained-native-binding.json')
        command = runner_command(args.source, args.output)
        expected = {name: prepared['runtime_composed_hashes'][name] for name in ('libvulkan_lvp.so', 'libLLVM.so.22.1')}
        completion['runner_observation'] = monitor_runner(command, args.source, args.output, env, expected)
        preservation = run_command([sys.executable, str(args.source / 'CI/check_vulkan_preservation.py'),
                                    '--input', str(args.output / 'vulkan-tests'), '--required',
                                    str(args.source / 'custom/vulkan/required-runtime-tests.json')],
                                   args.output / 'preservation-command.log', env, args.source, 120)
        completion['preservation_command'] = preservation
        require(completion['runner_observation']['returncode'] == 0
                and preservation['returncode'] == 0 and not preservation['timed_out'], 'Original full-suite runner/checker failed')
        completion['validation'] = verify_results(args.source, args.output, binding, native)
        require(sha(args.output / 'retained-native-binding.json') == binding_digest, 'Native registrations changed during execution')
        completion['binding_sha256'] = sha(args.output / 'retained-native-binding.json')
        completion['raw_evidence_files'] = manifest(args.output / 'vulkan-tests')
        completion['result'] = 'PASS_FULL_RETAINED_A3_LINUX_ON_EXPLICIT_LLVM22_RUNTIME'
    except BaseException as error:
        completion['failure'] = repr(error)
    finally:
        try:
            after = manifest(args.output / 'native')
            completion['native_files_after'] = after
            completion['native_files_unchanged'] = after == prepared['native_files']
            require(completion['native_files_unchanged'], 'Native/runtime inputs changed during execution')
            require(replay.common.source_identity(args.source) == prepared['compiled_source'], 'Source changed during execution')
            require(sha(prepared['fixture']['path']) == prepared['fixture']['sha256'], 'Fixture changed during execution')
            verify_prepared(args.source, Path(prepared['prepared_input_path']), execution)
            completion['original_inputs_unchanged'] = True
            runtime_path = Path(prepared['runtime_evidence_path'])
            require(sha(runtime_path / 'build-binding.json') == prepared['runtime_build_receipt_sha256'], 'Runtime provenance changed')
            verify_runtime(runtime_path, execution)
            require(verify_system_gl(runtime_path) == prepared['system_opengl'], 'System OpenGL inputs changed')
        except BaseException as error:
            completion['input_revalidation_failure'] = repr(error)
            completion['result'] = 'FAIL_CHANGED_RUNTIME_EXECUTION'
    save(args.output / 'llvm22-native-completion.json', completion)
    print(completion['result'])
    if 'failure' in completion:
        print(completion['failure'], file=sys.stderr)
    return 0 if completion['result'].startswith('PASS_') else 1


def main():
    require(not sys.flags.optimize, 'Evidence validation must not run with Python optimization')
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('prepare', 'run'):
        command = commands.add_parser(name)
        command.add_argument('--source', type=Path, required=True)
        command.add_argument('--output', type=Path, required=True)
        if name == 'prepare':
            command.add_argument('--prepared', type=Path, required=True)
            command.add_argument('--runtime-evidence', type=Path, required=True)
    args = parser.parse_args()
    for name in ('source', 'output', 'prepared', 'runtime_evidence'):
        if hasattr(args, name):
            setattr(args, name, getattr(args, name).resolve())
    if args.command == 'prepare':
        prepare(args)
        return 0
    return run(args)


if __name__ == '__main__':
    raise SystemExit(main())
