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
from datetime import datetime, timezone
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
    for name in ("tests", "shader-dump", "shards", "diagnostics"):
        shutil.rmtree(output / name, ignore_errors=True)


def read_diagnostic(path, limit=16384):
    """Bounded, read-only process information; an unavailable field is not a test failure."""
    try:
        with path.open("r", encoding="utf-8", errors="replace") as source:
            return {"text": source.read(limit)}
    except OSError as error:
        return {"unavailable": str(error)}


def diagnostic_snapshot(job, started, event, proc_root=Path("/proc")):
    process = job["process"]
    snapshot = {
        "event": event,
        "observed_utc": datetime.now(timezone.utc).isoformat(),
        "elapsed_seconds": round(time.monotonic() - started, 3),
        "pid": process.pid,
        "suite": job["name"],
        "shard": job["index"],
        "returncode": process.returncode,
        "note": "Diagnostic observation only; native results and timeout policy are unchanged.",
    }
    try:
        with job["log"].open("rb") as source:
            source.seek(0, 2)
            size = source.tell()
            source.seek(max(0, size - 65536))
            tail = source.read(65536).decode("utf-8", errors="replace")
        markers = re.findall(r"^\[ RUN      \] (\S+)", tail, re.MULTILINE)
        if markers:
            job["diagnostic_testcase"] = markers[-1]
        snapshot.update(log_bytes=size, latest_observed_testcase=job.get("diagnostic_testcase"))
        if event == "timeout":
            snapshot["log_tail"] = tail.splitlines()[-100:]
    except OSError as error:
        snapshot["log_unavailable"] = str(error)
    proc = proc_root / str(process.pid)
    snapshot["process"] = {name: read_diagnostic(proc / name) for name in ("status", "stat", "wchan")}
    if event == "timeout":
        try:
            tasks = sorted((proc / "task").iterdir(), key=lambda path: int(path.name))
            snapshot["thread_count"] = len(tasks)
            snapshot["threads_truncated"] = len(tasks) > 512
            snapshot["threads"] = [
                {"tid": int(task.name), **{name: read_diagnostic(task / name) for name in ("comm", "stat", "wchan", "stack")}}
                for task in tasks[:512]
            ]
        except (OSError, ValueError) as error:
            snapshot["threads_unavailable"] = str(error)
    return snapshot


def record_diagnostic(job, output, started, event):
    """Never let optional observation alter process execution or the native verdict."""
    try:
        snapshot = diagnostic_snapshot(job, started, event)
        folder = output / "diagnostics" / f"{job['name']}-{job['index']}"
        folder.mkdir(parents=True, exist_ok=True)
        with (folder / "progress.jsonl").open("a", encoding="utf-8") as target:
            target.write(json.dumps(snapshot) + "\n")
        if event == "timeout":
            (folder / "timeout.json").write_text(json.dumps(snapshot, indent=2) + "\n", encoding="utf-8")
        print(
            f"Native progress {snapshot['observed_utc']}: {job['name']}-{job['index']} "
            f"pid={snapshot['pid']} {event} elapsed={snapshot['elapsed_seconds']}s "
            f"latest={snapshot.get('latest_observed_testcase')}",
            flush=True,
        )
    except Exception as error:
        try:
            print(f"Optional native diagnostic unavailable: {error}", file=sys.stderr, flush=True)
        except Exception:
            pass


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
    next_progress = started
    while waiting:
        late = time.monotonic() > started + timeout
        progress_due = time.monotonic() >= next_progress
        if progress_due:
            next_progress = time.monotonic() + 60
        for job in list(waiting):
            if job["process"].poll() is None and not late:
                if progress_due:
                    record_diagnostic(job, output, started, "running")
                continue
            if job["process"].poll() is None:
                record_diagnostic(job, output, started, "timeout")
                vulkan_ci.stop_group(job["process"])
                job["timed_out"] = True
            else:
                record_diagnostic(job, output, started, "completed")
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
