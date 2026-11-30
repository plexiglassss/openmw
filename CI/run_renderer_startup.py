#!/usr/bin/env python3

import argparse
import hashlib
import io
import json
from pathlib import Path
import sys
import zipfile

from PIL import Image

from run_vulkan_capture import find_resources, helper_env, hub_command, rgb_varies, run_game, write_config


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--openmw", required=True, type=Path)
    parser.add_argument("--example-suite", required=True, type=Path)
    parser.add_argument("--helper", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--entry", default="vulkan 1.3")
    parser.add_argument("--resources", type=Path)
    parser.add_argument("--icd", type=Path)
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--timeout", default=180, type=int)
    args = parser.parse_args()
    if sys.platform != "linux":
        parser.error("The GL probe requires Linux")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    suite = args.example_suite.resolve()
    executable = args.openmw.resolve()
    resources = (args.resources or find_resources(executable)).resolve()
    guard = args.helper.resolve(strict=True)
    config = write_config(output, suite / "settings.cfg")
    capture = output / "capture"
    capture.mkdir()
    user = output / "user"
    user.mkdir()
    command = hub_command(executable, args.entry, config, user, resources, suite) + [
        f"--capture-dir={capture}", "--capture-quality=user", "--snapshot-at-frame=120", "--exit-after-capture",
    ]
    env = helper_env(guard, args.icd, args.headless)
    if args.headless:
        command.append("--headless")
    settings_hash = hashlib.sha256((config / "settings.cfg").read_bytes()).hexdigest()
    code, timed_out = run_game(command, output, env, args.timeout)
    stderr = (output / "stderr.log").read_text(errors="replace")
    errors = []
    if "OpenGL probe loaded" not in stderr:
        errors.append("OpenGL probe did not load")
    if code != 0 or timed_out:
        errors.append("Startup did not exit cleanly")
    if "OpenGL probe has no current context" in stderr:
        errors.append("OpenGL probe has no current context")
    probes = stderr.count("OpenGL probe has current context")
    if args.entry == "opengl" and probes == 0:
        errors.append("OpenGL did not probe its context")
    if args.entry != "opengl" and probes != 0:
        errors.append("Vulkan called OpenGL")
    captures = list(capture.glob("*.omwcap"))
    manifest = {}
    if len(captures) != 1:
        errors.append("Capture count differs")
    else:
        with zipfile.ZipFile(captures[0]) as archive:
            manifest = json.loads(archive.read("manifest.json"))
            if manifest.get("status") != "complete":
                errors.append("Capture is incomplete")
            if manifest.get("renderer", {}).get("entry") != args.entry:
                errors.append("Renderer entry differs")
            with Image.open(io.BytesIO(archive.read(manifest["image"]))) as image:
                if not rgb_varies(image, manifest.get("watermark")):
                    errors.append("Capture image has no scene")
    with executable.open("rb") as stream:
        executable_hash = hashlib.file_digest(stream, "sha256").hexdigest()
    fixtures = [suite / "game_template/data/template.omwgame", suite / "the_hub/data/the_hub.omwaddon"]
    result = {
        "test": "opengl_probes_current_context" if args.entry == "opengl" else "vulkan_start_avoids_gl",
        "command": command, "helper_sha256": hashlib.sha256(guard.read_bytes()).hexdigest(),
        "executable_sha256": executable_hash, "settings_sha256": settings_hash,
        "fixtures": {str(path): hashlib.sha256(path.read_bytes()).hexdigest() for path in fixtures},
        "icd": env.get("VK_DRIVER_FILES"),
        "returncode": code, "timed_out": timed_out, "current_context_probes": probes,
        "renderer": manifest.get("renderer"), "errors": errors,
    }
    (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return bool(errors)


if __name__ == "__main__":
    sys.exit(main())
