#!/usr/bin/env python3
"""Isolated investigation only. Never produces release-acceptance evidence."""
import argparse
import ctypes
import hashlib
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
import traceback
from datetime import datetime, timezone
from pathlib import Path

SOURCE = "a3c0354b1439ebbaac6920fba9e962b129e0e54a"
TREE = "f61357b8e99e09b9e906c5243f2af3722526aa3f"
TARGET = "MWRenderGpuSceneVk.keeps_the_floor_bounce_off_blended_glass"
FIXTURE = "apps/openmw_tests/mwrender/testgpuscenevklocalshadows.cpp"
TRACE_SHA = "87ba61b1baee21fc5f052ee4e7e04648588e07df95e8bc6d0162c8fd174f48d1"
GDB_SECONDS = 20
GDB_KILL_SECONDS = 2
GDB_OBSERVE_SECONDS = GDB_SECONDS + GDB_KILL_SECONDS + 2
PACKAGES = {"mesa-vulkan-drivers": "26.3.1~kisak3~n", "libllvm21": "1:21.1.8-6ubuntu1~kisak1~n",
    "libvulkan1": "1.3.275.0-1build1", "vulkan-validationlayers": "1.4.313.0~rc2-1lunarg24.04-1"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def save(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def git(source, *args):
    return subprocess.check_output(["git", *args], cwd=source, text=True).strip()


def source_identity(source):
    require(git(source, "rev-parse", "HEAD") == SOURCE, "Wrong diagnostic build source")
    require(git(source, "rev-parse", "HEAD^{tree}") == TREE, "Wrong diagnostic source tree")
    require(not git(source, "status", "--porcelain", "--untracked-files=no"), "Tracked source changed")
    return {"compiled_commit": SOURCE, "compiled_tree": TREE,
        "workflow_commit": os.environ.get("GITHUB_SHA"), "run_id": os.environ.get("GITHUB_RUN_ID"),
        "run_attempt": os.environ.get("GITHUB_RUN_ATTEMPT"), "repository": os.environ.get("GITHUB_REPOSITORY")}


def record_command(command, path, timeout=60, cwd=None):
    path.parent.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    try:
        result = subprocess.run(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        data, code, timed_out = result.stdout, result.returncode, False
    except subprocess.TimeoutExpired as error:
        data, code, timed_out = error.stdout or b"", None, True
    except OSError as error:
        data, code, timed_out = str(error).encode(), None, False
    path.write_bytes(data)
    return {"command": command, "returncode": code, "timed_out": timed_out,
        "seconds": round(time.monotonic() - start, 3), "log_sha256": sha(path)}


def context(args):
    out = args.output / "context"
    out.mkdir(parents=True, exist_ok=True)
    receipt = {"scope": "DIAGNOSTIC_ONLY_NOT_RELEASE_ACCEPTANCE", "source": source_identity(args.source), "commands": {}}
    (out / "cpuinfo.txt").write_text(Path("/proc/cpuinfo").read_text())
    receipt["affinity"] = sorted(os.sched_getaffinity(0))
    commands = {"lscpu": ["lscpu"], "kernel": ["uname", "-a"], "compiler": ["c++", "--version"],
        "compiler-target": ["c++", "-dumpmachine"], "linker": ["ld", "--version"], "gdb": ["gdb", "--version"],
        "packages": ["dpkg-query", "-W", "-f=${Package}\t${Version}\n", *PACKAGES],
        "all-packages": ["dpkg-query", "-W"]}
    for name, command in commands.items():
        receipt["commands"][name] = record_command(command, out / (name + ".txt"))
    save(out / "context.json", receipt)
    require(len(receipt["affinity"]) == 4, "Diagnostic requires the original four-CPU affinity")
    require("13.3.0-6ubuntu2~24.04.1" in (out / "compiler.txt").read_text(), "Compiler differs from failed a3 run")
    packages = dict(line.split("\t", 1) for line in (out / "packages.txt").read_text().splitlines())
    require(packages == PACKAGES, "Driver/LLVM/loader/validation package versions differ")
    llvm = ctypes.CDLL("/usr/lib/x86_64-linux-gnu/libLLVM.so.21.1")
    llvm.LLVMDisposeMessage.argtypes = [ctypes.c_void_p]
    llvm.LLVMDisposeMessage.restype = None
    target = {}
    for name in ("LLVMGetHostCPUName", "LLVMGetHostCPUFeatures", "LLVMGetDefaultTargetTriple"):
        function = getattr(llvm, name)
        function.restype = ctypes.c_void_p
        function.argtypes = []
        value = function()
        require(bool(value), "LLVM returned no target information")
        target[name] = ctypes.string_at(value).decode()
        llvm.LLVMDisposeMessage(value)
    save(out / "llvm-host-target.json", target)


def replace_link(command, original_object, replacement, executable):
    args = shlex.split(command)
    if args[:2] == [":", "&&"]:
        args = args[2:]
    if args[-2:] == ["&&", ":"]:
        args = args[:-2]
    require(not any(word in ("&&", "||", ";", "|") for word in args), "Unexpected shell operation in link command")
    require(args.count(original_object) == 1, "Expected exactly one original fixture object")
    require(args.count("-o") == 1, "Unexpected link output")
    args[args.index(original_object)] = str(replacement)
    args[args.index("-o") + 1] = str(executable)
    return [word for word in args if not word.startswith("-Wl,--dependency-file=")]


def build_trace(args):
    source = source_identity(args.source)
    replay = args.output / "inputs"
    replay.mkdir(parents=True, exist_ok=True)
    original_hashes = {}
    for name in ("openmw-tests", "components-tests"):
        original_hashes[name] = sha(args.build / name)
        shutil.copy2(args.build / name, replay / name)
    save(replay / "input-binding.json", {"scope": "UNVERIFIED_DIAGNOSTIC_REPLAY_INPUTS", "source": source,
        "state": "TRACE_NOT_YET_BUILT", "unmodified_binaries": original_hashes})
    trace = args.output / "trace"
    subprocess.run([sys.executable, str(Path(__file__).with_name("prepare_vulkan_gi_trace.py")),
        "--source", str(args.source / FIXTURE), "--output", str(trace)], check=True)
    copied = trace / "testgpuscenevklocalshadows-gi-trace.cpp"
    require(sha(copied) == TRACE_SHA, "Trace generator output differs from reviewed source")
    entries = json.loads((args.build / "compile_commands.json").read_text())
    entry = next(row for row in entries if Path(row["file"]).resolve() == (args.source / FIXTURE).resolve())
    compile_args = entry.get("arguments") or shlex.split(entry["command"])
    require("-O3" in compile_args and "-DNDEBUG" in compile_args, "Trace must retain Release/O3")
    require(not any(re.fullmatch(r"-O(?:0|1|2|g|s|z)", word) for word in compile_args), "Unexpected optimization override")
    original_object = compile_args[compile_args.index("-o") + 1]
    output_object = trace / "fixture.o"
    compile_args[compile_args.index("-o") + 1] = str(output_object)
    compile_args[compile_args.index(entry["file"])] = str(copied)
    for option in ("-MF", "-MT", "-MQ"):
        if option in compile_args:
            position = compile_args.index(option)
            del compile_args[position:position + 2]
    compile_args.extend(["-iquote", str((args.source / FIXTURE).parent), "-g1", "-MMD",
        "-MF", str(trace / "fixture.d"), "-MT", str(output_object)])
    commands = subprocess.check_output(["ninja", "-t", "commands", "openmw-tests"], cwd=args.build, text=True)
    (trace / "original-link-commands.txt").write_text(commands)
    links = [line for line in commands.splitlines() if " -o openmw-tests " in line]
    require(len(links) == 1, "Expected one native test link command")
    executable = args.build / "openmw-tests-gi-trace"
    link_args = replace_link(links[0], original_object, output_object, executable)
    receipt = {"scope": "ONE_COPIED_TRACE_TU_ONLY_RELEASE_O3", "source": source,
        "original_binaries": original_hashes, "compile_command": compile_args, "link_command": link_args,
        "trace_source_sha256": sha(copied), "original_fixture_sha256": sha(args.source / FIXTURE),
        "link_inputs": {str((args.build / word).resolve()): sha(args.build / word) for word in link_args
            if re.search(r"\.(?:a|o|so)(?:\.\d+)*$", word) and (args.build / word).is_file()}}
    save(trace / "build-binding.json", receipt)
    for name, command in (("compile", compile_args), ("link", link_args)):
        receipt[name] = record_command(command, trace / (name + ".log"), 600, cwd=args.build)
        save(trace / "build-binding.json", receipt)
        require(receipt[name]["returncode"] == 0, "Trace " + name + " failed")
    require(all(sha(args.build / name) == digest for name, digest in original_hashes.items()), "Original binary changed")
    require(source_identity(args.source) == source, "Source identity changed during trace build")
    receipt["trace_binary_sha256"] = sha(executable)
    receipt["trace_object_sha256"] = sha(output_object)
    save(trace / "build-binding.json", receipt)
    shutil.copy2(executable, replay / executable.name)
    shutil.copytree(args.source / "files/shaders", replay / "shaders")
    shutil.copy2(args.build / "compile_commands.json", replay / "compile_commands.json")
    shutil.copy2(args.build / "CMakeCache.txt", replay / "CMakeCache.txt")
    save(replay / "input-binding.json", {"scope": "UNVERIFIED_DIAGNOSTIC_REPLAY_INPUTS", "source": source,
        "state": "BINARIES_BUILT_NOT_EXECUTED", "unmodified_binaries": original_hashes,
        "trace_binary_sha256": sha(executable), "trace_build_binding_sha256": sha(trace / "build-binding.json")})


def stage_runtime(args):
    replay = args.output / "inputs"
    lib = replay / "runtime-libs"
    lib.mkdir(parents=True, exist_ok=True)
    library = subprocess.check_output(["ldconfig", "-p"], text=True)
    wanted = ("libvulkan_lvp.so", "libVkLayer_khronos_validation.so", "libvulkan.so.1")
    paths = {Path(line.split("=>", 1)[1].strip()) for line in library.splitlines()
        if "=>" in line and line.strip().split()[0] in wanted}
    # The distro's layer/ICD need not be in ldconfig's cache.
    for pattern in ("/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so", "/usr/lib/x86_64-linux-gnu/libVkLayer_khronos_validation.so"):
        require(Path(pattern).is_file(), "Missing pinned runtime library " + pattern)
        paths.add(Path(pattern))
    pending = [args.build / "openmw-tests", args.build / "components-tests", *paths]
    inspected = set()
    while pending:
        path = pending.pop()
        if path in inspected:
            continue
        inspected.add(path)
        text = subprocess.check_output(["ldd", str(path)], text=True)
        require("not found" not in text, "Unresolved runtime dependency for " + str(path))
        for line in text.splitlines():
            match = re.search(r"(?:=>\s*)?(/\S+)\s+\(", line)
            if match:
                dependency = Path(match[1])
                if dependency not in paths:
                    paths.add(dependency)
                    pending.append(dependency)
    hashes = {}
    for path in sorted(paths):
        target = lib / path.name
        digest = sha(path)
        require(not target.exists() or sha(target) == digest, "Runtime basename collision")
        shutil.copy2(path, target)
        hashes[str(path)] = {"file": str(target.relative_to(replay)), "sha256": digest}
    shutil.copy2(args.icd, replay / "original-lvp-icd.json")
    layer = Path("/usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json")
    require(layer.is_file(), "Missing pinned validation manifest")
    shutil.copy2(layer, replay / "original-validation-layer.json")
    save(replay / "runtime-binding.json", {"scope": "Retained runtime dependency inputs/closure; original paths retained for replay setup",
        "libraries": hashes, "icd_sha256": sha(args.icd), "layer_manifest_sha256": sha(layer)})


class StallWatcher:
    def __init__(self):
        self.size = None
        self.changed = None
        self.captured = False

    def observe(self, size, tail, now):
        if self.size != size:
            self.size, self.changed = size, now
        markers = re.findall(r"^\[ (RUN\s+|\s*OK\s*|\s*FAILED\s*|\s*SKIPPED\s*)\] (\S+)", tail, re.MULTILINE)
        active = bool(markers and markers[-1][0].strip() == "RUN" and markers[-1][1] == TARGET)
        if active and not self.captured and self.changed is not None and now - self.changed > 120:
            self.captured = True
            return True
        return False


def owned_target(pid, parent, executable, proc=Path("/proc")):
    require(pid > 1, "Invalid target pid")
    require((proc / str(pid) / "exe").resolve() == executable.resolve(), "Target executable differs")
    status = (proc / str(pid) / "status").read_text()
    require(re.search(r"^PPid:\s*(\d+)", status, re.MULTILINE)[1] == str(parent), "Target is not the owned runner child")
    return status


def capture(pid, parent, executable, folder):
    folder.mkdir(parents=True, exist_ok=True)
    episode = {"scope": "ONE_BOUNDED_OBSERVATION_EPISODE_NO_DEADLINE_RESET", "pid": pid, "snapshots": []}
    for index in range(2):
        target = folder / str(index)
        target.mkdir()
        try:
            (target / "status-before.txt").write_text(owned_target(pid, parent, executable))
        except (OSError, ValueError, TypeError) as error:
            episode["target_unavailable"] = str(error)
            break
        script = Path(__file__).with_name("vulkan_gi_gdb.py").resolve()
        command = ["sudo", "-n", "timeout", "--signal=TERM", f"--kill-after={GDB_KILL_SECONDS}s",
            f"{GDB_SECONDS}s", "gdb", "--nx", "--batch", "-iex", "set auto-load off",
            "-iex", "set debuginfod enabled off", "-ex", "set pagination off", "-ex", "set confirm off",
            "-p", str(pid), "-ex", "python DIAGNOSTIC_OUTPUT = " + repr(str(target)),
            "-x", str(script), "-ex", "detach"]
        start = time.monotonic()
        with (target / "gdb.log").open("w") as output:
            process = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
            outer_timed_out = False
            unreaped = False
            try:
                process.wait(timeout=GDB_OBSERVE_SECONDS)
            except subprocess.TimeoutExpired:
                outer_timed_out = True
                # These signals clean up only our outer monitor when permitted.
                # The root-owned timeout, not this UID, owns GDB's deadline/kill.
                try:
                    os.killpg(process.pid, signal.SIGTERM)
                except (ProcessLookupError, PermissionError):
                    pass
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except (ProcessLookupError, PermissionError):
                        pass
                    try:
                        process.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        # Job-owned cleanup remains responsible for this observer.
                        # Never block or signal the independently timed native runner.
                        unreaped = True
        status_after = {}
        try:
            status = owned_target(pid, parent, executable)
            (target / "native-status-after.txt").write_text(status)
            tracer = int(re.search(r"^TracerPid:\s*(\d+)", status, re.MULTILINE)[1])
            state = re.search(r"^State:\s*(.+)", status, re.MULTILINE)[1]
            status_after = {"tracer_pid": tracer, "state": state, "detachment_observed": tracer == 0,
                "observer_compromised": tracer != 0 or state.startswith(("T", "t")),
                "sha256": sha(target / "native-status-after.txt")}
        except (OSError, ValueError, TypeError) as error:
            status_after = {"unavailable": str(error), "detachment_observed": None, "observer_compromised": None}
        timed_out = outer_timed_out or process.returncode == 124
        episode["snapshots"].append({"command": command, "returncode": process.returncode,
            "timed_out": timed_out, "privileged_timeout_status": process.returncode if process.returncode == 124 else None,
            "kill_status": process.returncode if process.returncode in (137, -signal.SIGKILL) else None,
            "outer_wait_timed_out": outer_timed_out, "outer_monitor_unreaped_after_kill": unreaped,
            "native_status_after": status_after, "seconds": time.monotonic() - start, "log_sha256": sha(target / "gdb.log")})
        save(folder / "episode.json", episode)
        if process.returncode != 0 or timed_out or status_after["observer_compromised"] is not False:
            break
        if index == 0:
            time.sleep(3)
    save(folder / "episode.json", episode)
    return episode


def snapshot_trigger(folder, size, tail, progress, idle_seconds):
    require(len(tail) <= 65536 and len(tail) <= size, "Unbounded or inconsistent trigger log snapshot")
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / "target-log-tail.log"
    path.write_bytes(tail)
    save(folder / "capture-trigger.json", {"target": TARGET,
        "observed_utc": datetime.now(timezone.utc).isoformat(), "no_log_progress_seconds": idle_seconds,
        "observed_log_bytes": size, "snapshot_start_offset": size - len(tail),
        "snapshot_bytes": len(tail), "snapshot_sha256": sha(path),
        "latest_complete_native_progress": progress})


def publish_checkpoint(output, receipt):
    early = output / "early-evidence"
    early.mkdir()
    for name in ("gdb", "context", "trace"):
        shutil.copytree(output / name, early / name)
    save(early / "run-binding-at-capture.json", receipt)
    save(early / "READY.json", {"scope": "IMMUTABLE_DIAGNOSTIC_CHECKPOINT_NATIVE_STILL_PENDING",
        "source": receipt["source"], "files": {str(p.relative_to(early)): sha(p)
            for p in sorted(early.rglob("*")) if p.is_file()}})


def run(args):
    source = source_identity(args.source)
    out = args.output / "native"
    executable = args.build / "openmw-tests-gi-trace"
    command = [sys.executable, str(args.source / "CI/run_vulkan_tests.py"),
        "--components", str(args.build / "components-tests"), "--openmw", str(executable),
        "--shaders", str(args.source / "files/shaders"), "--output", str(out),
        "--cache", str(args.source / ".cache/vulkan"), "--entry", "vulkan 1.3", "--icd", str(args.icd),
        "--all", "--shards", "2", "--timeout", "3600"]
    watcher = StallWatcher()
    receipt = {"scope": "DIAGNOSTIC_ONLY_NOT_RELEASE_ACCEPTANCE", "source": source, "command": command,
        "native_timeout_seconds": 3600, "observer_stall_seconds": 120,
        "binaries": {str(p): sha(p) for p in (executable, args.build / "components-tests")},
        "capture": None, "observer_errors": []}
    save(args.output / "run-binding.json", receipt)
    log = out / "shards/openmw-1.log"
    with (args.output / "runner-console.log").open("w") as output:
        process = subprocess.Popen(command, cwd=args.source, stdout=output, stderr=subprocess.STDOUT)
        while process.poll() is None:
            try:
                if log.is_file():
                    with log.open("rb") as stream:
                        stream.seek(0, 2)
                        size = stream.tell()
                        count = min(size, 65536)
                        stream.seek(size - count)
                        raw_tail = stream.read(count)
                        tail = raw_tail.decode("utf-8", errors="replace")
                    if watcher.observe(size, tail, time.monotonic()):
                        progress = out / "diagnostics/openmw-1/progress.jsonl"
                        data = progress.read_text()
                        lines = data.splitlines() if data.endswith("\n") else data.splitlines()[:-1]
                        row = json.loads(lines[-1])
                        snapshot_trigger(args.output / "gdb", size, raw_tail, row,
                            time.monotonic() - watcher.changed)
                        print("Target stopped progressing; capturing bounded owned-process diagnostics", flush=True)
                        receipt["capture"] = capture(int(row["pid"]), process.pid, executable, args.output / "gdb")
                        save(args.output / "run-binding.json", receipt)
                        publish_checkpoint(args.output, receipt)
            except Exception as error:
                receipt["observer_errors"].append(str(error))
                save(args.output / "run-binding.json", receipt)
            time.sleep(1)
    receipt["native_returncode"] = process.returncode
    receipt["source_after"] = source_identity(args.source)
    receipt["binaries_after"] = {name: sha(Path(name)) for name in receipt["binaries"]}
    save(args.output / "run-binding.json", receipt)
    require(receipt["binaries"] == receipt["binaries_after"], "Diagnostic binary changed while executing")
    return process.returncode


def launch(args):
    command = [sys.executable, str(Path(__file__).resolve()), "supervise", "--source", str(args.source),
        "--build", str(args.build), "--output", str(args.output), "--icd", str(args.icd)]
    # Ordinary job-owned background process; retain RUNNER_TRACKING_ID so job
    # cancellation/cleanup still owns every child. Native runner timing is unchanged.
    with (args.output / "observer-console.log").open("w") as output:
        process = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
    save(args.output / "launch.json", {"pid": process.pid, "command": command, "started_unix": time.time()})


def supervise(args):
    command = ["xvfb-run", "-a", "-e", str(args.output / "xvfb-native.log"),
        "-s", "-screen 0 1280x720x24 -noreset", sys.executable, str(Path(__file__).resolve()),
        "run", "--source", str(args.source), "--build", str(args.build),
        "--output", str(args.output), "--icd", str(args.icd)]
    result = subprocess.run(command)
    native = args.output / "native-exit.json"
    require(native.is_file(), "Native observer did not retain its result")
    code = json.loads(native.read_text())["returncode"]
    require(code % 256 == result.returncode, "Xvfb wrapper result differs")
    return code


def wait_for(args, capture_only):
    launch = json.loads((args.output / "launch.json").read_text())
    deadline = launch["started_unix"] + 3700
    while time.time() < deadline:
        done = args.output / "exit.json"
        if done.is_file():
            return 0 if capture_only else json.loads(done.read_text())["returncode"]
        if capture_only and (args.output / "early-evidence/READY.json").is_file():
            return 0
        require(Path(f"/proc/{launch['pid']}").exists(), "Observer exited without its result record")
        time.sleep(1)
    raise ValueError("Diagnostic observer exceeded its bounded completion wait; no native deadline was changed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("context", "build-trace", "stage-runtime", "run", "launch", "supervise", "wait-capture", "finish"))
    parser.add_argument("--source", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--build", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--output", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--icd", type=lambda value: Path(value).resolve())
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    action = {"context": context, "build-trace": build_trace, "stage-runtime": stage_runtime, "run": run,
        "launch": launch, "supervise": supervise,
        "wait-capture": lambda a: wait_for(a, True), "finish": lambda a: wait_for(a, False)}[args.mode]
    if args.mode not in ("run", "supervise"):
        return action(args) or 0
    final = args.output / ("exit.json" if args.mode == "supervise" else "native-exit.json")
    try:
        code = action(args) or 0
        save(final, {"scope": "DIAGNOSTIC_ONLY_NOT_RELEASE_ACCEPTANCE", "returncode": code})
        return code
    except Exception as error:
        save(final, {"scope": "DIAGNOSTIC_OBSERVER_ERROR", "returncode": 2, "error": str(error)})
        traceback.print_exc()
        return 2


if __name__ == "__main__":
    sys.exit(main())
