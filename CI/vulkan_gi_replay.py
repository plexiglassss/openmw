#!/usr/bin/env python3
"""Pinned native-binary investigation. This never produces release acceptance."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import signal
import stat
import subprocess
import sys
import time
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from datetime import datetime, timezone

import vulkan_gi_diagnostic as common

REPOSITORY = "plexiglassss/openmw"
PRODUCER = "41d9d0b9c5b6e0a4af5da4fa471edeb8c99737b3"
RUN = 46661765320
JOB = 142692946579
ARTIFACT = 15500423830
ARCHIVE_SHA = "cd3bc958dbb08dcd4646420289a982ff6b5cebdbca206978fa68a21a44f0ed6c"
ARCHIVE_BYTES = 260744469
ENGINE_SHA = "ad99f4db5c9f2af1ca731efabad339a148929695e149962cfa2b43acc4693dda"
DRIVER_SHA = "ec41f0378b345db10df6b47898b1491d22ab84ad24b76e11ea07c0606063cec4"
TIMEOUT = 240
STALL = 120
require, sha, save = common.require, common.sha, common.save
DEBUG_GROUNDING = {
    "archive_url": "https://archive.mesa3d.org/mesa-26.3.1.tar.xz",
    "archive_sha256": "4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961",
    "source_files": {
        "src/gallium/auxiliary/gallivm/lp_bld_init_common.c": "bf8e90be50a2be3bff15709d1fa966d49184c1f00e25cd8b67446a4a48d8cc33",
        "src/gallium/auxiliary/gallivm/lp_bld_init.c": "9667d12f48348c963b2410fa2b5d9395d2dc455ff63171a6d3955817f0b9a937",
        "src/gallium/auxiliary/gallivm/lp_bld_debug.cpp": "01b68dff2a3e483baa97031d6b74f835ed81d711e98421032c0b7365c746a286",
        "src/util/u_cpu_detect.c": "3c8a9d2e204262297af667b2813e2de2bb9a74a11de28c59f91c8973b1790f9b",
    },
    "semantics": "ir/asm flags are available outside MESA_DEBUG; MCJIT IR and assembly use os_log_message. GALLIUM_DUMP_CPU prints actual Mesa capabilities after detection/overrides without changing them.",
    "limitations": "Release debug_printf suppresses llc-mattr/mcpu lines; no reliance on GALLIVM_LLC_OPTIONS or dumpbc. IR/assembly output and CPU values must be observed, not inferred from flags.",
    "binary_grounding": "Exact retained driver imports LLVMLinkInMCJIT, LLVMPrintValueToString and LLVMCreateDisasm; its SHA is pinned separately.",
}


class SafeRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, url):
        require(urllib.parse.urlsplit(url).scheme == "https", "Non-HTTPS artifact redirect")
        result = super().redirect_request(request, fp, code, message, headers, url)
        if result and urllib.parse.urlsplit(request.full_url).netloc != urllib.parse.urlsplit(url).netloc:
            result.remove_header("Authorization")
        return result


class GitHub:
    def __init__(self):
        self.token = os.environ.get("GH_TOKEN")
        require(self.token, "Authenticated artifact lookup is required")
        self.opener = urllib.request.build_opener(SafeRedirect())

    def open(self, path):
        require(path.startswith("/repos/" + REPOSITORY + "/actions/"), "Unexpected API path")
        request = urllib.request.Request("https://api.github.com" + path, headers={
            "Authorization": "Bearer " + self.token, "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28", "User-Agent": "OpenMW-diagnostic-replay"})
        return self.opener.open(request, timeout=60)

    def get(self, path):
        with self.open(path) as response:
            return json.load(response)


def authenticate(api):
    prefix = "/repos/" + REPOSITORY + "/actions/"
    run = api.get(prefix + "runs/" + str(RUN))
    job = api.get(prefix + "jobs/" + str(JOB))
    artifact = api.get(prefix + "artifacts/" + str(ARTIFACT))
    require(run["id"] == RUN and run["head_sha"] == PRODUCER and run["run_attempt"] == 1
        and run["path"] == ".github/workflows/vulkan-gi-diagnostic.yml"
        and run["repository"]["full_name"] == run["head_repository"]["full_name"] == REPOSITORY,
        "Wrong producer run/source/attempt")
    require(job["id"] == JOB and job["run_id"] == RUN and job["head_sha"] == PRODUCER
        and job["name"] == "DiagnosticOnly" and job.get("run_attempt", 1) == 1, "Wrong producer job")
    needed = {"Reject production drift and run observer controls", "Bind CPU and exact compiler and software graphics stack",
        "Build pristine native executables", "Preserve pristine executables and link the single copied trace TU",
        "Retain the exact dynamic runtime closure", "Upload diagnostic replay inputs before native execution"}
    steps = {step["name"]: step for step in job["steps"]}
    require(all(name in steps and steps[name]["conclusion"] == "success" for name in needed),
        "Producer build/input stages did not succeed")
    # A failed/pending diagnostic workload is deliberately NOT converted to acceptance.
    arun = artifact["workflow_run"]
    require(artifact["id"] == ARTIFACT and artifact["name"] == "UNVERIFIED-gi-diagnostic-inputs-" + PRODUCER
        and artifact["digest"] == "sha256:" + ARCHIVE_SHA and artifact["size_in_bytes"] == ARCHIVE_BYTES
        and artifact["expired"] is False and arun["id"] == RUN and arun["head_sha"] == PRODUCER
        and arun["repository_id"] == run["repository"]["id"]
        and arun["head_repository_id"] == run["head_repository"]["id"], "Wrong artifact provenance")
    return {"scope": "PINNED_DIAGNOSTIC_INPUTS_ONLY_NOT_PRIOR_TEST_ACCEPTANCE", "run": run,
        "job": job, "artifact": artifact}


def unpack(archive, destination):
    import zipfile
    members, seen = {}, set()
    with zipfile.ZipFile(archive) as source:
        require(sum(x.file_size for x in source.infolist()) <= 4 * 1024 ** 3, "Oversized input archive")
        for entry in source.infolist():
            path = PurePosixPath(entry.filename)
            mode = entry.external_attr >> 16
            require(not path.is_absolute() and path.parts and "\\" not in entry.filename
                and all(p not in (".", "..") and ":" not in p for p in path.parts)
                and entry.filename.rstrip("/") == "/".join(path.parts), "Unsafe archive member")
            require(entry.filename.rstrip("/").casefold() not in seen, "Duplicate archive member")
            seen.add(entry.filename.rstrip("/").casefold())
            require(not stat.S_ISLNK(mode) and (not stat.S_IFMT(mode) or stat.S_ISREG(mode) or stat.S_ISDIR(mode)),
                "Linked/special archive member")
            if entry.is_dir():
                continue
            target = destination.joinpath(*path.parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            with source.open(entry) as stream, target.open("xb") as output:
                shutil.copyfileobj(stream, output, length=1024 * 1024)
            members[entry.filename] = sha(target)
    return members


def files(path):
    return {str(p.relative_to(path)): sha(p) for p in path.rglob("*") if p.is_file()}


def producer_source():
    return {"compiled_commit": common.SOURCE, "compiled_tree": common.TREE, "workflow_commit": PRODUCER,
        "run_id": str(RUN), "run_attempt": "1", "repository": REPOSITORY}


def prepare(args):
    current = common.source_identity(args.source)
    require(os.environ.get("GITHUB_REPOSITORY") == REPOSITORY, "Wrong replay repository")
    args.output.mkdir(parents=True, exist_ok=False)
    api = GitHub()
    provenance = authenticate(api)
    save(args.output / "producer-api.json", provenance)
    archive = args.output / "input-artifact.zip"
    with api.open("/repos/" + REPOSITORY + "/actions/artifacts/" + str(ARTIFACT) + "/zip") as stream, archive.open("xb") as output:
        shutil.copyfileobj(stream, output, length=1024 * 1024)
    require(archive.stat().st_size == ARCHIVE_BYTES and sha(archive) == ARCHIVE_SHA, "Archive digest/size mismatch")
    members = unpack(archive, args.output / "authenticated-inputs")
    original = args.output / "authenticated-inputs/evidence/inputs"
    binding = json.loads((original / "input-binding.json").read_text())
    require(binding["source"] == producer_source() and sha(original / "openmw-tests") == ENGINE_SHA
        == binding["unmodified_binaries"]["openmw-tests"], "Pristine engine/source binding differs")
    require(files(original / "shaders") == files(args.source / "files/shaders"), "a3 shader input differs")
    runtime = json.loads((original / "runtime-binding.json").read_text())
    for entry in runtime["libraries"].values():
        require(sha(original / entry["file"]) == entry["sha256"], "Runtime library differs")
    copied = args.output / "replay-inputs"
    shutil.copytree(original, copied)
    for path in (copied / "openmw-tests", copied / "runtime-libs/ld-linux-x86-64.so.2"):
        path.chmod(0o755)
    require(sha(copied / "runtime-libs/libvulkan_lvp.so") == DRIVER_SHA, "Wrong debug-option driver")
    icd = json.loads((copied / "original-lvp-icd.json").read_text())
    icd["ICD"]["library_path"] = str(copied / "runtime-libs/libvulkan_lvp.so")
    save(copied / "icd/lvp.json", icd)
    layer = json.loads((copied / "original-validation-layer.json").read_text())
    layer["layer"]["library_path"] = str(copied / "runtime-libs/libVkLayer_khronos_validation.so")
    save(copied / "layers/validation.json", layer)
    context = args.output / "context"
    (context).mkdir()
    (context / "cpuinfo.txt").write_text(Path("/proc/cpuinfo").read_text())
    commands = {name: common.record_command(command, context / (name + ".txt")) for name, command in {
        "lscpu": ["lscpu"], "kernel": ["uname", "-a"], "gdb": ["gdb", "--version"]}.items()}
    require(len(os.sched_getaffinity(0)) == 4, "Replay requires four hosted logical CPUs")
    save(context / "context.json", {"current_replay": current, "producer": producer_source(),
        "scope": "DIAGNOSTIC_REPLAY_ON_CURRENT_HOST_NOT_ORIGINAL_RUN_ACCEPTANCE",
        "affinity": sorted(os.sched_getaffinity(0)), "commands": commands})
    save(context / "debug-option-grounding.json", DEBUG_GROUNDING)
    save(args.output / "prepared.json", {"scope": "DIAGNOSTIC_ONLY_NOT_RELEASE_ACCEPTANCE",
        "current_replay": current, "producer": producer_source(), "archive_sha256": ARCHIVE_SHA,
        "artifact_id": ARTIFACT, "members": members, "copied_input_hashes": files(copied)})


def environment(inputs, folder, mode):
    prefixes = ("VK_", "MESA_", "GALLIVM_", "GALLIUM_", "LP_", "LLVM_", "GTEST_", "OPENMW_TEST_", "OPENMW_SHADER_")
    env = {k: v for k, v in os.environ.items() if not k.startswith(prefixes) and k not in ("LD_PRELOAD", "LD_LIBRARY_PATH", "GH_TOKEN", "GITHUB_TOKEN")}
    env.update({"LD_LIBRARY_PATH": str(inputs / "runtime-libs"), "VK_DRIVER_FILES": str(inputs / "icd/lvp.json"),
        "VK_LAYER_PATH": str(inputs / "layers"), "OPENMW_TEST_VULKAN_ENTRY": "vulkan 1.3",
        "OPENMW_TEST_SHADER_DIR": str(inputs / "shaders"), "OPENMW_TEST_SHADER_DUMP_DIR": str(folder / "shader-dump"),
        "OPENMW_SHADER_DUMP_DIR": str(folder / "shader-dump"), "MESA_SHADER_CACHE_DIR": str(folder / "cache"),
        "XDG_CACHE_HOME": str(folder / "cache"), "TMPDIR": str(folder / "tmp"), "LP_NUM_THREADS": "2",
        "GALLIUM_DUMP_CPU": "1", "LIBGL_ALWAYS_SOFTWARE": "1", "SDL_VIDEODRIVER": "x11",
        "OPENMW_TEST_FRAME_WINDOW": "1", "OPENMW_TEST_SWAPCHAIN_WINDOW": "1"})
    require(mode in ("baseline", "ir-asm"), "Unknown replay mode")
    if mode == "ir-asm":
        env["GALLIVM_DEBUG"] = "ir,asm"
    return env


def native_command(inputs, folder):
    return [str(inputs / "runtime-libs/ld-linux-x86-64.so.2"), "--library-path", str(inputs / "runtime-libs"),
        str(inputs / "openmw-tests"), "--gtest_filter=" + common.TARGET,
        "--gtest_output=xml:" + str(folder / "native.xml"), "--gtest_color=no"]


def owned(pid, parent, command):
    proc = Path("/proc") / str(pid)
    status = (proc / "status").read_text()
    require(int(re.search(r"^PPid:\s*(\d+)", status, re.M)[1]) == parent, "Unowned target process")
    require((proc / "exe").resolve() == Path(command[0]).resolve(), "Wrong retained loader executable")
    actual = (proc / "cmdline").read_bytes().rstrip(b"\0").split(b"\0")
    require(actual == [os.fsencode(x) for x in command], "Native command identity changed")
    return status


def mapped(pid, folder, expected, previous=None):
    text = (Path("/proc") / str(pid) / "maps").read_text()
    (folder / "maps.txt").write_text(text)
    result = {}
    for row in text.splitlines():
        fields = row.split(maxsplit=5)
        if len(fields) != 6 or not fields[5].startswith("/"):
            continue
        path = fields[5]
        if path in result:
            continue
        if previous and path in previous:
            result[path] = previous[path]
            continue
        try:
            value = sha(path)
            result[path] = {"sha256": value, "retained_runtime_match": expected.get(Path(path).name) == value}
        except OSError as error:
            result[path] = {"unavailable": str(error)}
    save(folder / "mapped-files.json", result)
    return result


def capture(pid, command, folder):
    episode = {"scope": "BOUNDED_REGISTERS_PC_AND_STACKS_ONLY_NO_MEMORY_DUMPS", "pid": pid, "snapshots": []}
    folder.mkdir()
    for index in range(2):
        target = folder / str(index)
        target.mkdir()
        try:
            (target / "status-before.txt").write_text(owned(pid, os.getpid(), command))
        except (OSError, ValueError, TypeError) as error:
            episode["target_unavailable"] = str(error)
            break
        script = Path(__file__).with_name("vulkan_gi_replay_gdb.py").resolve()
        observer = ["sudo", "-n", "timeout", "--signal=TERM", "--kill-after=2s", "20s", "gdb", "--nx", "--batch",
            "-iex", "set auto-load off", "-iex", "set debuginfod enabled off", "-ex", "set pagination off",
            "-ex", "set confirm off", "-p", str(pid), "-ex", "python DIAGNOSTIC_OUTPUT = " + repr(str(target)),
            "-x", str(script), "-ex", "detach"]
        started = time.monotonic()
        with (target / "gdb.log").open("w") as out:
            process = subprocess.Popen(observer, stdout=out, stderr=subprocess.STDOUT, start_new_session=True)
            outer_timeout, unreaped = False, False
            try:
                process.wait(timeout=24)
            except subprocess.TimeoutExpired:
                outer_timeout = True
                for sig in (signal.SIGTERM, signal.SIGKILL):
                    try:
                        os.killpg(process.pid, sig)  # Outer monitor only; root timeout owns root GDB.
                    except (ProcessLookupError, PermissionError):
                        pass
                    try:
                        process.wait(timeout=2)
                        break
                    except subprocess.TimeoutExpired:
                        unreaped = sig == signal.SIGKILL
        try:
            status = owned(pid, os.getpid(), command)
            (target / "native-status-after.txt").write_text(status)
            tracer = int(re.search(r"^TracerPid:\s*(\d+)", status, re.M)[1])
            state = re.search(r"^State:\s*(.+)", status, re.M)[1]
            after = {"tracer_pid": tracer, "state": state, "detachment_observed": tracer == 0,
                "observer_compromised": tracer != 0 or state.startswith(("T", "t"))}
        except (OSError, ValueError, TypeError) as error:
            after = {"unavailable": str(error), "observer_compromised": None}
        try:
            details = json.loads((target / "capture.json").read_text())
            worker_registers = [row for row in details["threads"] if (row.get("name") or "").startswith("llvmpipe-")]
            capture_complete = not details["errors"] and all(not row.get("error") for row in details["threads"]) \
                and bool(worker_registers) and all(row.get("simd_register_names") for row in worker_registers)
        except (OSError, ValueError, KeyError, TypeError):
            capture_complete = False
        episode["snapshots"].append({"command": observer, "returncode": process.returncode,
            "seconds": time.monotonic() - started, "outer_wait_timed_out": outer_timeout,
            "privileged_timeout_status": 124 if process.returncode == 124 else None,
            "kill_status": process.returncode if process.returncode in (137, -signal.SIGKILL) else None,
            "outer_monitor_unreaped_after_kill": unreaped, "native_status_after": after,
            "register_capture_complete": capture_complete})
        save(folder / "episode.json", episode)
        if process.returncode != 0 or outer_timeout or after["observer_compromised"] is not False or not capture_complete:
            break
        if index == 0:
            time.sleep(3)
    save(folder / "episode.json", episode)
    return episode


def stop(process):
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(process.pid, sig)
        except ProcessLookupError:
            pass
        try:
            process.wait(timeout=2)
            return False
        except subprocess.TimeoutExpired:
            pass
    return True


def xml_result(path):
    try:
        root = ET.parse(path).getroot()
        cases = list(root.iter("testcase"))
        require(len(cases) == 1 and cases[0].get("classname") + "." + cases[0].get("name") == common.TARGET,
            "Expected exactly the requested native case")
        case = cases[0]
        passed = case.get("status") == "run" and case.get("result") == "completed" \
            and not list(case.iter("failure")) and not list(case.iter("error")) and not list(case.iter("skipped"))
        return {"present": True, "passed": passed, "sha256": sha(path), "attributes": dict(case.attrib)}
    except (OSError, ET.ParseError, ValueError, TypeError) as error:
        return {"present": path.exists(), "passed": False, "error": str(error)}


def run(args):
    prepared = json.loads((args.output / "prepared.json").read_text())
    require(prepared["current_replay"] == common.source_identity(args.source), "Replay source/run identity changed")
    inputs = args.output / "replay-inputs"
    require(files(inputs) == prepared["copied_input_hashes"], "Prepared input bytes changed")
    folder = args.output / args.mode
    folder.mkdir()
    for name in ("cache", "shader-dump", "tmp"):
        (folder / name).mkdir()
    env = environment(inputs, folder, args.mode)
    command = native_command(inputs, folder)
    runtime = json.loads((inputs / "runtime-binding.json").read_text())
    expected = {Path(entry["file"]).name: entry["sha256"] for entry in runtime["libraries"].values()}
    receipt = {"scope": "ONE_CASE_DIAGNOSTIC_NOT_RELEASE_ACCEPTANCE", "mode": args.mode,
        "current_replay": prepared["current_replay"], "producer": prepared["producer"],
        "command": command, "timeout_seconds": TIMEOUT, "stall_seconds": STALL,
        "engine_sha256": sha(inputs / "openmw-tests"), "observer_errors": [], "capture": None,
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "host_context_sha256": sha(args.output / "context/context.json"),
        "scope_limits": "One case, one process, current recorded host. A pass does not exclude prefix/concurrency/host-dependent failure and is not a full-suite result.",
        "environment": {k: v for k, v in env.items() if k.startswith(("VK_", "MESA_", "GALLIVM_", "GALLIUM_", "LP_", "OPENMW_")) or k in ("LD_LIBRARY_PATH", "TMPDIR", "XDG_CACHE_HOME", "SDL_VIDEODRIVER")}}
    save(folder / "result.json", receipt)
    started = time.monotonic()
    log = folder / "native.log"
    with log.open("w") as handle:
        process = subprocess.Popen(command, cwd=inputs, env=env, stdout=handle, stderr=subprocess.STDOUT, start_new_session=True)
        receipt["pid"] = process.pid
        changed, previous, captured, libraries, next_mapping = started, -1, False, {}, started
        critical = {"libvulkan_lvp.so", "libLLVM.so.21.1", "libvulkan.so.1", "libVkLayer_khronos_validation.so", "libc.so.6", "ld-linux-x86-64.so.2"}
        while process.poll() is None and time.monotonic() - started < TIMEOUT:
            now = time.monotonic()
            size = log.stat().st_size
            if size != previous:
                previous, changed = size, now
            if now >= next_mapping:
                try:
                    libraries.update(mapped(process.pid, folder, expected, libraries))
                except OSError as error:
                    receipt["observer_errors"].append(str(error))
                next_mapping = now + 5
            # Two 24+2+2-second observer bounds plus a 3-second gap fit before the native deadline.
            if not captured and now - changed >= STALL and now - started <= TIMEOUT - 65:
                captured = True
                receipt["capture_trigger"] = {"elapsed_seconds": now - started, "idle_seconds": now - changed, "log_bytes": size}
                try:
                    owned(process.pid, os.getpid(), command)
                    libraries.update(mapped(process.pid, folder, expected))
                    receipt["capture"] = capture(process.pid, command, folder / "gdb")
                except Exception as error:
                    receipt["observer_errors"].append(type(error).__name__ + ": " + str(error))
                save(folder / "result.json", receipt)
            time.sleep(0.2)
        timed_out = process.poll() is None
        unreaped = stop(process) if timed_out else False
    receipt.update(returncode=process.returncode, timed_out=timed_out, native_unreaped=unreaped,
        seconds=time.monotonic() - started, xml=xml_result(folder / "native.xml"), log_sha256=sha(log))
    matches = {Path(p).name for p, value in libraries.items() if value.get("retained_runtime_match") is True}
    receipt["critical_mapped_runtime_matches"] = sorted(critical & matches)
    receipt["critical_mapped_runtime_missing"] = sorted(critical - matches)
    receipt["unexpected_mapped_libraries"] = sorted(p for p, value in libraries.items()
        if ".so" in Path(p).name and value.get("retained_runtime_match") is not True)
    save(folder / "mapped-files-union.json", libraries)
    receipt["mapped_files_sha256"] = sha(folder / "mapped-files-union.json")
    receipt["mapping_scope"] = "Union of sampled live mappings; exact hashes of observed files, not a claim to observe every transient mapping."
    receipt["inputs_unchanged"] = files(inputs) == prepared["copied_input_hashes"]
    receipt["native_passed"] = process.returncode == 0 and not timed_out and receipt["xml"]["passed"]
    receipt["observer_complete"] = not receipt["observer_errors"] and (not captured or bool(receipt["capture"])
        and bool(receipt["capture"].get("snapshots")) and all(
            s["returncode"] == 0 and not s["outer_wait_timed_out"] and s["register_capture_complete"]
            and s["native_status_after"].get("observer_compromised") is False
            for s in receipt["capture"]["snapshots"]))
    receipt["diagnostic_binding_complete"] = not (critical - matches) and receipt["inputs_unchanged"] \
        and not receipt["unexpected_mapped_libraries"]
    text = log.read_text(errors="replace")
    receipt["debug_output_observed"] = {"llvm_ir_definitions": len(re.findall(r"^define\s", text, re.M)),
        "assembly_instruction_lines": len(re.findall(r"^\s*[0-9a-f]+:\s+\w", text, re.M)),
        "mesa_cpu_caps": dict(re.findall(r"^util_cpu_caps\.(\w+) = (\d+)", text, re.M))}
    receipt["finished_utc"] = datetime.now(timezone.utc).isoformat()
    save(folder / "result.json", receipt)
    return 0 if receipt["native_passed"] and receipt["diagnostic_binding_complete"] and receipt["observer_complete"] else 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("prepare", "run"))
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--mode", choices=("baseline", "ir-asm"), default="baseline")
    args = parser.parse_args()
    args.source, args.output = args.source.resolve(), args.output.resolve()
    return prepare(args) if args.action == "prepare" else run(args)


if __name__ == "__main__":
    sys.exit(main())
