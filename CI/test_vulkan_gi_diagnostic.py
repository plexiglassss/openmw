import json
import shutil
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import vulkan_gi_diagnostic as probe


class DiagnosticControls(unittest.TestCase):
    def test_source_identity_rejects_wrong_commit_tree_and_dirty_source(self):
        for values in (("wrong",), (probe.SOURCE, "wrong"), (probe.SOURCE, probe.TREE, " M engine.cpp")):
            with self.subTest(values=values), mock.patch.object(probe, "git", side_effect=values):
                with self.assertRaises(ValueError):
                    probe.source_identity(Path("source"))
        with mock.patch.object(probe, "git", side_effect=(probe.SOURCE, probe.TREE, "")):
            self.assertEqual(probe.source_identity(Path("source"))["compiled_commit"], probe.SOURCE)

    def test_link_replaces_exactly_one_object_and_keeps_optimization(self):
        original = ": && c++ -O3 -DNDEBUG first.o fixture.o libengine.a -o openmw-tests -Wl,--dependency-file=old.d && :"
        result = probe.replace_link(original, "fixture.o", "trace.o", "traced-tests")
        self.assertEqual(result, ["c++", "-O3", "-DNDEBUG", "first.o", "trace.o", "libengine.a", "-o", "traced-tests"])
        for command in (original.replace("fixture.o", "other.o"), original.replace("fixture.o", "fixture.o fixture.o"),
                original + " && other-command"):
            with self.assertRaises(ValueError):
                probe.replace_link(command, "fixture.o", "trace.o", "traced-tests")

    def test_only_stalled_active_target_triggers_once(self):
        target = "[ RUN      ] " + probe.TARGET + "\n[GI-TRACE] device.waitIdle enter\n"
        watcher = probe.StallWatcher()
        self.assertFalse(watcher.observe(100, target, 0))
        self.assertFalse(watcher.observe(100, target, 120))
        self.assertTrue(watcher.observe(100, target, 120.1))
        self.assertFalse(watcher.observe(100, target, 1000))
        for tail in ("[ RUN      ] SomeOther.case\n", target + "[       OK ] " + probe.TARGET + " (10 ms)\n"):
            other = probe.StallWatcher()
            self.assertFalse(other.observe(100, tail, 0))
            self.assertFalse(other.observe(100, tail, 1000))
        growing = probe.StallWatcher()
        self.assertFalse(growing.observe(100, target, 0))
        self.assertFalse(growing.observe(200, target, 121))
        self.assertFalse(growing.observe(200, target, 240))
        self.assertTrue(growing.observe(200, target, 242))

    def test_owner_check_rejects_unrelated_process_and_executable(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            proc = root / "123"
            proc.mkdir()
            binary = root / "native"
            binary.touch()
            (proc / "exe").symlink_to(binary)
            (proc / "status").write_text("PPid:\t456\n")
            self.assertIn("456", probe.owned_target(123, 456, binary, root))
            for parent, executable in ((999, binary), (456, root / "wrong")):
                with self.assertRaises(ValueError):
                    probe.owned_target(123, parent, executable, root)

    def test_wait_preserves_native_failure_and_early_checkpoint_is_not_completion(self):
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(output=Path(directory))
            probe.save(args.output / "launch.json", {"pid": 123, "started_unix": 100})
            probe.save(args.output / "early-evidence/READY.json", {"scope": "DIAGNOSTIC_ONLY"})
            with mock.patch.object(probe.time, "time", return_value=101):
                self.assertEqual(probe.wait_for(args, True), 0)
            for code in (0, 1, -15, 2):
                probe.save(args.output / "exit.json", {"returncode": code})
                with mock.patch.object(probe.time, "time", return_value=101):
                    self.assertEqual(probe.wait_for(args, False), code)

    def test_supervisor_waits_for_xvfb_and_preserves_raw_native_result(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            args = SimpleNamespace(source=root, build=root, output=root, icd=root / "icd.json")
            for code in (0, 1, -15):
                probe.save(root / "native-exit.json", {"returncode": code})
                with mock.patch.object(probe.subprocess, "run", return_value=SimpleNamespace(returncode=code % 256)) as run:
                    self.assertEqual(probe.supervise(args), code)
                    self.assertEqual(run.call_args.args[0][0], "xvfb-run")
            with mock.patch.object(probe.subprocess, "run", return_value=SimpleNamespace(returncode=0)):
                with self.assertRaises(ValueError):
                    probe.supervise(args)

    def test_main_records_background_modes_without_hiding_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for mode, name in (("run", "native-exit.json"), ("supervise", "exit.json")):
                argv = ["probe", mode, "--source", directory, "--build", directory, "--output", directory]
                with mock.patch.object(probe.sys, "argv", argv), mock.patch.object(probe, mode, return_value=7):
                    self.assertEqual(probe.main(), 7)
                    self.assertEqual(json.loads((root / name).read_text())["returncode"], 7)
                self.assertFalse((root / (name + ".tmp")).exists())

    def test_gdb_timeout_is_bounded_and_does_not_signal_the_native_pid(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            process = mock.Mock(pid=987, returncode=-15)
            process.wait.side_effect = [probe.subprocess.TimeoutExpired("gdb", 20), -15]
            with mock.patch.object(probe, "owned_target", return_value="owned"), \
                    mock.patch.object(probe.subprocess, "Popen", return_value=process) as popen, \
                    mock.patch.object(probe.os, "killpg") as kill:
                episode = probe.capture(123, 456, root / "native", root / "capture")
            self.assertTrue(episode["snapshots"][0]["timed_out"])
            self.assertEqual(len(episode["snapshots"]), 1)
            self.assertEqual(process.wait.call_args_list[0].kwargs["timeout"], 24)
            kill.assert_called_once_with(987, probe.signal.SIGTERM)
            command = popen.call_args.args[0]
            self.assertEqual(command[:7], ["sudo", "-n", "timeout", "--signal=TERM", "--kill-after=2s", "20s", "gdb"])
            self.assertEqual(command[command.index("-p") + 1], "123")

    def test_early_checkpoint_binds_phase_trigger_and_is_immutable(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tail = b"[GI-TRACE] ring.submit exit / device.waitIdle enter\n"
            progress = {"pid": 123, "observed_utc": "previous heartbeat", "log_bytes": 1000}
            probe.snapshot_trigger(root / "gdb", 1000, tail, progress, 121)
            for name in ("context", "trace"):
                (root / name).mkdir()
                (root / name / "input.txt").write_text("bound input")
            probe.publish_checkpoint(root, {"source": {"compiled_commit": probe.SOURCE}})
            early = root / "early-evidence"
            ready = json.loads((early / "READY.json").read_text())
            trigger = json.loads((early / "gdb/capture-trigger.json").read_text())
            self.assertEqual(trigger["latest_complete_native_progress"], progress)
            self.assertEqual(trigger["no_log_progress_seconds"], 121)
            self.assertEqual(trigger["snapshot_start_offset"], 1000 - len(tail))
            self.assertEqual(trigger["snapshot_sha256"], probe.sha(early / "gdb/target-log-tail.log"))
            for name in ("gdb/capture-trigger.json", "gdb/target-log-tail.log"):
                self.assertEqual(ready["files"][name], probe.sha(early / name))
            (root / "gdb/target-log-tail.log").write_text("later live output")
            self.assertEqual((early / "gdb/target-log-tail.log").read_bytes(), tail)
            with self.assertRaises(ValueError):
                probe.snapshot_trigger(root / "rejected", 99999, b"x" * 65537, progress, 121)

    def test_gdb_kill_and_final_reap_are_bounded_without_native_signal(self):
        for unreaped in (False, True):
            with self.subTest(unreaped=unreaped), tempfile.TemporaryDirectory() as directory:
                process = mock.Mock(pid=987, returncode=None if unreaped else -9)
                timeout = probe.subprocess.TimeoutExpired("gdb", 2)
                process.wait.side_effect = [timeout, timeout, timeout if unreaped else -9]
                with mock.patch.object(probe, "owned_target", return_value="owned"), \
                        mock.patch.object(probe.subprocess, "Popen", return_value=process), \
                        mock.patch.object(probe.os, "killpg") as kill:
                    episode = probe.capture(123, 456, Path(directory) / "native", Path(directory) / "capture")
                self.assertEqual([call.kwargs["timeout"] for call in process.wait.call_args_list], [24, 2, 2])
                self.assertEqual(kill.call_args_list, [mock.call(987, probe.signal.SIGTERM), mock.call(987, probe.signal.SIGKILL)])
                self.assertEqual(len(episode["snapshots"]), 1)
                self.assertEqual(episode["snapshots"][0]["outer_monitor_unreaped_after_kill"], unreaped)

    def test_successful_outer_exit_does_not_claim_native_detachment(self):
        for tracer, state in ((0, "S (sleeping)"), (789, "S (sleeping)"), (0, "T (stopped)")):
            with self.subTest(tracer=tracer, state=state), tempfile.TemporaryDirectory() as directory:
                status = f"PPid:\t456\nTracerPid:\t{tracer}\nState:\t{state}\n"
                process = mock.Mock(pid=987, returncode=0)
                with mock.patch.object(probe, "owned_target", return_value=status), \
                        mock.patch.object(probe.subprocess, "Popen", return_value=process), \
                        mock.patch.object(probe.time, "sleep"):
                    episode = probe.capture(123, 456, Path(directory) / "native", Path(directory) / "capture")
                compromised = tracer != 0 or state.startswith("T")
                self.assertEqual(len(episode["snapshots"]), 1 if compromised else 2)
                self.assertEqual(episode["snapshots"][0]["native_status_after"]["detachment_observed"], tracer == 0)
                self.assertEqual(episode["snapshots"][0]["native_status_after"]["observer_compromised"], compromised)

    def test_real_timeout_owns_and_kills_its_unprivileged_child(self):
        utility = shutil.which("timeout")
        self.assertIsNotNone(utility)
        command = [utility, "--signal=TERM", "--kill-after=0.1s", "0.1s", probe.sys.executable, "-c",
            "import signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(30)"]
        result = probe.subprocess.run(command, stdout=probe.subprocess.PIPE, stderr=probe.subprocess.STDOUT, timeout=2)
        self.assertIn(result.returncode, (137, -probe.signal.SIGKILL))


if __name__ == "__main__":
    unittest.main()
