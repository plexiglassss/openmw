import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock
import urllib.request
import zipfile

import vulkan_gi_replay as replay


def metadata():
    repo = {"full_name": replay.REPOSITORY, "id": 42}
    run = {"id": replay.RUN, "head_sha": replay.PRODUCER, "run_attempt": 1,
        "path": ".github/workflows/vulkan-gi-diagnostic.yml", "repository": repo, "head_repository": repo,
        "status": "completed", "conclusion": "failure"}
    names = ["Reject production drift and run observer controls", "Bind CPU and exact compiler and software graphics stack",
        "Build pristine native executables", "Preserve pristine executables and link the single copied trace TU",
        "Retain the exact dynamic runtime closure", "Upload diagnostic replay inputs before native execution"]
    job = {"id": replay.JOB, "run_id": replay.RUN, "head_sha": replay.PRODUCER, "name": "DiagnosticOnly",
        "run_attempt": 1, "steps": [{"name": name, "conclusion": "success"} for name in names]}
    artifact = {"id": replay.ARTIFACT, "name": "UNVERIFIED-gi-diagnostic-inputs-" + replay.PRODUCER,
        "digest": "sha256:" + replay.ARCHIVE_SHA, "size_in_bytes": replay.ARCHIVE_BYTES, "expired": False,
        "workflow_run": {"id": replay.RUN, "head_sha": replay.PRODUCER, "repository_id": 42, "head_repository_id": 42}}
    return run, job, artifact


class ReplayControls(unittest.TestCase):
    def test_artifact_provenance_is_pinned_without_promoting_failed_diagnostic(self):
        rows = metadata()
        result = replay.authenticate(mock.Mock(get=mock.Mock(side_effect=rows)))
        self.assertEqual(result["run"]["conclusion"], "failure")
        self.assertIn("NOT_PRIOR_TEST_ACCEPTANCE", result["scope"])
        changes = [(0, "head_sha", "bad"), (0, "run_attempt", 2), (1, "run_id", 0),
            (2, "digest", "sha256:" + "0" * 64), (2, "size_in_bytes", 0), (2, "expired", True)]
        for index, key, value in changes:
            with self.subTest(index=index, key=key):
                changed = copy.deepcopy(rows)
                changed[index][key] = value
                with self.assertRaises(ValueError):
                    replay.authenticate(mock.Mock(get=mock.Mock(side_effect=changed)))
        changed = copy.deepcopy(rows)
        changed[1]["steps"][2]["conclusion"] = "failure"
        with self.assertRaises(ValueError):
            replay.authenticate(mock.Mock(get=mock.Mock(side_effect=changed)))

    def test_redirect_strips_credentials_and_rejects_http(self):
        request = urllib.request.Request("https://api.github.com/repos/x/actions/artifacts/1/zip",
            headers={"Authorization": "Bearer do-not-forward"})
        handler = replay.SafeRedirect()
        redirected = handler.redirect_request(request, None, 302, "found", {}, "https://example.test/input.zip")
        self.assertIsNone(redirected.get_header("Authorization"))
        with self.assertRaises(ValueError):
            handler.redirect_request(request, None, 302, "found", {}, "http://example.test/input.zip")

    def test_archive_rejects_escape_alias_and_links(self):
        for names in (("../escape",), ("A", "a"), ("absolute\\path",), ("link",)):
            with self.subTest(names=names), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                archive = root / "x.zip"
                with zipfile.ZipFile(archive, "w") as out:
                    for name in names:
                        item = zipfile.ZipInfo(name)
                        if name == "link":
                            item.external_attr = 0o120777 << 16
                        out.writestr(item, b"data")
                with self.assertRaises(ValueError):
                    replay.unpack(archive, root / "out")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            with zipfile.ZipFile(root / "x.zip", "w") as out:
                out.writestr("a/file", b"data")
            result = replay.unpack(root / "x.zip", root / "out")
            self.assertEqual(result, {"a/file": replay.sha(root / "out/a/file")})

    def test_modes_preserve_target_and_isolate_overrides_and_caches(self):
        inherited = {"GTEST_FILTER": "wrong", "GTEST_SHARD_INDEX": "1", "LP_NATIVE_VECTOR_WIDTH": "128",
            "GALLIVM_PERF": "no_opt", "GALLIVM_DEBUG": "symbols", "LD_PRELOAD": "wrong", "GH_TOKEN": "secret"}
        with mock.patch.dict(os.environ, inherited, clear=True):
            baseline = replay.environment(Path("/inputs"), Path("/baseline"), "baseline")
            diagnostic = replay.environment(Path("/inputs"), Path("/ir"), "ir-asm")
        for name in inherited:
            self.assertNotIn(name, baseline)
        self.assertEqual(baseline["GALLIUM_DUMP_CPU"], "1")
        self.assertEqual(diagnostic["GALLIVM_DEBUG"], "ir,asm")
        self.assertNotEqual(baseline["MESA_SHADER_CACHE_DIR"], diagnostic["MESA_SHADER_CACHE_DIR"])
        command = replay.native_command(Path("/inputs"), Path("/baseline"))
        self.assertIn("--gtest_filter=" + replay.common.TARGET, command)
        self.assertEqual(command[3], "/inputs/openmw-tests")
        self.assertLessEqual(replay.TIMEOUT + 4, 300)

    def test_real_loader_child_identity_and_wrong_owner_rejection(self):
        loader = Path("/lib64/ld-linux-x86-64.so.2")
        if not loader.exists():
            self.skipTest("x86_64 Linux loader unavailable")
        command = [str(loader), "/bin/sleep", "10"]
        process = subprocess.Popen(command)
        try:
            replay.time.sleep(0.03)
            status = replay.owned(process.pid, os.getpid(), command)
            self.assertIn("TracerPid:", status)
            with self.assertRaises(ValueError):
                replay.owned(process.pid, os.getpid() + 1, command)
            with self.assertRaises(ValueError):
                replay.owned(process.pid, os.getpid(), command + ["bad"])
        finally:
            process.terminate()
            process.wait(timeout=2)

    def test_xml_rejects_errors_skips_missing_and_other_cases(self):
        suite, case = replay.common.TARGET.split(".")
        base = f'<testsuites><testsuite><testcase classname="{suite}" name="{case}" status="run" result="completed">{{}}</testcase></testsuite></testsuites>'
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "native.xml"
            self.assertFalse(replay.xml_result(path)["passed"])
            for inner in ("", "<error/>", "<failure/>", "<skipped/>"):
                path.write_text(base.format(inner))
                self.assertEqual(replay.xml_result(path)["passed"], not inner)
            path.write_text(base.replace(case, "wrong").format(""))
            self.assertFalse(replay.xml_result(path)["passed"])

    def test_capture_requires_registers_and_detachment_with_privileged_deadline(self):
        status = "PPid:\t123\nTracerPid:\t0\nState:\tS (sleeping)\n"
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            process = mock.Mock(pid=77, returncode=0)
            details = {"errors": [], "threads": [{"name": "llvmpipe-0", "simd_register_names": ["zmm24"]}]}
            def start(*args, **kwargs):
                for target in root.glob("gdb/*"):
                    if target.is_dir():
                        (target / "capture.json").write_text(json.dumps(details))
                return process
            with mock.patch.object(replay, "owned", return_value=status), \
                    mock.patch.object(replay.subprocess, "Popen", side_effect=start) as popen, \
                    mock.patch.object(replay.time, "sleep"):
                result = replay.capture(12, ["loader"], root / "gdb")
            self.assertEqual(len(result["snapshots"]), 2)
            self.assertTrue(all(x["register_capture_complete"] for x in result["snapshots"]))
            self.assertEqual(popen.call_args_list[0].args[0][:7], ["sudo", "-n", "timeout", "--signal=TERM", "--kill-after=2s", "20s", "gdb"])
            self.assertEqual(process.wait.call_args.kwargs["timeout"], 24)
        for state in ("TracerPid:\t777\nState:\tS (sleeping)\n", "TracerPid:\t0\nState:\tT (stopped)\n"):
            with tempfile.TemporaryDirectory() as temp, mock.patch.object(replay, "owned", return_value=state), \
                    mock.patch.object(replay.subprocess, "Popen", return_value=mock.Mock(pid=77, returncode=0)):
                result = replay.capture(12, ["loader"], Path(temp) / "gdb")
                self.assertEqual(len(result["snapshots"]), 1)
                self.assertTrue(result["snapshots"][0]["native_status_after"]["observer_compromised"])
                self.assertFalse(result["snapshots"][0]["register_capture_complete"])

    def test_outer_debugger_reap_and_native_stop_are_bounded(self):
        status = "PPid:\t123\nTracerPid:\t0\nState:\tS (sleeping)\n"
        process = mock.Mock(pid=77, returncode=None)
        process.wait.side_effect = subprocess.TimeoutExpired("observer", 24)
        with tempfile.TemporaryDirectory() as temp, mock.patch.object(replay, "owned", return_value=status), \
                mock.patch.object(replay.subprocess, "Popen", return_value=process), \
                mock.patch.object(replay.os, "killpg") as kill:
            result = replay.capture(12, ["loader"], Path(temp) / "gdb")
            self.assertEqual([x.kwargs["timeout"] for x in process.wait.call_args_list], [24, 2, 2])
            self.assertTrue(result["snapshots"][0]["outer_monitor_unreaped_after_kill"])
            self.assertEqual(kill.call_args_list, [mock.call(77, replay.signal.SIGTERM), mock.call(77, replay.signal.SIGKILL)])
        process.reset_mock()
        with mock.patch.object(replay.os, "killpg"):
            self.assertTrue(replay.stop(process))
        self.assertEqual([x.kwargs["timeout"] for x in process.wait.call_args_list], [2, 2])

    def test_register_script_retains_full_registers_without_memory_dump(self):
        source = Path(replay.__file__).with_name("vulkan_gi_replay_gdb.py").read_text()
        self.assertIn('command("info all-registers"', source)
        self.assertIn('command("x/64i $pc"', source)
        self.assertNotIn("read_memory", source)
        self.assertNotIn("x/256", source)


if __name__ == "__main__":
    unittest.main()
