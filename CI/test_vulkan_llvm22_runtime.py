import copy
import gzip
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

import vulkan_llvm22_runtime as runtime


class RuntimeBuildControls(unittest.TestCase):
    def test_download_rejects_mismatched_bytes_and_unencrypted_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "input"
            path.write_bytes(b"verified input")
            row = {"url": "https://example.test/input", "sha256": runtime.sha(path), "bytes": path.stat().st_size}
            runtime.checked_download(row, path)
            for key, value in (("url", "http://example.test/input"), ("sha256", "0" * 64), ("bytes", 1)):
                with self.subTest(key=key), self.assertRaises(ValueError):
                    runtime.checked_download(dict(row, **{key: value}), path)

    def test_signed_index_requires_key_signature_and_both_index_hashes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            fingerprint = "A" * 40
            packages = b"Package: llvm-22\nVersion: pinned\n\n"
            (root / "Packages.gz").write_bytes(gzip.compress(packages))
            (root / "Packages").write_bytes(packages)
            release = "SHA256:\n {} {} main/binary-amd64/Packages.gz\n {} {} main/binary-amd64/Packages\nEND\n".format(
                runtime.sha(root / "Packages.gz"), (root / "Packages.gz").stat().st_size,
                runtime.sha(root / "Packages"), len(packages))
            (root / "InRelease").write_text(release)
            signature = subprocess.CompletedProcess([], 0, "[GNUPG:] VALIDSIG " + fingerprint + " details\n")
            with mock.patch.object(runtime.subprocess, "check_output", return_value="fpr:::::::::" + fingerprint + ":\n"), \
                    mock.patch.object(runtime.subprocess, "run", return_value=signature):
                index = runtime.verify_index(root, fingerprint, root / "signature.log")
                self.assertEqual(index["llvm-22"]["Version"], "pinned")
                with self.assertRaises(ValueError):
                    runtime.verify_index(root, "B" * 40, root / "signature.log")
                (root / "InRelease").write_text(release.replace(runtime.sha(root / "Packages"), "0" * 64))
                with self.assertRaises(ValueError):
                    runtime.verify_index(root, fingerprint, root / "signature.log")
                (root / "InRelease").write_text(release)
                (root / "Packages.gz").write_bytes(b"altered compressed index")
                with self.assertRaises(ValueError):
                    runtime.verify_index(root, fingerprint, root / "signature.log")
            with mock.patch.object(runtime.subprocess, "check_output", return_value="fpr:::::::::" + fingerprint + ":\n"), \
                    mock.patch.object(runtime.subprocess, "run", return_value=subprocess.CompletedProcess([], 1, "BADSIG")):
                with self.assertRaises(ValueError):
                    runtime.verify_index(root, fingerprint, root / "signature.log")

    def test_package_selection_binds_version_origin_architecture_and_bytes(self):
        llvm = runtime.pins()["llvm"]
        row = llvm["packages"]["libllvm22"]
        entry = {"Architecture": "amd64", "Source": "llvm-toolchain-22", "Version": row["version"],
            "SHA256": row["sha256"], "Size": str(row["bytes"]), "Filename": row["url"].removeprefix(llvm["apt_origin"])}
        runtime.verify_package_pin(entry, row, llvm)
        for key, value in (("Architecture", "arm64"), ("Source", "other"), ("Version", "22.1.7"),
                ("SHA256", "0" * 64), ("Size", "1"), ("Filename", "other/input.deb")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                runtime.verify_package_pin(dict(entry, **{key: value}), row, llvm)

    def test_driver_must_link_llvm22_and_cannot_also_link_llvm21(self):
        runtime.verify_driver_dependencies(["libc.so.6", "libLLVM.so.22.1"])
        for libraries in (["libc.so.6"], ["libLLVM.so.21.1"], ["libLLVM.so.22.1", "libLLVM.so.21.1"]):
            with self.subTest(libraries=libraries), self.assertRaises(ValueError):
                runtime.verify_driver_dependencies(libraries)

    def test_both_library_and_separate_icd_targets_are_explicit_and_contained(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "meson-info").mkdir()
            path = root / "meson-info/intro-targets.json"
            targets = [{"name": "vulkan_lvp", "filename": [str(root / "libvulkan_lvp.so")]},
                {"name": "lvp_icd", "filename": [str(root / "lvp_icd.x86_64.json")]}]
            path.write_text(json.dumps(targets))
            self.assertEqual(runtime.build_targets(root), ["libvulkan_lvp.so", "lvp_icd.x86_64.json"])
            bad = copy.deepcopy(targets)
            bad[1]["filename"] = [str(root.parent / "lvp_icd.json")]
            for invalid in (targets[:1], targets + [targets[1]], bad):
                path.write_text(json.dumps(invalid))
                with self.assertRaises(ValueError):
                    runtime.build_targets(root)


if __name__ == "__main__":
    unittest.main()
