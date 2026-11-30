#!/usr/bin/env python3

import argparse
import hashlib
import json
import os
from pathlib import Path
import pty
import re
import subprocess
import sys

from run_vulkan_capture import find_resources, helper_env, hub_command, write_config
from vulkan_ci import stop_group


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--openmw", required=True, type=Path)
    parser.add_argument("--example-suite", required=True, type=Path)
    parser.add_argument("--helper", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--resources", type=Path)
    parser.add_argument("--entry", default="vulkan 1.3")
    parser.add_argument("--icd", type=Path)
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--timeout", default=120, type=int)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    executable = args.openmw.resolve()
    suite = args.example_suite.resolve()
    helper = args.helper.resolve(strict=True)
    resources = (args.resources or find_resources(executable)).resolve()
    config = write_config(output, suite / "settings.cfg")
    command = hub_command(executable, args.entry, config, output / "user", resources, suite)
    env = helper_env(helper, args.icd, args.headless)
    if args.headless:
        command.append("--headless")
    master, slave = pty.openpty()
    timed_out = False
    try:
        with (output / "stdout.log").open("w") as stdout, (output / "stderr.log").open("w") as stderr:
            process = subprocess.Popen(command, cwd=executable.parent, env=env, stdin=slave,
                                       stdout=stdout, stderr=stderr, start_new_session=True)
            try:
                process.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                timed_out = True
                stop_group(process)
    finally:
        os.close(slave)
        os.close(master)
    stdout = (output / "stdout.log").read_text(errors="replace")
    stderr = (output / "stderr.log").read_text(errors="replace")
    failures = re.findall(r"Rejected GUI buffer: ([0-9]+) bytes", stderr)
    errors = []
    if len(failures) != 1:
        errors.append("Expected one injected buffer failure")
    else:
        diagnostic = (f"vmaCreateBuffer failed: VK_ERROR_OUT_OF_DEVICE_MEMORY "
                      f"(gui vertices; {failures[0]} bytes)")
        if diagnostic not in stdout:
            errors.append("Allocation error lost its owner or size")
    if process.returncode != 1 or timed_out:
        errors.append("Allocation failure did not exit normally")
    if "Quitting peacefully." not in stdout:
        errors.append("Renderer teardown did not finish")
    if "Fatal error:" not in stdout:
        errors.append("Allocation failure did not reach the error handler")
    result = {
        "command": command, "returncode": process.returncode, "timed_out": timed_out,
        "failed_bytes": failures, "errors": errors,
        "helper_sha256": hashlib.sha256(helper.read_bytes()).hexdigest(),
        "executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "settings_sha256": hashlib.sha256((config / "settings.cfg").read_bytes()).hexdigest(),
        "icd": env.get("VK_DRIVER_FILES"),
    }
    (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return bool(errors)


if __name__ == "__main__":
    sys.exit(main())
