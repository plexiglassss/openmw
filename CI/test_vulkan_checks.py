#!/usr/bin/env python3

import json
import os
import sys
import tempfile
import time
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_vulkan_tests
import run_vulkan_capture
import run_vulkan_tests
import vulkan_ci

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
import integration_tests


CASES = {
    "components": [
        ("VulkanDevice", "creates_an_instance"),
        ("Shaders/SpirvPermutations", "compiles/basic"),
        ("Shaders/SpirvPermutations", "compiles/second"),
    ],
    "openmw": [("MWRenderGpuSceneVk", "lays_the_opaque_depth_down_before_shading")],
}


class CheckerTest(unittest.TestCase):
    def setUp(self):
        self.room = tempfile.TemporaryDirectory()
        self.folder = Path(self.room.name)
        self.write_fixture()

    def tearDown(self):
        self.room.cleanup()

    def write_fixture(self):
        runs = {"runs": []}
        for suite, cases in CASES.items():
            root = ET.Element("testsuites")
            tests = ET.SubElement(root, "testsuite", tests=str(len(cases)), failures="0", errors="0")
            for name, test in cases:
                ET.SubElement(tests, "testcase", classname=name, name=test, status="run", result="completed")
            ET.ElementTree(root).write(self.folder / f"{suite}.xml", encoding="unicode")
            (self.folder / f"{suite}.log").write_text("", encoding="utf-8")
            runs["runs"].append({"name": suite, "returncode": 0, "timed_out": False})
        (self.folder / "runner.json").write_text(json.dumps(runs), encoding="utf-8")

    def cases(self, suite):
        root = ET.parse(self.folder / f"{suite}.xml").getroot()
        return root, list(root.iter("testcase"))

    def save(self, suite, root):
        ET.ElementTree(root).write(self.folder / f"{suite}.xml", encoding="unicode")

    def test_finds_installed_resources(self):
        for relative in ("share/openmw/resources", "share/games/openmw/resources"):
            with self.subTest(relative=relative), tempfile.TemporaryDirectory() as directory:
                install = Path(directory)
                resources = install / relative
                (resources / "vfs").mkdir(parents=True)
                self.assertEqual(run_vulkan_capture.find_resources(install / "bin/openmw"), resources)
        with self.assertRaises(FileNotFoundError):
            run_vulkan_capture.find_resources(self.folder / "bin/openmw")

    def test_checks_capture_messages(self):
        warnings = sorted(check_vulkan_tests.WARNINGS)
        failures = ["VUID-Example-invalid", "SYNC-HAZARD-WRITE-AFTER-WRITE", "Unknown-warning", "UNNAMED"]
        messages = warnings + failures
        text = "\n".join(f"Vulkan {name if name != 'UNNAMED' else ''}: message" for name in messages)
        self.assertEqual(run_vulkan_capture.scan_text(text), sorted(failures))
        data = json.dumps({"ids": [{"id": name} for name in messages] + [{"id": "Loader Message"}, {}]})
        self.assertEqual(run_vulkan_capture.scan_messages(data), sorted(failures))
        self.assertEqual(run_vulkan_capture.scan_text("Validation Error: failed"), ["Validation Error"])

    def test_rejects_unprepared_log(self):
        for prefix in ("", "[05:26:00.000 E] ", "[       OK ] scene\n"):
            with self.subTest(prefix=prefix):
                self.assertEqual(
                    run_vulkan_capture.scan_text(prefix + "Unprepared shader: compatibility/objects\n"),
                    ["Unprepared shader"],
                )

    def test_rejects_preparation_failure(self):
        for text in (
            "Shader preparation failed: missing program",
            "Shader preparation failed. Try OpenGL; see openmw.log.",
            "Shader preparation failed with an unknown exception",
        ):
            with self.subTest(text=text):
                self.assertEqual(run_vulkan_capture.scan_text(text), ["Shader preparation failed"])

    def test_requires_preparation_control(self):
        stdout = self.folder / "stdout.log"
        stdout.write_text("", encoding="utf-8")
        (self.folder / "stderr.log").write_text("", encoding="utf-8")
        self.assertEqual(
            run_vulkan_capture.check_process(self.folder),
            ["Shader preparation control did not finish", "Settings control did not finish"],
        )
        stdout.write_text(
            "Shader preparation gamma change\n"
            "Shader preparation weather upgrades off\n"
            "Shader preparation weather upgrades unchanged\n"
            "Shader preparation weather upgrades on\n"
            "Shader preparation upgrades off\n"
            "Shader preparation upgrades unchanged\n"
            "Shader preparation upgrades on\n"
            "Shader preparation control passed\n",
            encoding="utf-8",
        )
        self.assertEqual(run_vulkan_capture.check_process(self.folder), [])
        with stdout.open("a", encoding="utf-8") as output:
            output.write("Unprepared shader: control\n")
        self.assertEqual(
            run_vulkan_capture.check_process(self.folder), ["Process validation error: Unprepared shader"]
        )

    def test_rejects_settings_rebuilds(self):
        for activity in ("Discovery round 0", "Built 2 pipelines", "Prepared 3 models"):
            for index in (1, 4, 8):
                with self.subTest(activity=activity, index=index):
                    lines = [
                        "Shader preparation gamma change",
                        "Shader preparation weather upgrades off",
                        "Built 4 pipelines",
                        "Shader preparation weather upgrades unchanged",
                        "Shader preparation weather upgrades on",
                        "Shader preparation upgrades off",
                        "Built 4 pipelines",
                        "Shader preparation upgrades unchanged",
                        "Shader preparation upgrades on",
                    ]
                    self.assertEqual(run_vulkan_capture.check_settings("\n".join(lines)), [])
                    lines.insert(index, activity)
                    self.assertEqual(
                        run_vulkan_capture.check_settings("\n".join(lines)),
                        ["Unchanged shaders triggered preparation"],
                    )

    def test_requires_wireframe_pixels(self):
        self.assertEqual(run_vulkan_capture.check_wireframe(self.folder), ["Wireframe screenshots are missing"])
        screenshots = self.folder / "user" / "screenshots"
        screenshots.mkdir(parents=True)
        image = Image.new("RGB", (32, 32))
        image.putdata([(x * 8, y * 8, 0) for y in range(32) for x in range(32)])
        image.save(screenshots / "screenshot000.png")
        image.save(screenshots / "screenshot001.png")
        self.assertEqual(
            run_vulkan_capture.check_wireframe(self.folder), ["Wireframe screenshots did not change"]
        )
        image.transpose(Image.Transpose.FLIP_LEFT_RIGHT).save(screenshots / "screenshot001.png")
        self.assertEqual(run_vulkan_capture.check_wireframe(self.folder), [])

    def test_accepts_valid_fixture(self):
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])

    def test_rejects_failed_test(self):
        root, cases = self.cases("components")
        ET.SubElement(cases[0], "failure", message="bad")
        self.save("components", root)
        self.assertTrue(any("Failed test" in text for text in check_vulkan_tests.check_folder(self.folder)))

    def test_rejects_missing_witness(self):
        root, cases = self.cases("components")
        root.find("testsuite").remove(cases[0])
        profile = ET.SubElement(
            root.find("testsuite"),
            "testcase",
            classname="VulkanDeviceProfile",
            name="round_trips_through_the_profiles_layer",
        )
        ET.SubElement(profile, "skipped", message="The Profiles layer is not installed")
        self.save("components", root)
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("Missing witness" in text for text in errors))

    def test_rejects_missing_spirv(self):
        root, cases = self.cases("components")
        root.find("testsuite").remove(cases[1])
        root.find("testsuite").remove(cases[2])
        self.save("components", root)
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertIn("Missing SPIR-V permutations", errors)

    def test_rejects_unknown_skip(self):
        root, cases = self.cases("components")
        ET.SubElement(cases[1], "skipped", message="No compiler")
        self.save("components", root)
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("Unexpected skip" in text for text in errors))

    def test_scopes_device_skip(self):
        reason = "No address binding reports on this device"
        self.assertTrue(
            check_vulkan_tests.skip_allowed("VulkanAddressTable.a_bound_buffer_reads_back_by_name", reason)
        )
        self.assertFalse(check_vulkan_tests.skip_allowed("VulkanDevice.creates_an_instance", reason))

    def test_rejects_disabled_test(self):
        root, cases = self.cases("components")
        cases[1].set("status", "notrun")
        cases[1].set("result", "suppressed")
        self.save("components", root)
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("Test did not run" in text for text in errors))

    def test_rejects_unknown_vuid(self):
        path = self.folder / "components.log"
        path.write_text(
            "[ RUN      ] VulkanDevice.creates_an_instance\nVulkan VUID-example-bad: broken\n",
            encoding="utf-8",
        )
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("VUID-example-bad" in text for text in errors))

    def test_accepts_named_vuid(self):
        path = self.folder / "components.log"
        path.write_text(
            "[ RUN      ] VulkanLayers.sync_mode_finds_a_hazard\n"
            "Vulkan SYNC-HAZARD-WRITE-AFTER-WRITE: expected\n",
            encoding="utf-8",
        )
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])

    def test_rejects_alpha_only(self):
        image = Image.new("RGBA", (32, 8), (20, 30, 40, 0))
        image.putdata([(20, 30, 40, value % 256) for value in range(256)])
        self.assertFalse(run_vulkan_capture.rgb_varies(image))

    def test_accepts_rgb_scene(self):
        image = Image.new("RGB", (32, 8))
        image.putdata([(value % 256, value // 2, value // 4) for value in range(256)])
        self.assertTrue(run_vulkan_capture.rgb_varies(image))

    def test_rejects_small_overlay(self):
        image = Image.new("RGB", (640, 480), (20, 30, 40))
        for value in range(32):
            image.putpixel((value, 0), (value * 4, value * 2, value))
        self.assertFalse(run_vulkan_capture.rgb_varies(image))

    def test_replaces_video_values(self):
        source = "[Video]\nresolution x = 1\n[Game]\nfoo = true\n[Video]\nvsync mode = 1\n"
        settings = run_vulkan_capture.video_settings(source)
        self.assertEqual(settings.count("resolution x = 640"), 1)
        self.assertEqual(settings.count("vsync mode = 0"), 1)
        self.assertNotIn("resolution x = 1", settings)
        self.assertNotIn("vsync mode = 1", settings)

    def test_selects_lavapipe(self):
        manifests = self.folder / "icd"
        manifests.mkdir()
        selected = manifests / "lvp_icd.json"
        selected.write_text("{}", encoding="utf-8")
        self.assertEqual(vulkan_ci.lavapipe(manifests), selected)
        (manifests / "lvp_icd.x86_64.json").write_text("{}", encoding="utf-8")
        with self.assertRaises(RuntimeError):
            vulkan_ci.lavapipe(manifests)

    def test_rejects_teardown_vuid(self):
        path = self.folder / "components.log"
        path.write_text(
            "[ RUN      ] VulkanLayers.sync_mode_finds_a_hazard\n"
            "Vulkan SYNC-HAZARD-WRITE-AFTER-WRITE: expected\n"
            "[       OK ] VulkanLayers.sync_mode_finds_a_hazard\n"
            "Vulkan SYNC-HAZARD-WRITE-AFTER-WRITE: teardown\n",
            encoding="utf-8",
        )
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("startup" in text for text in errors))

    def test_rejects_unassigned_error(self):
        path = self.folder / "openmw.log"
        path.write_text(
            "[ RUN      ] MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading\n"
            "[12:00 E] Vulkan UNASSIGNED-Test-Error: broken\n",
            encoding="utf-8",
        )
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("UNASSIGNED-Test-Error" in text for text in errors))

    def test_accepts_shader_warnings(self):
        path = self.folder / "openmw.log"
        path.write_text(
            "Vulkan WARNING-Shader-OutputNotConsumed: unused\n"
            "Vulkan Undefined-Value-ShaderOutputNotConsumed-DynamicRendering: unused\n",
            encoding="utf-8",
        )
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])

    def test_scopes_gpu_warning(self):
        path = self.folder / "components.log"
        path.write_text(
            "[ RUN      ] VulkanLayers.gpu_mode_reaches_the_layer\n"
            "Vulkan WARNING-Setting-Limit-Adjusted: adjusted\n",
            encoding="utf-8",
        )
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])
        path.write_text("Vulkan WARNING-Setting-Limit-Adjusted: adjusted\n", encoding="utf-8")
        errors = check_vulkan_tests.check_folder(self.folder)
        self.assertTrue(any("WARNING-Setting-Limit-Adjusted" in text for text in errors))

    def test_accepts_the_older_layer_gpu_skip(self):
        name = "VulkanLayers.gpu_mode_reaches_the_layer"
        reason = "No device runs vulkan 1.3; device 0 lacks maxUpdateAfterBindDescriptorsInAllPools 16384 (has 32)"
        self.assertTrue(check_vulkan_tests.skip_allowed(name, reason))
        self.assertFalse(check_vulkan_tests.skip_allowed("VulkanLayers.sync_mode_finds_a_hazard", reason))
        path = self.folder / "components.log"
        path.write_text(
            f"[ RUN      ] {name}\n"
            "Vulkan WARNING-GPU-Assisted-Validation: Internal Warning: Setting a limit to 32\n",
            encoding="utf-8",
        )
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])

    def test_timeout_saves_output(self):
        binary = self.folder / "slow-test"
        child = self.folder / "child.pid"
        binary.write_text(
            f"#!/bin/sh\nsleep 60 &\necho $! > {child}\necho before-timeout\nwait\n",
            encoding="utf-8",
        )
        binary.chmod(0o755)
        result = run_vulkan_tests.run_suite(
            "components", binary, self.folder, os.environ.copy(), 0.1, True
        )
        self.assertTrue(result["timed_out"])
        self.assertIn("before-timeout", (self.folder / "components.log").read_text())
        pid = int(child.read_text())
        live = True
        for _ in range(20):
            status = Path(f"/proc/{pid}/stat")
            if not status.exists() or status.read_text().split()[2] == "Z":
                live = False
                break
            time.sleep(0.05)
        self.assertFalse(live)

    def test_merges_shard_reports(self):
        _, cases = self.cases("components")
        parts = []
        for index, case in enumerate(cases):
            shard = ET.Element("testsuites", tests="1", failures="0")
            suite = ET.SubElement(shard, "testsuite", name=case.get("classname"), tests="1", failures="0")
            suite.append(case)
            parts.append(self.folder / f"shard-{index}.xml")
            ET.ElementTree(shard).write(parts[-1], encoding="unicode")
        run_vulkan_tests.merge_xml(parts, self.folder / "components.xml")
        merged, merged_cases = self.cases("components")
        self.assertEqual([check_vulkan_tests.test_name(case) for case in merged_cases],
                         [check_vulkan_tests.test_name(case) for case in cases])
        self.assertEqual(merged.get("tests"), str(len(cases)))
        self.assertEqual([suite.get("tests") for suite in merged.iter("testsuite")], ["1", "2"])
        self.assertEqual(check_vulkan_tests.check_folder(self.folder), [])


class IntegrationCheckerTest(unittest.TestCase):
    def setUp(self):
        self.room = tempfile.TemporaryDirectory()
        self.folder = Path(self.room.name)
        self.renderer = "vulkan 1.4"
        (self.folder / "renderer.status").write_text(
            f'"{self.renderer}"\n"{self.renderer}"\n"success"\n""\n0\n""\n', encoding="utf-8"
        )
        self.valid = (
            "validate_core=true\n"
            "validate_sync=true\n"
            "Vulkan layers VK_LAYER_KHRONOS_validation\n"
        )

    def tearDown(self):
        self.room.cleanup()

    def check(self, text):
        return integration_tests.check_vulkan(self.folder, self.renderer, text)

    def test_accepts_shader_warnings(self):
        text = (
            self.valid
            + "Vulkan WARNING-Shader-OutputNotConsumed: unused\n"
            + "Vulkan Undefined-Value-ShaderOutputNotConsumed-DynamicRendering: unused\n"
        )
        self.assertEqual(self.check(text), [])

    def test_rejects_validation_errors(self):
        text = (
            self.valid
            + "Vulkan WARNING-Shader-OutputNotConsumed: unused\n"
            + "Vulkan VUID-example-bad: broken\n"
            + "Vulkan SYNC-HAZARD-READ-AFTER-WRITE: broken\n"
            + "Vulkan UNASSIGNED-Test-Error: broken\n"
            + "Vulkan WARNING-Unknown: broken\n"
            + "Vulkan : unnamed\n"
            + "Validation Error: unnamed\n"
        )
        self.assertEqual(
            self.check(text),
            [
                "validation error SYNC-HAZARD-READ-AFTER-WRITE",
                "validation error UNASSIGNED-Test-Error",
                "validation error VUID-example-bad",
                "validation error WARNING-Unknown",
                "validation error unnamed",
            ],
        )

    def test_requires_validation_setup(self):
        (self.folder / "renderer.status").unlink()
        self.assertEqual(
            self.check(""),
            [
                "renderer status differs",
                "validation missing validate_core=true",
                "validation missing validate_sync=true",
                "validation layer missing",
            ],
        )


if __name__ == "__main__":
    unittest.main()
