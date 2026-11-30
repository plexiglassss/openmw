#!/usr/bin/env python3

import argparse
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

from PIL import Image, ImageChops, ImageStat

import vulkan_ci
from check_vulkan_tests import WARNINGS


def run_game(command, folder, env, timeout):
    stdout = folder / "stdout.log"
    stderr = folder / "stderr.log"
    with stdout.open("w", encoding="utf-8") as out, stderr.open("w", encoding="utf-8") as err:
        process = subprocess.Popen(
            command,
            cwd=Path(command[0]).parent,
            env=env,
            stdout=out,
            stderr=err,
            text=True,
            start_new_session=True,
        )
        try:
            return process.wait(timeout=timeout), False
        except subprocess.TimeoutExpired:
            vulkan_ci.stop_group(process)
            return process.returncode, True


def rgb_varies(image, watermark=None):
    rgb = image.convert("RGB")
    width, height = rgb.size
    low = [255, 255, 255]
    high = [0, 0, 0]
    colours = {}
    mark = watermark or {}
    mx = int(mark.get("x", 0))
    my = int(mark.get("y", 0))
    mw = int(mark.get("w", 0))
    mh = int(mark.get("h", 0))
    for y in range(height):
        for x in range(width):
            if mx <= x < mx + mw and my <= y < my + mh:
                continue
            pixel = rgb.getpixel((x, y))
            colours[pixel] = colours.get(pixel, 0) + 1
            for channel in range(3):
                low[channel] = min(low[channel], pixel[channel])
                high[channel] = max(high[channel], pixel[channel])
    if not colours:
        return False
    spread = sum(high[channel] - low[channel] for channel in range(3))
    changed = sum(colours.values()) - max(colours.values())
    return len(colours) >= 16 and spread >= 24 and changed >= max(16, sum(colours.values()) // 100)


def scan_text(text):
    identity = re.compile(r"(?:^|\]\s+)Vulkan ([^\s:]+):", re.MULTILINE)
    issues = set(identity.findall(text))
    if "Vulkan :" in text:
        issues.add("UNNAMED")
    if "Validation Error:" in text:
        issues.add("Validation Error")
    for message in ("Unprepared shader", "Shader preparation failed"):
        if message in text:
            issues.add(message)
    return sorted(issues - WARNINGS)


def check_process(folder):
    stdout = (folder / "stdout.log").read_text(encoding="utf-8", errors="replace")
    stderr = (folder / "stderr.log").read_text(encoding="utf-8", errors="replace")
    errors = [f"Process validation error: {issue}" for issue in scan_text(stdout + "\n" + stderr)]
    if "Shader preparation control passed" not in stdout:
        errors.append("Shader preparation control did not finish")
    errors.extend(check_settings(stdout))
    return errors


def check_settings(stdout):
    errors = []
    for begin, end in (
        ("gamma change", "weather upgrades off"),
        ("weather upgrades unchanged", "weather upgrades on"),
        ("upgrades unchanged", "upgrades on"),
    ):
        first = stdout.find("Shader preparation " + begin)
        last = stdout.find("Shader preparation " + end, first + 1)
        if first < 0 or last < 0:
            errors.append("Settings control did not finish")
        elif re.search(r"Discovery round|Built [0-9]+ pipelines|Prepared [0-9]+ models", stdout[first:last]):
            errors.append("Unchanged shaders triggered preparation")
    return sorted(set(errors))


def check_wireframe(folder):
    screenshots = sorted((folder / "user" / "screenshots").glob("screenshot*.png"))
    if len(screenshots) != 2:
        return ["Wireframe screenshots are missing"]
    with Image.open(screenshots[0]) as first, Image.open(screenshots[1]) as second:
        if first.size != second.size:
            return ["Wireframe screenshot sizes differ"]
        if not rgb_varies(first) or not rgb_varies(second):
            return ["Wireframe screenshots have no scene"]
        difference = ImageStat.Stat(ImageChops.difference(first.convert("RGB"), second.convert("RGB")))
        if sum(difference.mean) / 3 < 2:
            return ["Wireframe screenshots did not change"]
    return []


def scan_messages(data):
    messages = json.loads(data)
    return sorted(
        {row.get("id", "UNNAMED") for row in messages.get("ids", [])} - WARNINGS - {"Loader Message"}
    )


def inspect_cap(path, entry):
    errors = []
    with zipfile.ZipFile(path) as archive:
        names = set(archive.namelist())
        if "manifest.json" not in names:
            return ["Capture manifest is missing"]
        manifest = json.loads(archive.read("manifest.json"))
        renderer = manifest.get("renderer", {})
        device = renderer.get("device", {})
        if manifest.get("status") != "complete":
            errors.append("Capture is incomplete")
        if renderer.get("requested") != entry or renderer.get("entry") != entry:
            errors.append("Capture renderer differs")
        if device.get("entry") != entry:
            errors.append("Capture device entry differs")
        if device.get("validation") != "core,sync":
            errors.append("Capture validation differs")
        if "VK_LAYER_KHRONOS_validation" not in device.get("layers", []):
            errors.append("Validation layer is inactive")
        image = manifest.get("image")
        if not image or image not in names:
            errors.append("Capture image is missing")
        else:
            try:
                with Image.open(io.BytesIO(archive.read(image))) as decoded:
                    if not rgb_varies(decoded, manifest.get("watermark")):
                        errors.append("Capture image has no scene")
            except (OSError, ValueError) as error:
                errors.append(str(error))
        for name in names:
            if name.startswith("logs/") and (name.endswith(".log") or name.endswith(".json")):
                text = archive.read(name).decode("utf-8", errors="replace")
                issues = scan_messages(text) if name.endswith("messages.json") else scan_text(text)
                for issue in issues:
                    errors.append(f"Capture validation error: {issue}")
    return sorted(set(errors))


def write_config(folder, source):
    config = folder / "config"
    config.mkdir(exist_ok=True)
    settings = video_settings(source.read_text(encoding="utf-8"))
    (config / "settings.cfg").write_text(settings, encoding="utf-8")
    return config


def video_settings(settings):
    values = [
        "resolution x = 640",
        "resolution y = 480",
        "window mode = 2",
        "vsync mode = 0",
        "framerate limit = 0",
    ]
    keys = {line.split("=", 1)[0].strip() for line in values}
    result = []
    video = False
    found = False
    inserted = False
    for line in settings.splitlines():
        section = re.fullmatch(r"\s*\[([^]]+)\]\s*", line)
        if section:
            if video and not inserted:
                result.extend(values)
                inserted = True
            video = section.group(1).casefold() == "video"
            found = found or video
        if video and "=" in line and line.split("=", 1)[0].strip().casefold() in keys:
            continue
        result.append(line)
    if video and not inserted:
        result.extend(values)
    if not found:
        result.extend(["", "[Video]", *values])
    return "\n".join(result) + "\n"


def clear_results(output):
    for name in ("stdout.log", "stderr.log", "capture.json"):
        (output / name).unlink(missing_ok=True)
    for name in ("config", "capture", "user/screenshots"):
        shutil.rmtree(output / name, ignore_errors=True)


def find_resources(openmw):
    install = openmw.parent.parent
    for relative in ("share/openmw/resources", "share/games/openmw/resources"):
        resources = install / relative
        if (resources / "vfs").is_dir():
            return resources
    raise FileNotFoundError("Installed resources are missing")


def hub_command(openmw, entry, config, user, resources, suite, data=(), content=()):
    """A new game in The Hub with extra data and content."""
    return [
        str(openmw), f"--renderer={entry}", "--skip-menu", "--new-game", "--start=TheHub",
        "--replace=config", "--replace=data", "--replace=content", f"--config={config}",
        f"--user-data={user}", f"--resources={resources}", f"--data={resources / 'vfs-mw'}",
        f"--data={suite / 'game_template' / 'data'}", f"--data={suite / 'the_hub' / 'data'}",
        *(f"--data={path}" for path in data), "--content=template.omwgame", "--content=the_hub.omwaddon",
        *(f"--content={name}" for name in content), "--no-sound", "--no-grab",
    ]


def helper_env(preload, icd=None, headless=False):
    """The environment that preloads a CI helper library."""
    env = dict(os.environ, LD_PRELOAD=str(preload), OPENMW_DISABLE_CRASH_CATCHER="1")
    if icd:
        env["VK_DRIVER_FILES"] = str(icd.resolve())
    if headless:
        env["SDL_VIDEODRIVER"] = "dummy"
    return env


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--openmw", required=True, type=Path)
    parser.add_argument("--example-suite", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--entry", default="vulkan 1.3")
    parser.add_argument("--icd", type=Path)
    parser.add_argument("--resources", type=Path)
    parser.add_argument("--timeout", default=600, type=int)
    parser.add_argument("--cache", type=Path)
    args = parser.parse_args()

    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    clear_results(args.output)
    suite = args.example_suite.resolve()
    resources = (args.resources or find_resources(args.openmw.resolve())).resolve()
    icd = (args.icd or vulkan_ci.lavapipe()).resolve()
    cache = (args.cache or Path(tempfile.gettempdir()) / "openmw-vulkan-capture-cache") / args.entry.replace(
        " ", "-"
    )
    cache.mkdir(parents=True, exist_ok=True)
    config = write_config(args.output, suite / "settings.cfg")
    user = args.output / "user"
    capture = args.output / "capture"
    user.mkdir(exist_ok=True)
    capture.mkdir(exist_ok=True)
    vulkan = Path(__file__).resolve().parent / "vulkan"
    command = hub_command(
        args.openmw.resolve(), args.entry, config, user, resources, suite, [vulkan], ["preparation.omwscripts"]
    )
    command[2:2] = ["--vulkan-validation=core,sync", "--headless"]
    command += [f"--capture-dir={capture}", "--capture-quality=user", "--snapshot-at-frame=480", "--exit-after-capture"]
    env = vulkan_ci.clean_env()
    env.update(
        {
            "OPENMW_STRICT_COMPILES": "1",
            "VK_DRIVER_FILES": str(icd),
            "SDL_AUDIODRIVER": "dummy",
            "SDL_VIDEODRIVER": "dummy",
            "MESA_SHADER_CACHE_DIR": str(cache),
            "XDG_CACHE_HOME": str(cache),
        }
    )
    errors = []
    try:
        code, timed_out = run_game(command, args.output, env, args.timeout)
    except OSError as error:
        code, timed_out = 127, False
        errors.append(f"Capture launch failed: {error}")
    if timed_out:
        errors.append("Capture timed out")
    if code != 0:
        errors.append("Capture process failed")
    captures = list(capture.glob("*.omwcap"))
    if len(captures) != 1:
        errors.append("Capture count differs")
    else:
        try:
            errors.extend(inspect_cap(captures[0], args.entry))
        except (OSError, ValueError, zipfile.BadZipFile, json.JSONDecodeError) as error:
            errors.append(f"Unreadable capture: {error}")
    errors.extend(check_process(args.output))
    errors.extend(check_wireframe(args.output))
    result = {
        "command": command,
        "icd": str(icd),
        "layer_path": None,
        "returncode": code,
        "timed_out": timed_out,
        "captures": [str(path) for path in captures],
        "errors": errors,
    }
    (args.output / "capture.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if errors:
        for error in errors:
            print(error, file=sys.stderr)
        return 1
    print("Vulkan capture passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
