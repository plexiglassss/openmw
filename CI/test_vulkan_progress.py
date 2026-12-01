#!/usr/bin/env python3

import json
import os
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import run_vulkan_tests


class NativeProgressTest(unittest.TestCase):
    def setUp(self):
        self.room = tempfile.TemporaryDirectory()
        self.folder = Path(self.room.name)

    def tearDown(self):
        self.room.cleanup()

    def test_timeout_diagnostics_keep_progress_and_unavailable_thread_fields(self):
        log = self.folder / "native.log"
        log.write_text("[ RUN      ] VulkanDevice.first\n[ RUN      ] VulkanDevice.waits\n", encoding="utf-8")
        proc_root = self.folder / "proc"
        proc = proc_root / "123"
        task = proc / "task" / "124"
        task.mkdir(parents=True)
        (proc / "status").write_text("Threads:\t1\n", encoding="utf-8")
        (task / "wchan").write_text("futex_wait_queue", encoding="utf-8")
        job = {"process": SimpleNamespace(pid=123, returncode=None), "name": "openmw", "index": 1, "log": log}
        snapshot = run_vulkan_tests.diagnostic_snapshot(job, time.monotonic(), "timeout", proc_root)
        self.assertEqual(snapshot["latest_observed_testcase"], "VulkanDevice.waits")
        self.assertEqual(snapshot["thread_count"], 1)
        self.assertFalse(snapshot["threads_truncated"])
        self.assertEqual(snapshot["threads"][0]["wchan"]["text"], "futex_wait_queue")
        self.assertIn("unavailable", snapshot["threads"][0]["stack"])
        self.assertIn("observed_utc", snapshot)
        self.assertEqual(snapshot["returncode"], None)

    def test_sharded_timeout_preserves_failure_with_separate_diagnostics(self):
        binary = self.folder / "slow-shard"
        binary.write_text("#!/bin/sh\necho '[ RUN      ] VulkanDevice.waits'\nsleep 60\n", encoding="utf-8")
        binary.chmod(0o755)
        runs = run_vulkan_tests.run_sharded(
            [("openmw", binary)], self.folder, os.environ.copy(), 0.1, True, 2, self.folder / "cache"
        )
        self.assertTrue(runs[0]["timed_out"])
        self.assertNotEqual(runs[0]["returncode"], 0)
        for index, result in enumerate(runs[0]["shards"]):
            self.assertTrue(result["timed_out"])
            self.assertNotEqual(result["returncode"], 0)
            folder = self.folder / "diagnostics" / f"openmw-{index}"
            snapshot = json.loads((folder / "timeout.json").read_text())
            self.assertEqual(snapshot["event"], "timeout")
            self.assertEqual(snapshot["latest_observed_testcase"], "VulkanDevice.waits")
            self.assertEqual(snapshot["returncode"], None)  # captured before the existing group termination
            progress = [json.loads(line) for line in (folder / "progress.jsonl").read_text().splitlines()]
            self.assertEqual(progress[-1], snapshot)
            self.assertIn("[ RUN      ] VulkanDevice.waits", (self.folder / "shards" / f"openmw-{index}.log").read_text())

    def test_optional_diagnostic_failure_does_not_change_shard_result(self):
        binary = self.folder / "finished-shard"
        for code in (0, 7):
            with self.subTest(returncode=code):
                binary.write_text(f"#!/bin/sh\nexit {code}\n", encoding="utf-8")
                binary.chmod(0o755)
                with mock.patch.object(run_vulkan_tests, "diagnostic_snapshot", side_effect=PermissionError("denied")):
                    runs = run_vulkan_tests.run_sharded(
                        [("openmw", binary)], self.folder, os.environ.copy(), 5, True, 2, self.folder / "cache"
                    )
                self.assertFalse(runs[0]["timed_out"])
                self.assertEqual(runs[0]["returncode"], code)
                self.assertTrue(all(shard["returncode"] == code and not shard["timed_out"] for shard in runs[0]["shards"]))


if __name__ == "__main__":
    unittest.main()
