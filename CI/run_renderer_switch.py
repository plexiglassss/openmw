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
    parser.add_argument("--helper", required=True, type=Path)
    parser.add_argument("--gl-probe", required=True, type=Path)
    parser.add_argument("--example-suite", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--entry", default="vulkan 1.3", choices=("vulkan 1.2", "vulkan 1.3", "vulkan 1.4"))
    parser.add_argument("--resources", type=Path)
    parser.add_argument("--icd", type=Path)
    parser.add_argument("--timeout", default=300, type=int)
    args = parser.parse_args()
    if sys.platform != "linux":
        parser.error("Context injection requires Linux")
    executable = args.openmw.resolve()
    helper = args.helper.resolve(strict=True)
    gl_probe = args.gl_probe.resolve(strict=True)
    suite = args.example_suite.resolve()
    resources = (args.resources or find_resources(executable)).resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    config = write_config(output, suite / "settings.cfg")
    mod = output / "mod"
    mod.mkdir()
    script = (Path(__file__).parent / "renderer_switch" / "player.lua").read_text()
    (mod / "player.lua").write_text(script.replace("@ENTRY@", args.entry))
    (mod / "switch.omwscripts").write_text("PLAYER: player.lua\n")
    capture = output / "capture"
    capture.mkdir()
    user = output / "user"
    user.mkdir()
    command = hub_command(executable, args.entry, config, user, resources, suite, [mod], ["switch.omwscripts"])
    command.append(f"--capture-dir={capture}")
    env = helper_env(f"{helper}:{gl_probe}", args.icd)
    code, timed_out = run_game(command, output, env, args.timeout)
    stdout = (output / "stdout.log").read_text(errors="replace")
    stderr = (output / "stderr.log").read_text(errors="replace")
    errors = []
    if "OpenGL probe loaded" not in stderr:
        errors.append("OpenGL probe did not load")
    if "OpenGL probe has no current context" in stderr:
        errors.append("OpenGL probe has no current context")
    probes = stderr.count("OpenGL probe has current context")
    if probes == 0:
        errors.append("OpenGL did not probe its context")
    if stderr.count("Rejected OpenGL context") != 1:
        errors.append("Context rejection count differs")
    if code != 0 or timed_out:
        errors.append("Switches did not exit cleanly")
    if "SWITCH done" not in stdout:
        errors.append("Switch sequence did not finish")
    captures = sorted(capture.glob("*.omwcap"))
    expected = [args.entry, args.entry, "opengl", args.entry]
    renderers = []
    if len(captures) != len(expected):
        errors.append("Capture count differs")
    for path, entry in zip(captures, expected):
        with zipfile.ZipFile(path) as archive:
            manifest = json.loads(archive.read("manifest.json"))
            renderers.append(manifest.get("renderer"))
            if manifest.get("status") != "complete":
                errors.append("Capture is incomplete")
            if manifest.get("renderer", {}).get("entry") != entry:
                errors.append("Renderer entry differs")
            with Image.open(io.BytesIO(archive.read(manifest["image"]))) as image:
                width, height = image.size
                scene = image.crop((width // 4, height // 4, 3 * width // 4, 3 * height // 4))
                if not rgb_varies(scene):
                    errors.append("Capture image has no scene")
    with executable.open("rb") as stream:
        executable_hash = hashlib.file_digest(stream, "sha256").hexdigest()
    result = {
        "test": "renderer_context_rollback", "command": command,
        "executable_sha256": executable_hash,
        "helper_sha256": hashlib.sha256(helper.read_bytes()).hexdigest(),
        "gl_probe_sha256": hashlib.sha256(gl_probe.read_bytes()).hexdigest(),
        "current_context_probes": probes,
        "settings_sha256": hashlib.sha256((config / "settings.cfg").read_bytes()).hexdigest(),
        "icd": env.get("VK_DRIVER_FILES"), "returncode": code, "timed_out": timed_out,
        "renderers": renderers, "errors": errors,
    }
    (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return bool(errors)


if __name__ == "__main__":
    sys.exit(main())
