"""Portable controls for the separate runtime execution; no GPU workload is run."""
import copy
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

import run_vulkan_llvm22_suite as suite
import windows_vulkan_native as original


def make_elf(path, interpreter):
    text = os.fsencode(interpreter) + b'\0'
    data = bytearray(120 + len(text))
    data[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<H', data, 18, 62)
    struct.pack_into('<Q', data, 32, 64)
    struct.pack_into('<HH', data, 54, 56, 1)
    struct.pack_into('<I', data, 64, 3)
    struct.pack_into('<Q', data, 72, 120)
    struct.pack_into('<Q', data, 96, len(text))
    data[120:] = text
    path.write_bytes(data)


class SuiteControls(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_direct_elf_requires_exact_host_loader_and_rejects_non_elf(self):
        loader, retained, binary = (self.root / name for name in ('loader', 'retained', 'openmw-tests'))
        loader.write_bytes(b'exact loader'); retained.write_bytes(b'exact loader')
        make_elf(binary, loader)
        self.assertEqual(suite.elf_interpreter(binary), loader)
        self.assertEqual(suite.verify_host_loader([binary], retained)[binary.name]['sha256'], suite.sha(loader))
        loader.write_bytes(b'new system loader')
        with self.assertRaisesRegex(ValueError, 'Host ELF loader differs'):
            suite.verify_host_loader([binary], retained)
        binary.write_text('#!/bin/sh\nexec loader engine\n')
        with self.assertRaisesRegex(ValueError, 'Expected x86_64'):
            suite.elf_interpreter(binary)

    def test_environment_clears_isa_jit_filters_and_preserves_true_identity(self):
        inherited = {'DISPLAY': ':99', 'GITHUB_SHA': 'real-workflow', 'GALLIVM_PERF': 'no_opt',
                     'LLVM_HOST_CPU': 'wrong', 'LP_NATIVE_VECTOR_WIDTH': '128', 'MESA_VK_VERSION_OVERRIDE': '9.9',
                     'GTEST_FILTER': 'one', 'GTEST_SHARD_INDEX': '1', 'LD_PRELOAD': 'wrong', 'LIBGL_DRIVERS_PATH': 'wrong',
                     'GH_TOKEN': 'secret', 'GITHUB_TOKEN': 'secret', 'SDL_VIDEODRIVER': 'dummy'}
        with mock.patch.dict(os.environ, inherited, clear=True):
            env = suite.environment(Path('/native'))
        for name in set(inherited) - {'DISPLAY', 'GITHUB_SHA', 'SDL_VIDEODRIVER'}:
            self.assertNotIn(name, env)
        self.assertEqual(env['GITHUB_SHA'], 'real-workflow')
        self.assertEqual(env['SDL_VIDEODRIVER'], 'x11')
        self.assertEqual(env['OPENMW_TEST_FRAME_WINDOW'], env['OPENMW_TEST_SWAPCHAIN_WINDOW'])
        self.assertEqual(env['OPENMW_TEST_FRAME_WINDOW'], '1')
        with mock.patch.dict(os.environ, {}, clear=True), self.assertRaisesRegex(ValueError, 'actual X display'):
            suite.environment(Path('/native'))

    def test_original_full_runner_options_and_default_identity_are_unchanged(self):
        cmd = suite.runner_command(Path('/source'), Path('/out'))
        self.assertEqual(cmd[1], '/source/CI/run_vulkan_tests.py')
        self.assertIn('--all', cmd)
        self.assertEqual(cmd[cmd.index('--shards') + 1], '2')
        self.assertEqual(cmd[cmd.index('--timeout') + 1], '3600')
        self.assertEqual(cmd[cmd.index('--components') + 1], '/out/native/components-tests')
        self.assertFalse(any('gtest_filter' in word for word in cmd))
        with mock.patch.dict(os.environ, {'GITHUB_SHA': 'different-workflow'}, clear=True), \
                mock.patch.object(original.subprocess, 'check_output', side_effect=['a3-source\n', 'tree\n']):
            with self.assertRaisesRegex(ValueError, 'Checkout differs from workflow source'):
                original.identity(self.root)

    def runtime_fixture(self):
        payload = self.root / 'payload'; payload.mkdir()
        for name, data in [('libvulkan_lvp.so', b'driver22'), ('libLLVM.so.22.1', b'llvm22'), ('lvp_icd.json', b'{}')]:
            (payload / name).write_bytes(data)
        execution = {'workflow_commit': 'current', 'run_id': '3', 'run_attempt': '1', 'repository': suite.replay.REPOSITORY}
        row = {'schema': 1, 'scope': 'ISOLATED_LLVM22_LAVAPIPE_RUNTIME_NOT_GAME_PACKAGE_OR_TEST_ACCEPTANCE',
               'execution': execution, 'mesa': {'version': '26.3.1', 'sha256': suite.replay.DEBUG_GROUNDING['archive_sha256']},
               'llvm': {'version': '22.1.8', 'shared_library_sha256': suite.sha(payload / 'libLLVM.so.22.1')},
               'runtime_files': {name: {'sha256': suite.sha(payload / name), 'bytes': (payload / name).stat().st_size}
                                 for name in ('libvulkan_lvp.so', 'libLLVM.so.22.1', 'lvp_icd.json')},
               'driver_needed': ['libLLVM.so.22.1', 'libc.so.6'], 'llvm_needed': ['libc.so.6']}
        suite.save(self.root / 'build-binding.json', row)
        return payload, execution, row

    def test_payload_hash_identity_extra_files_and_actual_needed_are_required(self):
        payload, execution, row = self.runtime_fixture()
        dependency = lambda path: row['driver_needed'] if path.name == 'libvulkan_lvp.so' else row['llvm_needed']
        with mock.patch.object(suite, 'LLVM_SHA', row['llvm']['shared_library_sha256']), mock.patch.object(suite, 'needed', side_effect=dependency):
            suite.verify_runtime(self.root, execution)
            with self.assertRaisesRegex(ValueError, 'another workflow'):
                suite.verify_runtime(self.root, dict(execution, run_attempt='2'))
            (payload / 'extra.so').write_bytes(b'extra')
            with self.assertRaisesRegex(ValueError, 'Missing/extra'):
                suite.verify_runtime(self.root, execution)
            (payload / 'extra.so').unlink()
            (payload / 'libvulkan_lvp.so').write_bytes(b'wrong')
            with self.assertRaisesRegex(ValueError, 'Runtime payload changed'):
                suite.verify_runtime(self.root, execution)
            (payload / 'libvulkan_lvp.so').write_bytes(b'driver22')
        with mock.patch.object(suite, 'LLVM_SHA', row['llvm']['shared_library_sha256']), \
                mock.patch.object(suite, 'needed', return_value=['libLLVM.so.21.1']):
            with self.assertRaisesRegex(ValueError, 'Actual DT_NEEDED'):
                suite.verify_runtime(self.root, execution)

    def test_maps_require_real_pinned_lvp_and_llvm22_but_allow_preserved_gl_llvm21(self):
        native = self.root / 'native'; libs = native / 'runtime-libs'; libs.mkdir(parents=True)
        for name in ['libvulkan_lvp.so', 'libLLVM.so.22.1', 'libLLVM.so.21.1']:
            (libs / name).write_text(name)
        expected = {name: suite.sha(libs / name) for name in ['libvulkan_lvp.so', 'libLLVM.so.22.1']}
        maps = '\n'.join('1-2 r-xp 0 0 0 ' + str(libs / name) for name in ['libvulkan_lvp.so', 'libLLVM.so.22.1', 'libLLVM.so.21.1'])
        witness = suite.map_witness(maps, native, expected)
        self.assertEqual(set(witness), set(expected))
        records = {name: {'runtime_maps': witness} for name in ['components-0', 'components-1', 'openmw-0', 'openmw-1']}
        suite.validate_observations(records)
        for missing in ['process', 'module']:
            bad = copy.deepcopy(records)
            if missing == 'process':
                bad.pop('components-1')
            else:
                bad['components-1']['runtime_maps'].pop('libLLVM.so.22.1')
            with self.assertRaises(ValueError):
                suite.validate_observations(bad)
        with self.assertRaisesRegex(ValueError, 'wrong runtime module'):
            suite.map_witness(maps.replace(str(libs / 'libvulkan_lvp.so'), '/other/libvulkan_lvp.so'), native, expected)
        (libs / 'libLLVM.so.22.1').write_text('replacement')
        with self.assertRaisesRegex(ValueError, 'Mapped runtime file changed'):
            suite.map_witness(maps, native, expected)

    def write_proc(self, pid, parent, group=None, start='100', executable=None):
        proc = self.root / 'proc' / str(pid); proc.mkdir(parents=True, exist_ok=True)
        executable = executable or self.root / 'native/components-tests'
        executable.parent.mkdir(parents=True, exist_ok=True); executable.touch(exist_ok=True)
        link = proc / 'exe'
        if link.is_symlink(): link.unlink()
        link.symlink_to(executable)
        fields = ['S', str(parent), str(group if group is not None else pid)] + ['0'] * 16 + [start]
        (proc / 'stat').write_text(f'{pid} (native) ' + ' '.join(fields))
        (proc / 'status').write_text(f'PPid:\t{parent}\nState:\tS (sleeping)\n')
        return proc

    def test_owned_child_filter_owner_and_cleanup_pid_reuse_are_checked(self):
        native = self.root / 'native'; output = self.root / 'out'
        proc = self.write_proc(123, 88)
        command = [str(native / 'components-tests'), '--gtest_output=xml:' + str(output / 'vulkan-tests/shards/components-0.xml'),
                   '--gtest_filter=*', '--gtest_color=no']
        (proc / 'cmdline').write_bytes(b'\0'.join(os.fsencode(word) for word in command) + b'\0')
        (proc / 'environ').write_bytes(b'GTEST_TOTAL_SHARDS=2\0GTEST_SHARD_INDEX=0\0')
        identity = suite.child_identity(proc, 88, native, output)
        self.assertEqual(identity['label'], 'components-0')
        with self.assertRaisesRegex(ValueError, 'Unowned'):
            suite.child_identity(proc, 89, native, output)
        (proc / 'cmdline').write_bytes(b'\0'.join(os.fsencode(word.replace('filter=*', 'filter=one')) for word in command))
        with self.assertRaisesRegex(ValueError, 'command/filter'):
            suite.child_identity(proc, 88, native, output)
        stamp = suite.process_stamp(proc)
        self.write_proc(123, 88, start='101')
        with mock.patch.object(suite.os, 'killpg') as kill:
            self.assertEqual(suite.stop_owned(stamp, native, self.root / 'proc'), 'identity_changed_not_signalled')
            kill.assert_not_called()

    def test_failure_cleanup_rescans_unrecorded_child_and_handles_pre_setsid(self):
        parent = self.write_proc(88, 1)
        (parent / 'status').write_text('State:\tT (stopped)\n')
        (parent / 'task/88').mkdir(parents=True)
        (parent / 'task/88/children').write_text('123 124')
        self.write_proc(123, 88)
        self.write_proc(124, 88, group=88)
        owned = {}
        process = mock.Mock(pid=88); process.poll.return_value = None
        with mock.patch.object(suite.os, 'kill') as kill, mock.patch.object(suite.os, 'killpg') as killpg, \
                mock.patch.object(suite.time, 'sleep'):
            suite.collect_after_pause(process, owned, self.root / 'proc')
            self.assertEqual(set(owned), {'123', '124'})
            self.assertTrue(owned['123']['cleanup_only'])
            suite.stop_owned(owned['123'], self.root / 'native', self.root / 'proc')
            suite.stop_owned(owned['124'], self.root / 'native', self.root / 'proc')
            killpg.assert_any_call(123, suite.signal.SIGKILL)
            kill.assert_any_call(124, suite.signal.SIGKILL)
            kill.assert_any_call(88, suite.signal.SIGSTOP)

    def test_missing_observation_is_saved_before_rejection(self):
        output = self.root / 'out'; output.mkdir()
        process = mock.Mock(pid=77, returncode=0)
        process.poll.return_value = 0
        with mock.patch.object(suite.subprocess, 'Popen', return_value=process):
            with self.assertRaisesRegex(ValueError, 'Missing native process'):
                suite.monitor_runner(['unchanged-runner'], self.root, output, {}, {})
        row = suite.read(output / 'observed-runner.json')
        self.assertEqual(row['returncode'], 0)
        self.assertFalse(row['timed_out'])
        self.assertEqual(row['children'], {})
        self.assertIn('validation_failure', row)

    def test_source_fixture_refuses_a_changed_existing_file(self):
        source = self.root / 'source'
        path = source / 'build-vulkan/apps/components_tests/data/template.omwgame'
        path.parent.mkdir(parents=True); path.write_bytes(b'wrong fixture')
        cmake = source / 'apps/components_tests/CMakeLists.txt'; cmake.parent.mkdir(parents=True)
        cmake.write_text('EXPECTED_HASH SHA512=' + suite.FIXTURE_SHA512)
        with mock.patch.object(suite, 'COMPILED_SOURCE', source), \
                mock.patch.object(suite.urllib.request, 'urlopen') as fetch:
            with self.assertRaisesRegex(ValueError, 'Existing native fixture differs'):
                suite.stage_fixture(source)
            fetch.assert_not_called()
        self.assertEqual(path.read_bytes(), b'wrong fixture')

    def test_outer_deadline_keeps_partial_receipt_and_actual_exit(self):
        output = self.root / 'out'; output.mkdir()
        process = mock.Mock(pid=77, returncode=-9)
        process.poll.return_value = None
        with mock.patch.object(suite.subprocess, 'Popen', return_value=process), \
                mock.patch.object(suite.time, 'monotonic', side_effect=[0, 3700, 3701, 3702]), \
                mock.patch.object(suite, 'collect_after_pause') as collect, \
                mock.patch.object(suite, 'stop_group') as stop:
            with self.assertRaisesRegex(ValueError, '3660-second'):
                suite.monitor_runner(['unchanged-runner'], self.root, output, {}, {})
        row = suite.read(output / 'observed-runner.json')
        self.assertTrue(row['timed_out'])
        self.assertEqual(row['returncode'], -9)
        self.assertIn('3660-second', row['observer_failure'])
        collect.assert_called_once(); stop.assert_called_once_with(77)

    def full_reports(self):
        source = Path(__file__).resolve().parents[1]
        required = original.required(source)
        output = self.root / 'out'; folder = output / 'vulkan-tests'; folder.mkdir(parents=True)
        groups = {'components': sorted({name for name in required if not name.startswith('MW')} |
                                     {'VulkanDevice.creates_an_instance', 'SpirvPermutations.control', 'SpirvPermutations.second'}),
                  'openmw': sorted({name for name in required if name.startswith('MW')} |
                                   {'MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading'})}
        binding = {'registrations': {}}
        runs = []
        for name, names in groups.items():
            binary = name + '-tests'; binding['registrations'][binary] = names
            paths, logs = [], []
            for index in range(2):
                root = ET.Element('testsuites', tests=str(len(names[index::2])), failures='0', errors='0', disabled='0')
                section = ET.SubElement(root, 'testsuite', name=name, tests=str(len(names[index::2])), failures='0', errors='0', disabled='0')
                for identity in names[index::2]:
                    cls, case = identity.rsplit('.', 1)
                    item = ET.SubElement(section, 'testcase', classname=cls, name=case, status='run', result='completed')
                    if identity.startswith('VulkanSwapchain.'):
                        props = ET.SubElement(item, 'properties'); ET.SubElement(props, 'property', name='swapchain_surface', value='SDL/x11')
                path = folder / 'shards' / f'{name}-{index}.xml'; path.parent.mkdir(exist_ok=True)
                ET.ElementTree(root).write(path); paths.append(path)
                log = ''.join(f'[ RUN      ] {case}\n[       OK ] {case}\n' for case in names[index::2])
                path.with_suffix('.log').write_text(log); logs.append(log)
            original.runner.merge_xml(paths, folder / (name + '.xml'))
            (folder / (name + '.log')).write_text(''.join(logs))
            runs.append({'name': name, 'command': [binary, '--gtest_filter=*', '--gtest_color=no'],
                         'returncode': 0, 'timed_out': False,
                         'shards': [{'index': index, 'returncode': 0, 'timed_out': False} for index in range(2)]})
        suite.save(folder / 'runner.json', {'runs': runs})
        suite.save(folder / 'preservation.json', {'result': 'PASS', 'required_tests': sorted(required),
                   'completed_required_tests': sorted(required), 'errors': []})
        return source, output, binding

    def test_real_unchanged_checkers_reject_failed_child_census_and_sdl_tampering(self):
        source, output, binding = self.full_reports()
        result = suite.verify_results(source, output, binding, original)
        self.assertEqual(result['mandatory_completed'], 42)
        runner = output / 'vulkan-tests/runner.json'; saved = runner.read_bytes()
        for field, value in [('returncode', 1), ('timed_out', True)]:
            row = json.loads(saved); row['runs'][0]['shards'][1][field] = value; suite.save(runner, row)
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, 'child process'):
                suite.verify_results(source, output, binding, original)
        runner.write_bytes(saved)
        bad = copy.deepcopy(binding); bad['registrations']['components-tests'].pop()
        with self.assertRaisesRegex(ValueError, 'Missing, extra or duplicate'):
            suite.verify_results(source, output, bad, original)
        # Reseal raw and merged XML with a false surface: the unchanged mandatory guard still rejects it.
        folder = output / 'vulkan-tests'
        for path in (folder / 'shards').glob('*.xml'):
            tree = ET.parse(path)
            for prop in tree.getroot().iter('property'): prop.set('value', 'headless')
            tree.write(path)
        for name in ['components', 'openmw']:
            original.runner.merge_xml([folder / 'shards' / f'{name}-{index}.xml' for index in range(2)], folder / (name + '.xml'))
        with self.assertRaisesRegex(ValueError, 'actual SDL/x11'):
            suite.verify_results(source, output, binding, original)


if __name__ == '__main__':
    unittest.main()
