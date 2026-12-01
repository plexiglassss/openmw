"""Bounded read-only register/PC capture, explicitly loaded by the replay observer."""
import json
import os
from pathlib import Path
import re

import gdb

output = Path(DIAGNOSTIC_OUTPUT)
output.mkdir(parents=True, exist_ok=True)
inferior = gdb.selected_inferior()
records = {"pid": inferior.pid, "threads": [], "errors": [], "observer": {
    "pid": os.getpid(), "uid": os.getuid(), "parent_pid": os.getppid(),
    "parent_status": Path(f"/proc/{os.getppid()}/status").read_text()}}
(output / "maps.txt").write_text(Path(f"/proc/{inferior.pid}/maps").read_text())


def command(text, filename):
    try:
        (output / filename).write_text(gdb.execute(text, to_string=True))
    except gdb.error as error:
        records["errors"].append({"command": text, "error": str(error)})


command("info threads", "threads.txt")
command("thread apply all bt 32", "all-thread-stacks.txt")
command("info sharedlibrary", "shared-libraries.txt")
for thread in inferior.threads():
    row = {"number": thread.num, "ptid": thread.ptid, "name": thread.name}
    records["threads"].append(row)
    try:
        thread.switch()
        row["pc"] = hex(int(gdb.newest_frame().pc()))
        command("info all-registers", f"thread-{thread.num}-all-registers.txt")
        register_file = output / f"thread-{thread.num}-all-registers.txt"
        row["simd_register_names"] = re.findall(r"^((?:xmm|ymm|zmm)\d+)\s", register_file.read_text(), re.M) if register_file.exists() else []
        command("x/64i $pc", f"thread-{thread.num}-pc-disassembly.txt")
    except gdb.error as error:
        row["error"] = str(error)
(output / "capture.json").write_text(json.dumps(records, indent=2) + "\n")
