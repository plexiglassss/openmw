#!/usr/bin/env python3

import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path

import check_vulkan_tests
import vulkan_ci


FILTERS = {
    "components": "Spirv*.*:Vulkan*.*",
    "openmw": "MWRenderGpuSceneVk.*:PipelineTableDevice.*",
}


def safe_name(name):
    return re.sub(r"[^A-Za-z0-9_.-]", "_", name)


def split_log(text, folder):
    folder.mkdir(parents=True, exist_ok=True)
    current = None
    parts = {}
    marker = re.compile(r"^\[ RUN      \] (\S+)")
    for line in text.splitlines(keepends=True):
        match = marker.match(line)
        if match:
            current = match.group(1)
            parts.setdefault(current, [])
        if current is not None:
            parts[current].append(line)
        if re.match(r"^\[\s+(?:OK|FAILED|SKIPPED)\s+\]", line):
            current = None
    for name, lines in parts.items():
        (folder / f"{safe_name(name)}.log").write_text("".join(lines), encoding="utf-8")


def clear_results(output):
    for name in ("components.xml", "components.log", "openmw.xml", "openmw.log", "runner.json"):
        (output / name).unlink(missing_ok=True)
    for name in ("tests", "shader-dump", "shards"):
        shutil.rmtree(output / name, ignore_errors=True)


def run_suite(name, binary, output, env, timeout, run_all):
    binary = binary.resolve()
    xml = (output / f"{name}.xml").resolve()
    selected = "*" if run_all else FILTERS[name]
    command = [str(binary), f"--gtest_output=xml:{xml}", f"--gtest_filter={selected}", "--gtest_color=no"]
    try:
        process = subprocess.Popen(
            command,
            cwd=binary.parent,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            start_new_session=True,
        )
    except OSError as error:
        text = f"Runner error: {error}\n"
        (output / f"{name}.log").write_text(text, encoding="utf-8")
        return {"name": name, "command": command, "returncode": 127, "timed_out": False}
    timed_out = False
    try:
        text, _ = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        text = vulkan_ci.stop_group(process)
    log = output / f"{name}.log"
    log.write_text(text, encoding="utf-8")
    split_log(text, output / "tests" / name)
    return {
        "name": name,
        "command": command,
        "returncode": process.returncode,
        "timed_out": timed_out,
    }


def merge_xml(parts, target):
    """One gtest XML from the shards' reports, suites merged by name."""
    root = ET.Element("testsuites", {"name": "AllTests"})
    counts = ("tests", "failures", "disabled", "skipped", "errors")
    suites = {}
    seconds = 0.0
    for part in parts:
        try:
            report = ET.parse(part).getroot()
        except (OSError, ET.ParseError):
            continue
        seconds = max(seconds, float(report.get("time", "0")))
        for key in counts:
            if key in report.attrib:
                root.set(key, str(int(root.get(key, "0")) + int(report.get(key))))
        for suite in report.iter("testsuite"):
            merged = suites.get(suite.get("name"))
            if merged is None:
                merged = suites[suite.get("name")] = ET.SubElement(root, "testsuite", dict(suite.attrib))
            else:
                for key in counts:
                    if key in suite.attrib:
                        merged.set(key, str(int(merged.get(key, "0")) + int(suite.get(key))))
                merged.set("time", f"{float(merged.get('time', '0')) + float(suite.get('time', '0')):.3f}")
            merged.extend(list(suite))
    if suites:
        root.set("time", f"{seconds:.3f}")
        ET.ElementTree(root).write(target, encoding="UTF-8", xml_declaration=True)


def run_sharded(suites, output, env, timeout, run_all, shards, cache):
    """Every shard of every suite at once, each with its own temp, cache and dump folders."""
    folder = output / "shards"
    started = time.monotonic()
    jobs = []
    for name, binary in suites:
        binary = binary.resolve()
        selected = "*" if run_all else FILTERS[name]
        for index in range(shards):
            stem = f"{name}-{index}"
            private = {key: folder / stem / key for key in ("tmp", "dump")}
            for path in private.values():
                path.mkdir(parents=True, exist_ok=True)
            shard_cache = cache / f"{name}-{index}of{shards}"
            shard_cache.mkdir(parents=True, exist_ok=True)
            shard_env = dict(
                env,
                GTEST_TOTAL_SHARDS=str(shards),
                GTEST_SHARD_INDEX=str(index),
                TMPDIR=str(private["tmp"]),
                OPENMW_TEST_SHADER_DUMP_DIR=str(private["dump"]),
                OPENMW_SHADER_DUMP_DIR=str(private["dump"]),
                MESA_SHADER_CACHE_DIR=str(shard_cache),
                XDG_CACHE_HOME=str(shard_cache),
            )
            xml = folder / f"{stem}.xml"
            xml.unlink(missing_ok=True)
            command = [str(binary), f"--gtest_output=xml:{xml}", f"--gtest_filter={selected}", "--gtest_color=no"]
            log = folder / f"{stem}.log"
            job = {"name": name, "index": index, "command": command, "xml": xml, "log": log}
            try:
                with log.open("w", encoding="utf-8") as handle:
                    job["process"] = subprocess.Popen(
                        command,
                        cwd=binary.parent,
                        env=shard_env,
                        stdout=handle,
                        stderr=subprocess.STDOUT,
                        start_new_session=True,
                    )
            except OSError as error:
                log.write_text(f"Runner error: {error}\n", encoding="utf-8")
                job["returncode"] = 127
            jobs.append(job)
    for job in jobs:
        job.update(timed_out=False, seconds=0.0)
    waiting = [job for job in jobs if "process" in job]
    while waiting:
        late = time.monotonic() > started + timeout
        for job in list(waiting):
            if job["process"].poll() is None and not late:
                continue
            if job["process"].poll() is None:
                vulkan_ci.stop_group(job["process"])
                job["timed_out"] = True
            job["returncode"] = job["process"].returncode
            job["seconds"] = round(time.monotonic() - started, 1)
            waiting.remove(job)
        time.sleep(0.5)
    runs = []
    for name, _ in suites:
        mine = [job for job in jobs if job["name"] == name]
        text = "".join(job["log"].read_text(encoding="utf-8", errors="replace") for job in mine)
        (output / f"{name}.log").write_text(text, encoding="utf-8")
        split_log(text, output / "tests" / name)
        merge_xml([job["xml"] for job in mine], output / f"{name}.xml")
        failed = [job["returncode"] for job in mine if job["returncode"] != 0]
        runs.append(
            {
                "name": name,
                "command": mine[0]["command"],
                "returncode": failed[0] if failed else 0,
                "timed_out": any(job["timed_out"] for job in mine),
                "shards": [
                    {key: job[key] for key in ("index", "returncode", "timed_out", "seconds")} for job in mine
                ],
            }
        )
    return runs


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--components", required=True, type=Path)
    parser.add_argument("--openmw", required=True, type=Path)
    parser.add_argument("--shaders", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--entry", default="vulkan 1.3")
    parser.add_argument("--icd", type=Path)
    parser.add_argument("--layer-path", type=Path, help="Explicit non-system validation-layer directory")
    parser.add_argument("--timeout", default=1200, type=int)
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--all", action="store_true")
    parser.add_argument(
        "--shards", default=1, type=int, help="GoogleTest shards per suite, all run at once (default 1: one by one)"
    )
    args = parser.parse_args()
    if args.shards < 1:
        parser.error("Shards must be positive")

    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    clear_results(args.output)
    dump = args.output / "shader-dump"
    icd = (args.icd or vulkan_ci.lavapipe()).resolve()
    cache = (args.cache or Path(tempfile.gettempdir()) / "openmw-vulkan-test-cache") / args.entry.replace(" ", "-")
    dump.mkdir()
    cache.mkdir(parents=True, exist_ok=True)
    env = vulkan_ci.clean_env()
    env.update(
        {
            "VK_DRIVER_FILES": str(icd),
            "OPENMW_TEST_VULKAN_ENTRY": args.entry,
            "OPENMW_TEST_SHADER_DIR": str(args.shaders.resolve()),
            "OPENMW_TEST_SHADER_DUMP_DIR": str(dump),
            "OPENMW_SHADER_DUMP_DIR": str(dump.resolve()),
            "MESA_SHADER_CACHE_DIR": str(cache),
            "XDG_CACHE_HOME": str(cache),
            "LP_NUM_THREADS": "2",
        }
    )
    if args.layer_path:
        env["VK_LAYER_PATH"] = str(args.layer_path.resolve())
    if args.shards > 1:
        suites = [("components", args.components), ("openmw", args.openmw)]
        runs = run_sharded(suites, args.output, env, args.timeout, args.all, args.shards, cache)
    else:
        runs = [
            run_suite("components", args.components.resolve(), args.output, env, args.timeout, args.all),
            run_suite("openmw", args.openmw.resolve(), args.output, env, args.timeout, args.all),
        ]
    result = {
        "entry": args.entry,
        "icd": str(icd),
        "layer_path": str(args.layer_path.resolve()) if args.layer_path else None,
        "runs": runs,
    }
    (args.output / "runner.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    try:
        errors = check_vulkan_tests.check_folder(args.output)
    except ValueError as error:
        errors = [str(error)]
    if errors:
        for error in errors:
            print(error, file=sys.stderr)
        return 1
    print("Vulkan test suites passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
