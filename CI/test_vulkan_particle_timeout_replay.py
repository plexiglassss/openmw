#!/usr/bin/env python3
"""Portable negative controls only; no native execution or network access."""
import copy
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import tempfile
import types
import unittest
from unittest.mock import patch
import zipfile

import vulkan_particle_timeout_replay as replay
import windows_vulkan_native as gate

TARGET = 'MWRenderGpuSceneVk.particle_bounds_lag_two_frames'


def raw_name_archive(path, names):
    """Preserve deliberately invalid names in both headers, even on Windows."""
    with zipfile.ZipFile(path, 'w') as stream:
        for name in names:
            info = zipfile.ZipInfo('placeholder')
            info.filename = info.orig_filename = name
            stream.writestr(info, b'bad')
    data = path.read_bytes()
    local, central = [], []
    with zipfile.ZipFile(path) as stream:
        position = stream.start_dir
        for entry in stream.infolist():
            offset = entry.header_offset
            assert data[offset:offset + 4] == b'PK\x03\x04'
            size = struct.unpack_from('<H', data, offset + 26)[0]
            local.append(data[offset + 30:offset + 30 + size])
            assert data[position:position + 4] == b'PK\x01\x02'
            name_size, extra_size, comment_size = struct.unpack_from('<HHH', data, position + 28)
            central.append(data[position + 46:position + 46 + name_size])
            position += 46 + name_size + extra_size + comment_size
    expected = [name.encode('ascii') for name in names]
    assert local == central == expected, (local, central, expected)
    return {'local_names_hex': [name.hex() for name in local],
        'central_names_hex': [name.hex() for name in central], 'sha256': replay.sha(path)}


def api_fixture():
    # These fields are copied from authenticated run46691055195/attempt1 readback.
    prefix = '/repos/plexiglassss/openmw/actions/'
    run = {'id': 46691055195, 'head_sha': 'f88d8195fa61ed950092f8ffa6a9eaad498fe861',
        'run_attempt': 1, 'path': '.github/workflows/experimental-vulkan.yml',
        'status': 'completed', 'conclusion': 'failure',
        'repository': {'id': 1426161750, 'full_name': 'plexiglassss/openmw'},
        'head_repository': {'id': 1426161750, 'full_name': 'plexiglassss/openmw'}}
    result = {prefix + 'runs/46691055195/attempts/1': run}
    for number, conclusion in [(142798261059, 'success'), (142855191982, 'failure')]:
        result[prefix + 'jobs/' + str(number)] = {'id': number, 'run_id': 46691055195,
            'head_sha': run['head_sha'], 'run_attempt': 1, 'status': 'completed', 'conclusion': conclusion}
    for _, (number, name, size, digest) in replay.ARTIFACTS.items():
        result[prefix + 'artifacts/' + str(number)] = {'id': number, 'name': name,
            'size_in_bytes': size, 'digest': 'sha256:' + digest, 'expired': False,
            'workflow_run': {'id': 46691055195, 'head_sha': run['head_sha'],
                'repository_id': 1426161750, 'head_repository_id': 1426161750}}
    return result


class ReplayControls(unittest.TestCase):
    def test_observer_manifest_uses_loader_string_fields(self):
        manifest = json.loads(json.dumps(replay.observer_manifest(Path('particle_observer.dll'))))
        layer = manifest['layer']
        self.assertEqual(manifest['file_format_version'], '1.2.0')
        for name in ('name', 'type', 'library_path', 'api_version', 'implementation_version', 'description'):
            self.assertIsInstance(layer[name], str, name)
            self.assertTrue(layer[name], name)
        self.assertEqual(layer['implementation_version'], '1')
        self.assertEqual(layer['library_path'], 'particle_observer.dll')
        self.assertEqual(layer['name'], replay.OBSERVER_NAME)

    def test_authentication_preserves_failed_original_and_successful_producer(self):
        data = api_fixture()
        api = types.SimpleNamespace(get=lambda path: copy.deepcopy(data[path]))
        result = replay.authenticate(api)
        self.assertEqual(result['run']['conclusion'], 'failure')
        self.assertEqual(result['jobs']['build']['conclusion'], 'success')
        mutations = [('runs/46691055195/attempts/1', 'head_sha', '0' * 40),
            ('runs/46691055195/attempts/1', 'run_attempt', 2),
            ('runs/46691055195/attempts/1', 'path', '.github/workflows/windows.yml'),
            ('jobs/142798261059', 'conclusion', 'failure'),
            ('jobs/142855191982', 'run_id', 1),
            ('artifacts/15519960420', 'digest', 'sha256:' + '0' * 64),
            ('artifacts/15519960420', 'size_in_bytes', 1),
            ('artifacts/15519960420', 'expired', True),
            ('artifacts/15523333185', 'name', 'another-artifact')]
        for suffix, key, value in mutations:
            with self.subTest(suffix=suffix, key=key):
                altered = copy.deepcopy(data)
                altered['/repos/plexiglassss/openmw/actions/' + suffix][key] = value
                with self.assertRaises(ValueError):
                    replay.authenticate(types.SimpleNamespace(get=lambda path: altered[path]))

    def test_archive_rejects_alias_traversal_and_links(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            valid = root / 'valid.zip'
            with zipfile.ZipFile(valid, 'w') as archive:
                archive.writestr('payload/file.txt', b'bound')
            members = replay.unpack(valid, root / 'valid')
            self.assertEqual(members, {'payload/file.txt': hashlib.sha256(b'bound').hexdigest()})
            for separator in ('/', '\\'):
                with patch.object(zipfile.os, 'sep', separator), \
                        patch.object(zipfile.os, 'altsep', '/' if separator == '\\' else None):
                    for index, names in enumerate([['../escape'], ['/absolute'], ['C:/escape'],
                            ['payload/../escape'], ['payload\\escape'], ['A/file', 'a/FILE'],
                            ['a//file'], ['payload/escape\x00hidden']]):
                        with self.subTest(separator=separator, names=names):
                            tag = ('windows' if separator == '\\' else 'posix') + str(index)
                            archive = root / (tag + '.zip')
                            raw_name_archive(archive, names)
                            with self.assertRaises(ValueError):
                                replay.unpack(archive, root / tag)
            linked = root / 'linked.zip'
            with zipfile.ZipFile(linked, 'w') as stream:
                info = zipfile.ZipInfo('link')
                info.create_system = 3
                info.external_attr = (stat.S_IFLNK | 0o777) << 16
                stream.writestr(info, 'target')
            with self.assertRaises(ValueError):
                replay.unpack(linked, root / 'linked')

    def test_census_pins_reject_self_consistent_shorter_or_reordered_catalog(self):
        original = [f'Suite.case_{i}' for i in range(1941)]
        digest = lambda x: hashlib.sha256(json.dumps(x, separators=(',', ':')).encode()).hexdigest()
        with patch.object(replay, 'CATALOG', digest(original)), patch.object(replay, 'PARTITION', digest(original[2::8])):
            self.assertEqual(len(replay.catalog_check(original)), 243)
            for changed in [original[:-1], original[::-1], original[:5] + original[6:] + [original[0]]]:
                with self.assertRaises(ValueError):
                    replay.catalog_check(changed)
        with self.assertRaises(ValueError):
            replay.catalog_check(original)  # Synthetic catalog cannot satisfy the immutable real pin.

    def test_real_execution_identity_is_separate_and_source_diff_is_closed(self):
        root, harness = Path('/source'), Path('/harness')
        current = '1' * 40
        changes = '\n'.join('A\t' + p for p in sorted(replay.ADDITIONS))
        def git(directory, *args):
            if args == ('rev-parse', 'HEAD'):
                return replay.SOURCE if directory == root else current
            if args == ('rev-parse', 'HEAD^{tree}'):
                return replay.TREE if directory == root else '2' * 40
            if args[:2] == ('diff', '--name-status'):
                return changes
            return ''
        env = {'GITHUB_SHA': current, 'GITHUB_REPOSITORY': replay.REPOSITORY,
            'GITHUB_RUN_ID': '99', 'GITHUB_RUN_ATTEMPT': '2'}
        with patch.object(replay, 'git', side_effect=git), patch.dict(os.environ, env):
            found = replay.identities(root, harness)
            self.assertEqual(found['run_id'], '99')
            self.assertNotEqual(found['workflow_commit'], replay.SOURCE)
            changes += '\nM\tcomponents/render/framedriver.cpp'
            with self.assertRaises(ValueError):
                replay.identities(root, harness)
            changes = '\n'.join('A\t' + p for p in sorted(replay.ADDITIONS))
            with patch.dict(os.environ, {'GITHUB_SHA': replay.SOURCE}):
                with self.assertRaises(ValueError):
                    replay.identities(root, harness)

    def make_result(self, root):
        replay.save(root / 'custom/vulkan/required-runtime-tests.json', {'required_tests': [TARGET]})
        xml = root / 'openmw-tests.xml'
        xml.write_text('<testsuites tests="1" failures="0" errors="0" disabled="0"><testsuite name="MWRenderGpuSceneVk" tests="1" failures="0"><testcase classname="MWRenderGpuSceneVk" name="particle_bounds_lag_two_frames" status="run" result="completed"/></testsuite></testsuites>')
        (root / 'openmw-tests.log').write_text('[ RUN      ] ' + TARGET + '\n[       OK ] ' + TARGET + '\n')
        return {'name': 'openmw-tests', 'returncode': 0, 'timed_out': False,
            'command': [str(root / 'openmw-tests.exe'), '--gtest_filter=*', '--gtest_color=no'],
            'timeout_seconds': 3600, 'expected_cases': [TARGET], 'shard_acknowledged': True,
            'environment': {'GTEST_TOTAL_SHARDS': '8', 'GTEST_SHARD_INDEX': '2'}}

    def test_full_runner_filter_deadline_exit_and_exact_output_guards(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            row = self.make_result(root)
            self.assertEqual(replay.validate_result(gate, root, root, row, [TARGET])['counts']['completed'], 1)
            for key, value in [('returncode', 1), ('timed_out', True), ('timeout_seconds', 7200),
                    ('shard_acknowledged', False), ('expected_cases', []),
                    ('command', ['openmw-tests.exe', '--gtest_filter=' + TARGET, '--gtest_color=no']),
                    ('environment', {'GTEST_TOTAL_SHARDS': '8', 'GTEST_SHARD_INDEX': '1'})]:
                with self.subTest(key=key), self.assertRaises(ValueError):
                    replay.validate_result(gate, root, root, dict(row, **{key: value}), [TARGET])
            xml = root / 'openmw-tests.xml'
            xml.write_text(xml.read_text().replace('result="completed"/>', 'result="completed"><failure message="VK_TIMEOUT"/></testcase>'))
            with self.assertRaises(ValueError):
                replay.validate_result(gate, root, root, row, [TARGET])

    def test_mandatory_skip_and_validation_error_still_fail(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            row = self.make_result(root)
            (root / 'openmw-tests.log').write_text('[ RUN      ] ' + TARGET + '\nVulkan VUID-unexpected: error\n')
            with self.assertRaises(ValueError):
                replay.validate_result(gate, root, root, row, [TARGET])
            self.make_result(root)
            xml = root / 'openmw-tests.xml'
            xml.write_text(xml.read_text().replace('result="completed"/>', 'result="skipped"><skipped message="Headless surface unavailable"/></testcase>'))
            with self.assertRaises(ValueError):
                replay.validate_result(gate, root, root, row, [TARGET])

    def test_cleanup_attempts_both_independently(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'windows-gl-test-runtime.json').write_text('{}')
            called = []
            def registry(path):
                called.append('registry')
                raise ValueError('retain registry failure')
            def wgl(*args):
                called.append('wgl')
                raise RuntimeError('retain WGL failure')
            dummy = types.SimpleNamespace(native=types.SimpleNamespace(cleanup=registry, require_command=wgl))
            errors = replay.cleanup(dummy, root, root, root, root)
            self.assertEqual(called, ['registry', 'wgl'])
            self.assertEqual(len(errors), 2)
            self.assertIn('registry failure', errors[0])
            self.assertIn('WGL failure', errors[1])

    def test_runtime_snapshot_retains_missing_or_changed_bytes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            runtime = root / 'deps/windows-vulkan-tests/software-vulkan'
            runtime.mkdir(parents=True)
            pins = {'driver.dll': hashlib.sha256(b'pinned').hexdigest()}
            dummy = types.SimpleNamespace(native=types.SimpleNamespace(SDK_FILES={}, WGL_FILES={}, LVP_FILES=pins))
            (runtime / 'driver.dll').write_bytes(b'pinned')
            self.assertEqual(replay.runtime_snapshot(dummy, root), (pins, pins))
            (runtime / 'driver.dll').write_bytes(b'changed')
            self.assertNotEqual(*replay.runtime_snapshot(dummy, root))
            (runtime / 'driver.dll').unlink()
            self.assertEqual(replay.runtime_snapshot(dummy, root)[0], {'driver.dll': None})

    def test_failed_full_process_stays_failed_and_raw_result_survives_cleanup(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            output = root / 'inputs'
            payload = output / 'bundle/payload'
            payload.mkdir(parents=True)
            (payload / 'openmw-tests.exe').write_bytes(b'fixture-not-an-executable')
            manifest = {'source': {'commit': replay.SOURCE, 'run_id': str(replay.RUN)},
                'files': {'openmw-tests.exe': replay.sha(payload / 'openmw-tests.exe')}}
            identity = {'workflow_commit': 'distinct', 'run_id': '99'}
            replay.save(output / 'prepared.json', {'execution': identity})
            calls = []
            def stage(source, build, current):
                replay.save(current / 'registry.json', {'state': 'active'})
                replay.save(build / 'windows-gl-test-runtime.json', {'state': 'active'})
            def require_command(command, log, cwd, env=None, timeout=3600):
                log.write_text('MWRenderGpuSceneVk.\n  particle_bounds_lag_two_frames\n')
                if 'Clear' in command:
                    calls.append('wgl-clear')
                    replay.save(root / 'build/windows-gl-test-runtime.json', {'state': 'removed-before-packaging-or-after-tests'})
            def command(argv, log, cwd, env, timeout):
                calls.append('full-process')
                self.assertEqual(timeout, 3600)
                self.assertIn('--gtest_filter=*', argv)
                log.write_text('[ RUN      ] ' + TARGET + '\nVK_TIMEOUT\n[  FAILED  ] ' + TARGET + '\n')
                xml = Path(argv[-1].split('xml:', 1)[1])
                xml.write_text('<testsuites tests="1" failures="1"><testsuite><testcase classname="MWRenderGpuSceneVk" name="particle_bounds_lag_two_frames" status="run" result="completed"><failure message="VK_TIMEOUT"/></testcase></testsuite></testsuites>')
                (root / 'native-part-2/shard-ack').touch()
                return {'command': [str(x) for x in argv], 'returncode': 1, 'timed_out': False, 'seconds': 10.0}
            def cleanup(path):
                calls.append('registry-clear')
                replay.save(path, {'state': 'restored'})
            native = types.SimpleNamespace(stage=stage, require_command=require_command, command=command,
                cleanup=cleanup, cleaned_test_env=lambda *args: {}, registered_tests=lambda text: [TARGET])
            dummy = types.SimpleNamespace(native=native, files=gate.files)
            with patch.object(replay, 'helpers', return_value=dummy), \
                    patch.object(replay, 'identities', return_value=identity), \
                    patch.object(replay, 'verify_inputs', return_value=manifest), \
                    patch.object(replay, 'context', return_value={'returncode': 0}), \
                    patch.object(replay, 'catalog_check', return_value=[TARGET]), \
                    patch.object(replay, 'runtime_snapshot', return_value=({'driver': 'pin'}, {'driver': 'pin'})), \
                    patch.object(replay, 'validate_result', side_effect=ValueError('full process failed')):
                with self.assertRaises(ValueError):
                    replay.execute(root, root / 'harness', output)
            receipt = replay.read(root / 'native-part-2/diagnostic-result.json')
            raw = replay.read(root / 'native-part-2/openmw-tests-run.json')
            self.assertEqual(raw['returncode'], 1)
            self.assertEqual(receipt['runs'], [raw])
            self.assertEqual(receipt['result'], 'DIAGNOSTIC_FAIL')
            self.assertEqual(receipt['execution'], identity)
            self.assertTrue(receipt['inputs_revalidated'])
            self.assertEqual(calls, ['full-process', 'registry-clear', 'wgl-clear'])

    def test_focused_plans_keep_exact_shared_suffix_and_registration_order(self):
        ordered = [replay.OLD_PREFIX, replay.NEW_PREFIX] + replay.COMMON_SUFFIX
        with patch.object(replay, 'catalog_check', return_value=[replay.NEW_PREFIX] + replay.COMMON_SUFFIX):
            plans = replay.focused_plans(ordered)
            self.assertEqual([(n, len(c), t) for n, c, t in plans],
                [('target-alone', 1, 120), ('new-groundcover-prefix', 22, 600), ('old-normal-prefix', 22, 600)])
            self.assertEqual(plans[1][1][1:], plans[2][1][1:])
            for changed in [ordered[::-1], ordered[1:], ordered + [TARGET]]:
                with self.assertRaises(ValueError):
                    replay.focused_plans(changed)
        with patch.object(replay, 'catalog_check', return_value=[replay.NEW_PREFIX] + replay.COMMON_SUFFIX[1:]):
            with self.assertRaises(ValueError):
                replay.focused_plans(ordered)

    def test_focused_validator_rejects_filter_deadline_shard_failure_and_skip(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            row = self.make_result(root)
            row.update(timeout_seconds=120, environment={}, command=[str(root / 'build/openmw-tests.exe'),
                '--gtest_filter=' + TARGET, '--gtest_color=no', '--gtest_output=xml:' + str(root / 'openmw-tests.xml')])
            self.assertEqual(replay.validate_focused(gate, root, root, root, row, [TARGET], 120)['counts']['completed'], 1)
            for key, value in [('returncode', 1), ('timed_out', True), ('timeout_seconds', 600),
                    ('expected_cases', []), ('environment', {'GTEST_TOTAL_SHARDS': '8'}),
                    ('command', [str(root / 'build/openmw-tests.exe'), '--gtest_filter=*', '--gtest_color=no'])]:
                with self.subTest(key=key), self.assertRaises(ValueError):
                    replay.validate_focused(gate, root, root, root, dict(row, **{key: value}), [TARGET], 120)
            xml = root / 'openmw-tests.xml'
            xml.write_text(xml.read_text().replace('result="completed"/>', 'result="skipped"><skipped message="Headless surface unavailable"/></testcase>'))
            with self.assertRaises(ValueError):
                replay.validate_focused(gate, root, root, root, row, [TARGET], 120)

    def test_focused_processes_use_separate_empty_caches_and_retain_failed_exit(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'build').mkdir()
            (root / 'build/openmw-tests.exe').write_bytes(b'fixture-not-an-executable')
            row = self.make_result(root)
            xml_bytes = (root / 'openmw-tests.xml').read_bytes()
            results = root / 'results'
            results.mkdir()
            observed = []
            def command(argv, log, cwd, env, timeout):
                cache = Path(env['TEMP'])
                self.assertEqual(list(cache.iterdir()), [])
                self.assertEqual(env['TMP'], env['TEMP'])
                self.assertEqual(env['LP_NUM_THREADS'], '2')
                observed.append(cache)
                (cache / 'created-cache').write_bytes(b'generated')
                Path(argv[-1].split('xml:', 1)[1]).write_bytes(xml_bytes)
                log.write_text('[ RUN      ] ' + TARGET + '\n[       OK ] ' + TARGET + '\n')
                return {'command': argv, 'returncode': 1 if len(observed) == 3 else 0,
                    'timed_out': False, 'seconds': 0.1}
            with patch.object(gate.native, 'command', side_effect=command):
                rows = [replay.focused_process(gate, root, root, results, {'LP_NUM_THREADS': '2'},
                    ('fixture' + str(i), [TARGET], 120)) for i in range(3)]
            self.assertEqual(len(set(observed)), 3)
            self.assertTrue(all(r['cache_before'] == {} and r['cache_after'] for r in rows))
            self.assertTrue(all(r['result'] == 'DIAGNOSTIC_FOCUSED_PASS_NOT_NORMAL_ACCEPTANCE' for r in rows[:2]))
            self.assertEqual(rows[2]['result'], 'DIAGNOSTIC_FAIL')
            self.assertEqual(rows[2]['returncode'], 1)
            self.assertEqual(replay.read(results / 'fixture2/process.json'), rows[2])

    def test_focused_followups_require_target_pass_but_preserve_both_prefix_outcomes(self):
        plans = [('target-alone', [TARGET], 120), ('new-groundcover-prefix', [replay.NEW_PREFIX, TARGET], 600),
            ('old-normal-prefix', [replay.OLD_PREFIX, TARGET], 600)]
        for fail_at in (0, 1, None):
            with self.subTest(fail_at=fail_at), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                output = root / 'inputs'
                payload = output / 'bundle/payload'
                payload.mkdir(parents=True)
                (payload / 'openmw-tests.exe').write_bytes(b'fixture-not-an-executable')
                manifest = {'source': {'commit': replay.SOURCE},
                    'files': {'openmw-tests.exe': replay.sha(payload / 'openmw-tests.exe')}}
                identity = {'workflow_commit': 'distinct', 'run_id': '99'}
                replay.save(output / 'prepared.json', {'execution': identity})
                called = []
                def stage(source, build, current):
                    replay.save(current / 'registry.json', {'state': 'active'})
                    replay.save(build / 'windows-gl-test-runtime.json', {'state': 'active'})
                def require_command(command, log, *args):
                    log.write_text('controlled registration fixture')
                    if 'Clear' in command:
                        replay.save(root / 'build/windows-gl-test-runtime.json', {'state': 'removed-before-packaging-or-after-tests'})
                def process(*args):
                    plan = args[-1]
                    called.append(plan[0])
                    failed = len(called) - 1 == fail_at
                    return {'name': plan[0], 'result': 'DIAGNOSTIC_FAIL' if failed else 'DIAGNOSTIC_FOCUSED_PASS_NOT_NORMAL_ACCEPTANCE'}
                native = types.SimpleNamespace(stage=stage, require_command=require_command,
                    cleanup=lambda path: replay.save(path, {'state': 'restored'}),
                    cleaned_test_env=lambda *args: {}, registered_tests=lambda text: [TARGET])
                dummy = types.SimpleNamespace(native=native, files=gate.files)
                with patch.object(replay, 'helpers', return_value=dummy), \
                        patch.object(replay, 'identities', return_value=identity), \
                        patch.object(replay, 'verify_inputs', return_value=manifest), \
                        patch.object(replay, 'context', return_value={'returncode': 0}), \
                        patch.object(replay, 'focused_plans', return_value=plans), \
                        patch.object(replay, 'focused_process', side_effect=process), \
                        patch.object(replay, 'runtime_snapshot', return_value=({'driver': 'pin'}, {'driver': 'pin'})):
                    if fail_at is None:
                        replay.execute_focused(root, root / 'harness', output)
                    else:
                        with self.assertRaises(ValueError):
                            replay.execute_focused(root, root / 'harness', output)
                result = replay.read(root / 'native-isolated-controls/diagnostic-result.json')
                self.assertEqual(called, [p[0] for p in plans[:1 if fail_at == 0 else 3]])
                self.assertTrue(result['inputs_revalidated'])
                self.assertEqual(result['result'], 'DIAGNOSTIC_FAIL' if fail_at is not None
                    else 'DIAGNOSTIC_SELECTED_PROCESSES_PASS_NOT_NORMAL_ACCEPTANCE')
                if fail_at == 0:
                    self.assertIn('followups_not_run', result)

    def test_trace_rejects_truncation_reset_missing_return_and_false_device_loss(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'trace.jsonl'
            semaphore = {'handle': 4, 'name': 'frame timeline'}
            rows = [{'event': 'trace_start', 'schema': 1, 'max_bytes': 33554432, 'passive': True,
                'sampler': False, 'extra_waits_or_counter_queries': 0, 'module_pinned': True,
                'local_timezone_available': True, 'local_utc_offset_seconds': 3600},
                {'event': 'instance_create', 'instance': 1}, {'event': 'device_create', 'device': 2},
                {'event': 'queue', 'device': 2, 'queue': 3},
                {'event': 'object_name', 'name': 'frame timeline'}, {'event': 'object_name', 'name': 'frame commands 0'},
                {'event': 'submit', 'device': 2, 'call': 1, 'api': 'vkQueueSubmit2', 'count': 1,
                    'submits': [{'wait_count': 0, 'waits': [], 'command_count': 1, 'commands': [{'handle': 5}],
                        'signal_count': 1, 'signals': [{'semaphore': semaphore, 'value': 2}]}]},
                {'event': 'call_return', 'call': 1, 'api': 'vkQueueSubmit2', 'result': 0, 'actual_device_lost': False},
                {'event': 'counter', 'device': 2, 'semaphore': semaphore, 'value': 1},
                {'event': 'wait', 'device': 2, 'call': 2, 'api': 'vkWaitSemaphores', 'timeout_ns': 5000000000,
                    'count': 1, 'semaphores': [{'semaphore': semaphore, 'target': 2, 'last_observed_counter': None}]},
                {'event': 'call_return', 'call': 2, 'api': 'vkWaitSemaphores', 'result': 2, 'actual_device_lost': False},
                {'event': 'counter', 'device': 999, 'semaphore': semaphore, 'value': 999},
                {'event': 'counter', 'device': 2, 'semaphore': semaphore, 'value': 2},
                {'event': 'idle_wait', 'device': 2, 'call': 3, 'api': 'vkDeviceWaitIdle'},
                {'event': 'call_return', 'call': 3, 'api': 'vkDeviceWaitIdle', 'result': 0, 'actual_device_lost': False},
                {'event': 'device_destroy', 'device': 2}, {'event': 'instance_destroy', 'instance': 1}]
            for index, row in enumerate(rows[1:], 1):
                row['sequence'] = index
            rows.append({'event': 'trace_end', 'complete': True, 'events': len(rows) - 1})
            def write(value):
                path.write_text(''.join(json.dumps(r) + '\n' for r in value))
            write(rows)
            result = replay.trace_readback(path, 'full')
            self.assertEqual([r['value'] for r in result['timeouts'][0]['subsequent_application_counters']], [2])
            self.assertEqual(result['header']['local_utc_offset_seconds'], 3600)
            mutations = [(0, 'module_pinned', False), (0, 'sampler', True), (0, 'local_timezone_available', False),
                (-1, 'complete', False), (-1, 'events', 1), (10, 'actual_device_lost', True), (6, 'count', 2)]
            for index, key, value in mutations:
                altered = copy.deepcopy(rows); altered[index][key] = value; write(altered)
                with self.subTest(index=index, key=key), self.assertRaises(ValueError):
                    replay.trace_readback(path, 'full')
            for altered in (rows[:-1], rows[:10] + rows[11:], rows + rows, rows[:1] + [{'event': 'trace_truncated'}] + rows[1:]):
                write(altered)
                with self.assertRaises(ValueError):
                    replay.trace_readback(path, 'full')


if __name__ == '__main__':
    unittest.main()
