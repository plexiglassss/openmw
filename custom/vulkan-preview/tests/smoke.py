#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the real current parser/VFS bridge and optionally real Vulkan pixels."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

from fixtures import generate


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--cpu-only", action="store_true")
    args = parser.parse_args()
    root = args.work.resolve()
    base = generate(root)
    receipts = []
    # Expose the actual executable on PATH, then exercise that launch form from
    # a different working directory in the first GPU case.
    os.environ["PATH"] = str(args.exe.resolve().parent) + os.pathsep + os.environ.get("PATH", "")

    def run(name, *arguments, fails=None, via_path=False):
        command = [args.exe.name if via_path else str(args.exe.resolve()), *map(str, arguments)]
        process = subprocess.run(command, text=True, capture_output=True, timeout=120,
                                 cwd=root if via_path else None)
        receipt = {"name": name, "command": command, "returncode": process.returncode,
                   "stdout": process.stdout, "stderr": process.stderr,
                   "via_path_from_fixture_directory": via_path}
        receipts.append(receipt)
        (root / "execution.json").write_text(json.dumps(receipts, indent=2) + "\n", encoding="utf-8")
        if fails is None:
            assert process.returncode == 0, receipt
        else:
            assert process.returncode != 0 and fails in process.stderr, receipt
        return process

    source = ["--data", base]
    standard = [*source, "--model", "Meshes\\FIXTURE.NIF"]
    model = json.loads(run("static hierarchy and hidden geometry", *standard, "--inspect").stdout)
    assert model["meshes"] == 1 and model["vertices"] == 4 and model["triangles"] == 2, model
    assert model["bounds"] == [[1, 4, 0], [5, 4, 4]], model
    assert model["hidden_nodes"] == 1 and model["textures"][0]["first_rgba"] == [255, 0, 0, 255], model
    strip = json.loads(run("triangle strip geometry", *source, "--model", "meshes/strips.nif", "--inspect").stdout)
    assert strip["triangles"] == 2 and strip["bounds"] == model["bounds"], strip
    priority = json.loads(run("last data root wins case-insensitively", *standard,
        "--data", root / "override", "--inspect").stdout)
    assert priority["textures"][0]["first_rgba"] == [255, 0, 255, 255], priority
    priority = json.loads(run("reversed priority restores earlier asset", "--data", root / "override",
        *standard, "--inspect").stdout)
    assert priority["textures"][0]["first_rgba"] == [255, 0, 0, 255], priority
    archived = json.loads(run("current Morrowind BSA reader", "--bsa", root / "fixture.bsa",
        "--model", "meshes/fixture.nif", "--inspect").stdout)
    assert archived["bounds"] == model["bounds"] and archived["textures"] == [
        {**model["textures"][0], "source": "BSA: " + str(root / "fixture.bsa")}], archived
    overridden = json.loads(run("loose file overrides archive", "--bsa", root / "fixture.bsa",
        "--data", root / "override", "--model", "meshes/fixture.nif", "--inspect").stdout)
    assert overridden["textures"][0]["first_rgba"] == [255, 0, 255, 255], overridden
    substitute = json.loads(run("DDS substitutes NIF TGA reference", *standard,
        "--data", root / "dds", "--inspect").stdout)
    assert substitute["textures"][0]["path"].endswith("checker.dds"), substitute
    assert substitute["textures"][0]["first_rgba"] == [0, 255, 255, 255], substitute
    compressed = json.loads(run("S3TC DDS conversion", *standard,
        "--data", root / "compressed", "--inspect").stdout)
    assert compressed["textures"][0]["width"] == 8, compressed
    assert compressed["textures"][0]["first_rgba"] == [255, 0, 0, 255], compressed

    rejected = {"bad-index": "Triangle index out of range", "cycle": "Cyclic",
                "billboard": "Unsupported preview feature", "alpha": "alpha blending",
                "missing": "Missing base texture", "truncated": "Failed to read",
                "nonfinite": "Non-finite"}
    for name, reason in rejected.items():
        run("reject " + name, *source, "--model", "meshes/" + name + ".nif", "--inspect", fails=reason)

    if not args.cpu_only:
        def pixels(name, extra, expected):
            output = root / (name + ".ppm")
            process = run(name, *source, "--model", "meshes/fixture.nif", *extra,
                "--front", "--width", 128, "--height", 128, "--validate", "--offscreen", output,
                via_path=name == "vulkan-textured-quad")
            assert "Validation errors: 0" in process.stdout, process.stdout
            raw = output.read_bytes()
            prefix = b"P6\n128 128\n255\n"
            assert raw.startswith(prefix) and len(raw) == len(prefix) + 128 * 128 * 3
            image = raw[len(prefix):]
            locations = [(32, 32), (96, 32), (32, 96), (96, 96)]
            actual = [tuple(image[(y * 128 + x) * 3:(y * 128 + x) * 3 + 3]) for x, y in locations]
            assert actual == expected, {"capture": str(output), "actual": actual, "expected": expected}
            assert tuple(image[:3]) == (10, 10, 10), "The border must be the cleared framebuffer"
            receipts[-1]["sha256"] = hashlib.sha256(raw).hexdigest()
            receipts[-1]["sampled_pixels"] = actual

        colors = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0)]
        pixels("vulkan-textured-quad", [], colors)
        pixels("vulkan-texture-override", ["--data", root / "override"], [(255, 0, 255)] * 4)
        pixels("vulkan-triangle-strips", ["--model", "meshes/strips.nif"], colors)
        pixels("vulkan-material-vertex-colors", ["--model", "meshes/tint.nif"],
               [(128, 0, 0), (0, 128, 0), (0, 0, 255), (128, 128, 0)])
        pixels("vulkan-dds-base-texture", ["--data", root / "dds"], [(0, 255, 255)] * 4)
        pixels("vulkan-s3tc-base-texture", ["--data", root / "compressed"], colors)

    (root / "execution.json").write_text(json.dumps(receipts, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"result": "passed", "executed_cases": len(receipts),
                      "vulkan_pixels_executed": not args.cpu_only,
                      "evidence": str(root / "execution.json")}, indent=2))


if __name__ == "__main__":
    main()
