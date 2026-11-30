#!/usr/bin/env python3

import argparse
import hashlib
import json
import mmap
import shutil
import struct
import subprocess
import tempfile
import zipfile
import zlib
from pathlib import Path


SDK_HASH = "81f474711e9042f4cd22b31b2f7a8870db2e428b21586fb43dd80150be97310d"
RUNTIME_HASH = "a14672efed15aafc7f5a16572d35cd3a3416eadf670aeee3cdf50ee32d5fbf83"
SIGNATURE = b"7z\xbc\xaf'\x1c"


def file_hash(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def find_archives(path):
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        position = 0
        while (position := data.find(SIGNATURE, position)) >= 0:
            if position + 32 > len(data):
                return
            header = data[position + 12 : position + 32]
            expected = struct.unpack_from("<I", data, position + 8)[0]
            if zlib.crc32(header) == expected:
                offset, size, expected = struct.unpack("<QQI", header)
                start = position + 32 + offset
                end = start + size
                if end <= len(data) and zlib.crc32(data[start:end]) == expected:
                    yield data[position:end]
            position += len(SIGNATURE)


def extract_lib(sdk, output):
    tool = shutil.which("7z")
    if tool is None:
        raise RuntimeError("7z is unavailable")

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        archive = root / "payload.7z"
        extracted = root / "out"
        for payload in find_archives(sdk):
            archive.write_bytes(payload)
            subprocess.run(
                [tool, "e", "-y", f"-o{extracted}", str(archive), "Lib/vulkan-1.lib"],
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            library = extracted / "vulkan-1.lib"
            if library.is_file():
                target = output / "lib" / library.name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(library, target)
                return target
    raise RuntimeError("Vulkan import library missing")


def extract_runtime(runtime, output):
    names = {
        "x64/vulkan-1.dll": output / "bin" / "vulkan-1.dll",
        "VulkanRT-License.txt": output / "share" / "licenses" / "Vulkan-Loader" / "VulkanRT-License.txt",
    }
    with zipfile.ZipFile(runtime) as archive:
        for suffix, target in names.items():
            matches = [name for name in archive.namelist() if name.endswith(suffix)]
            if len(matches) != 1:
                raise RuntimeError("Vulkan runtime member missing")
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(archive.read(matches[0]))
    return list(names.values())


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    if file_hash(args.sdk) != SDK_HASH:
        raise RuntimeError("SDK hash mismatch")
    if file_hash(args.runtime) != RUNTIME_HASH:
        raise RuntimeError("Runtime hash mismatch")

    library = extract_lib(args.sdk, args.output)
    runtime = extract_runtime(args.runtime, args.output)
    files = [library, *runtime]
    manifest = {
        "sdk_sha256": SDK_HASH,
        "runtime_sha256": RUNTIME_HASH,
        "files": {str(path.relative_to(args.output)): file_hash(path) for path in files},
    }
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
