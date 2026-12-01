#!/usr/bin/env python3
"""Negative controls for the same-build native evidence and platform coverage gate."""
import copy
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

import windows_vulkan_native as gate


def report(path, names, skip=None):
    root = ET.Element('testsuites', tests=str(len(names)), failures='0', errors='0', disabled='0')
    for name in names:
        suite, case = name.rsplit('.', 1)
        node = ET.SubElement(root, 'testcase', classname=suite, name=case, status='run', result='completed')
        if skip == name:
            node.set('result', 'skipped')
            ET.SubElement(node, 'skipped', message='Headless surface unavailable')
    path.parent.mkdir(parents=True, exist_ok=True)
    ET.ElementTree(root).write(path, encoding='UTF-8', xml_declaration=True)


class EvidenceControls(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_xml_missing_extra_duplicate_disabled_and_failed_are_rejected(self):
        path = self.root / 'cases.xml'
        wanted = ['Fixture.one', 'Fixture.two']
        report(path, wanted)
        self.assertEqual(gate.check_xml(path, wanted)['completed'], 2)
        for actual in [wanted[:1], wanted + ['Fixture.three'], ['Fixture.one'] * 2]:
            with self.subTest(actual=actual):
                report(path, actual)
                with self.assertRaisesRegex(ValueError, 'Missing, extra or duplicate'):
                    gate.check_xml(path, wanted)
        for tag in ['failure', 'error']:
            report(path, wanted)
            tree = ET.parse(path)
            ET.SubElement(next(tree.getroot().iter('testcase')), tag)
            tree.write(path)
            with self.assertRaises(ValueError):
                gate.check_xml(path, wanted)
        report(path, wanted)
        tree = ET.parse(path)
        tree.getroot().set('disabled', '1')
        tree.write(path)
        with self.assertRaises(ValueError):
            gate.check_xml(path, wanted)

    def test_process_failure_timeout_filter_and_shard_cannot_be_hidden_by_xml(self):
        row = {'name': 'openmw-tests', 'command': ['openmw-tests.exe', '--gtest_filter=*', '--gtest_color=no'],
            'returncode': 0, 'timed_out': False, 'timeout_seconds': 3600,
            'environment': {'GTEST_TOTAL_SHARDS': '8', 'GTEST_SHARD_INDEX': '3'}, 'shard_acknowledged': True}
        gate.require_run(row, 'openmw-tests', 8, 3)
        changes = [{'returncode': 1}, {'timed_out': True}, {'timeout_seconds': 120},
            {'command': ['openmw-tests.exe', '--gtest_filter=Fixture.*', '--gtest_color=no']},
            {'environment': {'GTEST_TOTAL_SHARDS': '8', 'GTEST_SHARD_INDEX': '2'}}, {'shard_acknowledged': False}]
        for change in changes:
            with self.subTest(change=change), self.assertRaises(ValueError):
                gate.require_run(dict(row, **change), 'openmw-tests', 8, 3)

    def test_optional_swapchain_requires_completion_without_invented_surface_witness(self):
        name = 'VulkanSwapchain.suspends_when_no_image_is_free'
        path = self.root / 'case.xml'
        report(path, [name])
        gate.check_required(list(ET.parse(path).getroot()), {name}, 'SDL/windows', set())
        with self.assertRaisesRegex(ValueError, 'actual SDL/windows'):
            gate.check_required(list(ET.parse(path).getroot()), {name}, 'SDL/windows', {name})
        report(path, [name], skip=name)
        with self.assertRaisesRegex(ValueError, 'did not complete'):
            gate.check_required(list(ET.parse(path).getroot()), {name}, 'SDL/windows', set())

    def make_linux(self):
        build = self.root / 'linux'
        folder = build / 'vulkan-tests'
        bindings = {'source': {'commit': 'same'}, 'binaries': {}, 'registrations': {}}
        groups = {
            'components': ['VulkanDevice.creates_an_instance', 'SpirvPermutations.first', 'SpirvPermutations.second'],
            'openmw': ['MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading',
                'MWRenderGpuSceneVk.discards_terminal_particle_state'],
        }
        rows = []
        for name, ordered in groups.items():
            binary = 'components-tests' if name == 'components' else 'openmw-tests'
            build.mkdir(exist_ok=True)
            (build / binary).write_bytes(b'exact native binary ' + binary.encode())
            bindings['binaries'][binary] = gate.sha(build / binary)
            bindings['registrations'][binary] = ordered
            paths, log = [], ''
            for index in range(2):
                path = folder / 'shards' / f'{name}-{index}.xml'
                report(path, ordered[index::2])
                # merge_xml consumes suites; exercise real merge, including properties and whitespace.
                tree = ET.parse(path)
                cases = list(tree.getroot())
                tree.getroot().clear()
                tree.getroot().set('tests', str(len(cases)))
                suite = ET.SubElement(tree.getroot(), 'testsuite', name=name, tests=str(len(cases)))
                suite.extend(cases)
                tree.write(path)
                paths.append(path)
                text = ''.join('[ RUN      ] ' + case + '\n[       OK ] ' + case + '\n' for case in ordered[index::2])
                path.with_suffix('.log').write_text(text)
                log += text
            gate.runner.merge_xml(paths, folder / (name + '.xml'))
            (folder / (name + '.log')).write_text(log)
            rows.append({'name': name, 'command': [str(build / binary), '--gtest_filter=*', '--gtest_color=no'],
                'returncode': 0, 'timed_out': False, 'shards': [
                    {'index': i, 'returncode': 0, 'timed_out': False, 'seconds': 1} for i in range(2)]})
        gate.save(folder / 'runner.json', {'runs': rows})
        gate.save(build / 'linux-native-binding.json', bindings)
        return build, bindings

    def test_raw_linux_shards_must_match_derived_xml_and_logs(self):
        build, binding = self.make_linux()
        folder = build / 'vulkan-tests'
        gate.check_linux_reports(folder, binding)
        merged = folder / 'openmw.xml'
        original = merged.read_bytes()
        tree = ET.parse(merged)
        next(tree.getroot().iter('testcase')).set('time', '999')
        tree.write(merged)
        with self.assertRaisesRegex(ValueError, 'differs from actual shard reports'):
            gate.check_linux_reports(folder, binding)
        merged.write_bytes(original)
        (folder / 'openmw.log').write_text('removed diagnostics')
        with self.assertRaisesRegex(ValueError, 'differs from actual shard logs'):
            gate.check_linux_reports(folder, binding)

    def test_missing_linux_partition_and_failed_child_are_rejected(self):
        build, binding = self.make_linux()
        path = build / 'vulkan-tests/runner.json'
        original = gate.read(path)
        for failure in ['absent', 'failed', 'timeout', 'duplicate']:
            value = copy.deepcopy(original)
            shards = value['runs'][0]['shards']
            if failure == 'absent':
                shards.pop()
            elif failure == 'failed':
                shards[1]['returncode'] = 9
            elif failure == 'timeout':
                shards[1]['timed_out'] = True
            else:
                shards[1]['index'] = 0
            gate.save(path, value)
            with self.subTest(failure=failure), self.assertRaisesRegex(ValueError, 'child process'):
                gate.check_linux_reports(build / 'vulkan-tests', binding)

    def test_linux_final_binding_rejects_replaced_binary(self):
        build, binding = self.make_linux()
        with mock.patch.object(gate, 'identity', return_value=binding['source']), \
                mock.patch.object(gate, 'required', return_value=set()):
            gate.verify_linux(self.root, build)
            (build / 'openmw-tests').write_bytes(b'replacement')
            with self.assertRaisesRegex(ValueError, 'binaries changed'):
                gate.verify_linux(self.root, build)

    def test_cross_platform_requires_same_source_and_unmodified_completed_headless_case(self):
        build, binding = self.make_linux()
        source = {'commit': 'commit', 'tree': 'tree', 'run_id': '123', 'run_attempt': '1',
            'repository': 'owner/repository', 'source_blobs': {'gate': 'blob'}, 'source_inputs': {'gate': 'lf'}}
        binding['source'] = source
        gate.save(build / 'linux-native-binding.json', binding)
        windows = self.root / 'windows'
        win = {'result': 'PASS_WINDOWS_PARTITIONS_PENDING_LINUX_COVERAGE',
            'source': dict(source, source_inputs={'gate': 'crlf'}),
            'headless_requires_linux_completion': ['MWRenderGpuSceneVk.discards_terminal_particle_state']}
        gate.save(windows / 'windows-aggregate.json', win)
        with mock.patch.object(gate, 'identity', return_value=source), \
                mock.patch.object(gate, 'required', return_value=set()), mock.patch('builtins.print'):
            gate.verify_linux(self.root, build)
            gate.cross_platform(self.root, windows, build, self.root / 'result.json')
            win['source']['commit'] = 'old'
            gate.save(windows / 'windows-aggregate.json', win)
            with self.assertRaisesRegex(ValueError, 'source/run identity'):
                gate.cross_platform(self.root, windows, build, self.root / 'result.json')

            win['source']['commit'] = 'commit'
            win['headless_requires_linux_completion'] = ['MWRenderGpuSceneVk.queues_particle_readbacks']
            gate.save(windows / 'windows-aggregate.json', win)
            with self.assertRaisesRegex(ValueError, 'lacks actual Linux coverage'):
                gate.cross_platform(self.root, windows, build, self.root / 'result.json')
            win['headless_requires_linux_completion'] = []
            gate.save(windows / 'windows-aggregate.json', win)
            (build / 'vulkan-tests/openmw.log').write_text('altered')
            with self.assertRaisesRegex(ValueError, 'changed after completion'):
                gate.cross_platform(self.root, windows, build, self.root / 'result.json')

    def test_same_run_bundle_rejects_changed_bytes_membership_and_source(self):
        build, install, bundle = (self.root / name for name in ('build', 'install', 'bundle'))
        build.mkdir(); install.mkdir()
        pe = bytearray(134)
        pe[:2] = b'MZ'; struct.pack_into('<I', pe, 60, 128); pe[128:134] = b'PE\0\0\x64\x86'
        for name in gate.TESTS:
            (build / (name + '.exe')).write_bytes(pe)
        (install / 'openmw.exe').write_bytes(pe)
        fixture = build / 'apps/components_tests/data/template.omwgame'
        fixture.parent.mkdir(parents=True); fixture.write_bytes(b'compiled fixture')
        (build / 'CMakeCache.txt').write_text('CMAKE_HOME_DIRECTORY:INTERNAL=' + str(self.root)
            + '\nCMAKE_CACHEFILE_DIR:INTERNAL=' + str(build) + '\nOPENMW_USE_VULKAN:BOOL=ON\n')
        source = {'commit': 'same', 'tree': 'same-tree'}
        gate.save(build / 'vulkan-package-verification.json',
            {'result': 'PASS', **source, 'files': gate.files(install)})
        with mock.patch.object(gate, 'identity', return_value=source), mock.patch('builtins.print'):
            gate.make_bundle(self.root, build, install, bundle)
            gate.verify_bundle(self.root, bundle)
            exe = bundle / 'payload/openmw-tests.exe'
            exe.write_bytes(b'changed executable')
            with self.assertRaisesRegex(ValueError, 'bytes/membership'):
                gate.verify_bundle(self.root, bundle)
            exe.write_bytes(pe)
            (bundle / 'payload/extra.dll').write_bytes(pe)
            with self.assertRaisesRegex(ValueError, 'bytes/membership'):
                gate.verify_bundle(self.root, bundle)
            (bundle / 'payload/extra.dll').unlink()
        with mock.patch.object(gate, 'identity', return_value={'commit': 'old'}), self.assertRaisesRegex(ValueError, 'source/run'):
            gate.verify_bundle(self.root, bundle)

    def test_windows_aggregate_requires_all_partitions_and_unaltered_process_evidence(self):
        inputs = self.root / 'partitions'
        source = {'commit': 'same'}
        manifest = {'source': source, 'native_binaries': {name: name + '-hash' for name in gate.TESTS}}
        engine = ['MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading'] + [f'Engine.case{i}' for i in range(15)]
        other = {'components-tests': ['VulkanDevice.creates_an_instance', 'SpirvPermutations.first',
            'SpirvPermutations.second'] + sorted(gate.EXTRA_REQUIRED), 'openmw-cs-tests': ['Editor.one']}
        for part in gate.PARTS:
            folder = inputs / part
            folder.mkdir(parents=True)
            gate.save(folder / 'bundle-manifest.json', manifest)
            gate.save(folder / 'windows-vulkan-tests/registry.json', {'state': 'restored'})
            gate.save(folder / 'windows-gl-test-runtime.json', {'state': 'removed-before-packaging-or-after-tests'})
            rows = []
            groups = other if part == 'other' else {'openmw-tests': engine}
            for name, ordered in groups.items():
                expected = ordered if part == 'other' else ordered[int(part)::gate.SHARDS]
                gate.save(folder / (name + '-registrations.json'), ordered)
                (folder / (name + '-registrations.log')).write_text(''.join(
                    item.rsplit('.', 1)[0] + '.\n  ' + item.rsplit('.', 1)[1] + '\n' for item in ordered))
                report(folder / (name + '.xml'), expected)
                # A real GTest report has a containing suite, needed by merge_xml.
                tree = ET.parse(folder / (name + '.xml'))
                cases = list(tree.getroot()); tree.getroot().clear(); tree.getroot().set('tests', str(len(cases)))
                suite = ET.SubElement(tree.getroot(), 'testsuite', name=name, tests=str(len(cases))); suite.extend(cases)
                tree.write(folder / (name + '.xml'))
                (folder / (name + '.log')).write_text('')
                row = {'name': name, 'command': [name + '.exe', '--gtest_filter=*', '--gtest_color=no'],
                    'returncode': 0, 'timed_out': False, 'timeout_seconds': 3600,
                    'environment': {} if part == 'other' else {'GTEST_TOTAL_SHARDS': '8', 'GTEST_SHARD_INDEX': part},
                    'shard_acknowledged': part != 'other', 'expected_cases': expected,
                    'binary_sha256': manifest['native_binaries'][name],
                    'xml_sha256': gate.sha(folder / (name + '.xml')), 'log_sha256': gate.sha(folder / (name + '.log')),
                    'xml': gate.check_xml(folder / (name + '.xml'), expected)}
                gate.save(folder / (name + '-run.json'), row); rows.append(row)
            gate.save(folder / 'result.json', {'part': part, 'shards': gate.SHARDS,
                'source': source, 'result': 'PASS_PARTITION_ONLY', 'bundle_sha256': gate.sha(folder / 'bundle-manifest.json'),
                'runs': rows, 'evidence_files': gate.files(folder)})
        with mock.patch.object(gate, 'identity', return_value=source), \
                mock.patch.object(gate, 'required', return_value=set()), mock.patch('builtins.print'):
            gate.aggregate(self.root, inputs, self.root / 'good-aggregate')
            path = inputs / '3/openmw-tests-run.json'; original = path.read_bytes()
            row = gate.read(path); row['returncode'] = 9; gate.save(path, row)
            with self.assertRaisesRegex(ValueError, 'evidence changed'):
                gate.aggregate(self.root, inputs, self.root / 'changed-evidence')
            path.write_bytes(original)
            backup = self.root / 'other-backup'
            shutil.copytree(inputs / 'other', backup)
            folder = inputs / 'other'
            def seal():
                result = gate.read(folder / 'result.json')
                result['runs'] = [gate.read(folder / (name + '-run.json')) for name in other]
                result['evidence_files'] = gate.files(folder)
                result['evidence_files'].pop('result.json')
                gate.save(folder / 'result.json', result)
            xml = folder / 'openmw-cs-tests.xml'
            tree = ET.parse(xml); case = next(tree.getroot().iter('testcase'))
            case.set('result', 'skipped'); ET.SubElement(case, 'skipped', message='Unavailable')
            tree.write(xml)
            row = gate.read(folder / 'openmw-cs-tests-run.json')
            row['xml_sha256'] = gate.sha(xml); row['xml'] = gate.check_xml(xml, ['Editor.one'])
            gate.save(folder / 'openmw-cs-tests-run.json', row); seal()
            with self.assertRaisesRegex(ValueError, 'Construction Set tests skipped'):
                gate.aggregate(self.root, inputs, self.root / 'cs-skipped')
            shutil.rmtree(folder); shutil.copytree(backup, folder)
            (folder / 'openmw-cs-tests-registrations.log').write_text('Editor.\n  other\n')
            seal()
            with self.assertRaisesRegex(ValueError, 'catalog differs from actual listing'):
                gate.aggregate(self.root, inputs, self.root / 'listing-changed')
            shutil.rmtree(folder); shutil.copytree(backup, folder)
            shutil.rmtree(inputs / '7')
            with self.assertRaisesRegex(ValueError, 'partitions are missing'):
                gate.aggregate(self.root, inputs, self.root / 'missing-partition')



if __name__ == '__main__':
    unittest.main()
