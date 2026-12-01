"""Read-only gdb capture for the isolated GI diagnostic; loaded only by gdb."""
import hashlib
import json
import os
from pathlib import Path

import gdb

output = Path(DIAGNOSTIC_OUTPUT)
output.mkdir(parents=True, exist_ok=True)
inferior = gdb.selected_inferior()
maps_text = Path(f"/proc/{inferior.pid}/maps").read_text()
(output / "maps.txt").write_text(maps_text)
records = {"pid": inferior.pid, "threads": [], "errors": [],
    "observer": {"pid": os.getpid(), "uid": os.getuid(), "parent_pid": os.getppid(),
        "parent_status": Path(f"/proc/{os.getppid()}/status").read_text()}}


def command(text, name):
    try:
        (output / name).write_text(gdb.execute(text, to_string=True))
    except gdb.error as error:
        records["errors"].append({"command": text, "error": str(error)})


command("info threads", "threads.txt")
command("thread apply all bt 32", "all-thread-stacks.txt")
command("info sharedlibrary", "shared-libraries.txt")
command("info proc mappings", "gdb-mappings.txt")
regions = []
for line in maps_text.splitlines():
    fields = line.split(maxsplit=5)
    start, end = (int(value, 16) for value in fields[0].split("-"))
    regions.append((start, end, fields[1], int(fields[2], 16), fields[5] if len(fields) > 5 else ""))
dumped = {}
for thread in inferior.threads():
    row = {"number": thread.num, "ptid": thread.ptid, "name": thread.name}
    records["threads"].append(row)
    if not (thread.name or "").startswith("llvmpipe-"):
        continue
    try:
        thread.switch()
        pc = int(gdb.newest_frame().pc())
        row["pc"] = hex(pc)
        command("info registers", f"thread-{thread.num}-registers.txt")
        command("x/64i $pc", f"thread-{thread.num}-pc-disassembly.txt")
        command("x/256xb $pc-64", f"thread-{thread.num}-pc-bytes.txt")
        for start, end, permissions, offset, name in regions:
            if not start <= pc < end or "x" not in permissions:
                continue
            row["mapping"] = {"start": hex(start), "end": hex(end), "permissions": permissions,
                "name": name, "file_offset_at_pc": hex(offset + pc - start)}
            # Retain JIT instructions for offline inspection without a multi-GB core.
            low, high = (start, end) if end - start <= 16 * 1024 * 1024 else (
                max(start, pc - 256 * 1024), min(end, pc + 256 * 1024))
            key = (low, high)
            if key not in dumped:
                data = inferior.read_memory(low, high - low).tobytes()
                name = f"executable-memory-{low:x}-{high:x}.bin"
                (output / name).write_bytes(data)
                dumped[key] = {"file": name, "start": hex(low), "end": hex(high),
                    "sha256": hashlib.sha256(data).hexdigest(), "partial_mapping": low != start or high != end}
            row["executable_memory"] = dumped[key]
            break
    except (gdb.error, OSError, ValueError) as error:
        row["error"] = str(error)
(output / "capture.json").write_text(json.dumps(records, indent=2) + "\n")
