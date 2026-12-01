#!/usr/bin/env python3
"""Build one explicitly pinned Lavapipe runtime; never rebuild or patch the engine."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import urllib.parse
import urllib.request

OPTIONS = ["-Dbuildtype=release", "-Doptimization=3", "-Ddebug=false", "-Db_ndebug=true",
    "-Dplatforms=x11", "-Dvulkan-drivers=swrast", "-Dgallium-drivers=llvmpipe",
    "-Dllvm=enabled", "-Dshared-llvm=enabled", "-Dllvm-orcjit=false", "-Ddraw-use-llvm=true",
    "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled", "-Dglx=disabled", "-Degl=disabled",
    "-Dgbm=disabled", "-Dglvnd=disabled", "-Dgallium-va=disabled", "-Dgallium-rusticl=false",
    "-Dvideo-codecs=[]", "-Dvalgrind=disabled", "-Dbuild-tests=false"]
LLVM_NAME = "libLLVM.so.22.1"
LVP_NAME = "libvulkan_lvp.so"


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


def pins():
    return json.loads(Path(__file__).with_name("vulkan_llvm22_runtime_inputs.json").read_text())


def identity():
    return {key: os.environ.get(name) for key, name in {
        "workflow_commit": "GITHUB_SHA", "run_id": "GITHUB_RUN_ID", "run_attempt": "GITHUB_RUN_ATTEMPT",
        "repository": "GITHUB_REPOSITORY"}.items()}


def checked_download(row, path):
    require(urllib.parse.urlsplit(row["url"]).scheme == "https", "Unencrypted pinned input")
    if not path.exists():
        with urllib.request.urlopen(row["url"], timeout=60) as source, path.open("xb") as target:
            shutil.copyfileobj(source, target, length=1024 * 1024)
    require(sha(path) == row["sha256"] and ("bytes" not in row or path.stat().st_size == row["bytes"]),
        "Pinned download differs: " + path.name)


def command(args, log, cwd=None, env=None):
    with log.open("w") as output:
        result = subprocess.run(args, stdout=output, stderr=subprocess.STDOUT, cwd=cwd, env=env)
    require(result.returncode == 0, "Command failed; retained log: " + str(log))
    return {"command": args, "returncode": result.returncode, "log_sha256": sha(log)}


def verify_index(metadata, fingerprint, log):
    home = metadata / "gnupg"
    home.mkdir(mode=0o700, exist_ok=True)
    key = metadata / "llvm-snapshot.gpg.key"
    listing = subprocess.check_output(["gpg", "--batch", "--homedir", str(home), "--with-colons", "--show-keys", str(key)], text=True)
    fingerprints = re.findall(r"^fpr:::::::::([^:]+):", listing, re.M)
    require(fingerprints and fingerprints[0] == fingerprint, "Wrong LLVM signing key")
    keyring = metadata / "llvm-keyring.gpg"
    # Public verification does not need a key agent or a mutable user trust database.
    subprocess.run(["gpg", "--batch", "--yes", "--dearmor", "--output", str(keyring), str(key)],
        check=True, capture_output=True)
    result = subprocess.run(["gpg", "--batch", "--homedir", str(home), "--no-default-keyring", "--keyring", str(keyring),
        "--status-fd", "1", "--verify",
        str(metadata / "InRelease")], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log.write_text(result.stdout)
    require(result.returncode == 0 and "[GNUPG:] VALIDSIG " + fingerprint + " " in result.stdout,
        "LLVM apt signature did not validate")
    lines = (metadata / "InRelease").read_text().splitlines()
    start = lines.index("SHA256:") + 1
    records = {}
    for line in lines[start:]:
        if not line.startswith(" "):
            break
        digest, size, name = line.split()
        records[name] = (digest, int(size))
    compressed = metadata / "Packages.gz"
    require(records["main/binary-amd64/Packages.gz"] == (sha(compressed), compressed.stat().st_size),
        "Package index differs from signed Release")
    packages = gzip.decompress(compressed.read_bytes())
    (metadata / "Packages").write_bytes(packages)
    require(records["main/binary-amd64/Packages"] == (sha(metadata / "Packages"), len(packages)),
        "Uncompressed package index differs")
    result = {}
    for paragraph in packages.decode().split("\n\n"):
        fields = {}
        for line in paragraph.splitlines():
            if line and not line.startswith(" ") and ": " in line:
                key, value = line.split(": ", 1)
                fields[key] = value
        if "Package" in fields:
            result[fields["Package"]] = fields
    return result


def verify_package_pin(entry, row, llvm):
    require(entry["Architecture"] == "amd64" and entry["Source"] == "llvm-toolchain-22"
        and entry["Version"] == row["version"] == llvm["package_version"]
        and entry["SHA256"] == row["sha256"] and int(entry["Size"]) == row["bytes"]
        and llvm["apt_origin"] + entry["Filename"] == row["url"]
        and Path(entry["Filename"]).name == row["filename"], "Package pin differs from authenticated index")


def download(output):
    inputs = pins()
    folder = output / "downloads"
    metadata = output / "metadata"
    folder.mkdir(parents=True, exist_ok=True)
    metadata.mkdir(exist_ok=True)
    for name, row in inputs["llvm"]["metadata"].items():
        checked_download(row, metadata / name)
    index = verify_index(metadata, inputs["llvm"]["key_fingerprint"], metadata / "signature.log")
    for name, row in inputs["llvm"]["packages"].items():
        verify_package_pin(index[name], row, inputs["llvm"])
        checked_download(row, folder / row["filename"])
    checked_download(inputs["mesa"], folder / "mesa-26.3.1.tar.xz")
    checked_download(inputs["meson"], folder / inputs["meson"]["filename"])
    save(output / "download-binding.json", {"scope": "PINNED_RUNTIME_BUILD_INPUTS_ONLY", "execution": identity(),
        "inputs": inputs, "pin_file_sha256": sha(Path(__file__).with_name("vulkan_llvm22_runtime_inputs.json")),
        "signature_log_sha256": sha(metadata / "signature.log"),
        "downloaded": {p.name: sha(p) for p in folder.iterdir() if p.is_file()}})


def needed(path):
    text = subprocess.check_output(["readelf", "-d", str(path)], text=True)
    return re.findall(r"\(NEEDED\).*\[([^]]+)\]", text), text


def verify_driver_dependencies(dependencies):
    require(LLVM_NAME in dependencies and not any("LLVM" in name and name != LLVM_NAME for name in dependencies),
        "Driver is not linked against the pinned LLVM22 SONAME")


def build_targets(build_dir):
    """The ICD is a separate Meson custom target, not a library prerequisite."""
    targets = json.loads((build_dir / "meson-info/intro-targets.json").read_text())
    result = []
    for name in ("vulkan_lvp", "lvp_icd"):
        matches = [target for target in targets if target["name"] == name]
        require(len(matches) == 1 and len(matches[0]["filename"]) == 1, "Ambiguous Mesa target: " + name)
        output = Path(matches[0]["filename"][0]).resolve()
        require(output.is_relative_to(build_dir.resolve()), "Mesa target escapes build tree")
        result.append(str(output.relative_to(build_dir.resolve())))
    require(Path(result[0]).name == LVP_NAME and Path(result[1]).name.startswith("lvp_icd")
        and result[1].endswith(".json"), "Unexpected Mesa target outputs")
    return result


def build(output):
    inputs = pins()
    binding = json.loads((output / "download-binding.json").read_text())
    require(binding["execution"] == identity() and binding["inputs"] == inputs, "Runtime input identity changed")
    for name, digest in binding["downloaded"].items():
        require(sha(output / "downloads" / name) == digest, "Runtime download changed")
    require(subprocess.check_output(["/usr/bin/llvm-config-22", "--version"], text=True).strip() == inputs["llvm"]["version"],
        "Unexpected llvm-config version")
    installed = Path(subprocess.check_output(["/usr/bin/llvm-config-22", "--libdir"], text=True).strip()) / LLVM_NAME
    require(sha(installed) == inputs["llvm"]["shared_library_sha256"], "Installed LLVM library differs from pinned package")
    llvm_dependencies, llvm_dynamic = needed(installed)
    archive = output / "downloads/mesa-26.3.1.tar.xz"
    sources = output / "source"
    sources.mkdir()
    with tarfile.open(archive) as source:
        require(all(Path(member.name).parts[0] == "mesa-26.3.1" for member in source.getmembers()), "Unexpected Mesa archive root")
        source.extractall(sources, filter="data")
    source = sources / "mesa-26.3.1"
    meson = output / "venv/bin/meson"
    require(subprocess.check_output([str(meson), "--version"], text=True).strip() == inputs["meson"]["version"],
        "Unexpected Meson version")
    native = output / "native.ini"
    native.write_text("[binaries]\nllvm-config = '/usr/bin/llvm-config-22'\n")
    logs = output / "logs"
    logs.mkdir()
    build_dir = output / "build"
    commands = []
    commands.append(command(["c++", "--version"], logs / "compiler.log"))
    commands.append(command(["dpkg-query", "-W"], logs / "packages.log"))
    commands.append(command([str(meson), "setup", str(build_dir), str(source), "--wrap-mode=nodownload", "--native-file", str(native),
        "--prefix", str(output / "install"), *OPTIONS], logs / "configure.log"))
    targets = build_targets(build_dir)
    commands.append(command(["ninja", "-C", str(build_dir), "-j2", *targets], logs / "build.log"))
    driver = build_dir / "src/gallium/targets/lavapipe" / LVP_NAME
    dependencies, dynamic = needed(driver)
    verify_driver_dependencies(dependencies)
    (logs / "driver-dynamic.txt").write_text(dynamic)
    (logs / "llvm-dynamic.txt").write_text(llvm_dynamic)
    payload = output / "payload"
    payload.mkdir()
    shutil.copy2(driver, payload / LVP_NAME)
    shutil.copy2(installed, payload / LLVM_NAME)
    icd = json.loads((build_dir / targets[1]).read_text())
    original_icd = dict(icd["ICD"])
    icd["ICD"]["library_path"] = LVP_NAME
    save(payload / "lvp_icd.json", icd)
    shutil.copy2(build_dir / "meson-info/intro-buildoptions.json", logs / "meson-buildoptions.json")
    shutil.copy2(build_dir / "meson-info/intro-dependencies.json", logs / "meson-dependencies.json")
    shutil.copy2(build_dir / "meson-logs/meson-log.txt", logs / "meson-log.txt")
    save(output / "build-binding.json", {"schema": 1, "scope": "ISOLATED_LLVM22_LAVAPIPE_RUNTIME_NOT_GAME_PACKAGE_OR_TEST_ACCEPTANCE",
        "execution": identity(), "mesa": inputs["mesa"], "llvm": inputs["llvm"], "meson": inputs["meson"],
        "download_binding_sha256": sha(output / "download-binding.json"), "commands": commands,
        "options": OPTIONS, "original_generated_icd": original_icd,
        "runtime_files": {name: {"sha256": sha(payload / name), "bytes": (payload / name).stat().st_size}
            for name in (LVP_NAME, LLVM_NAME, "lvp_icd.json")},
        "driver_needed": dependencies, "llvm_needed": llvm_dependencies,
        "logs": {p.name: sha(p) for p in logs.iterdir() if p.is_file()},
        "limits": "Runtime build only: this helper does not modify engine, shader or test source. Native execution and game acceptance require their separate complete gates."})


def verify(output):
    """Recheck the exact runtime before and after final-source native/game execution."""
    inputs = pins()
    binding = json.loads((output / "build-binding.json").read_text())
    require(binding["schema"] == 1 and binding["execution"] == identity(), "Runtime build identity changed")
    require(all(binding[name] == inputs[name] for name in ("mesa", "llvm", "meson")), "Runtime pins changed")
    require(binding["options"] == OPTIONS, "Runtime build options changed")
    require(binding["download_binding_sha256"] == sha(output / "download-binding.json"), "Runtime download binding changed")
    payload = output / "payload"
    require(set(binding["runtime_files"]) == {LVP_NAME, LLVM_NAME, "lvp_icd.json"}, "Unexpected runtime inventory")
    require({path.name for path in payload.iterdir()} == set(binding["runtime_files"])
        and all(not path.is_symlink() for path in payload.iterdir()), "Unexpected runtime payload entry")
    for name, row in binding["runtime_files"].items():
        path = payload / name
        require(path.is_file() and sha(path) == row["sha256"] and path.stat().st_size == row["bytes"],
            "Runtime payload changed: " + name)
    require(sha(payload / LLVM_NAME) == inputs["llvm"]["shared_library_sha256"], "Runtime LLVM differs from pinned package")
    icd = json.loads((payload / "lvp_icd.json").read_text())
    require(icd["ICD"]["library_path"] == LVP_NAME, "Runtime ICD does not select the bound driver")
    dependencies, _ = needed(payload / LVP_NAME)
    verify_driver_dependencies(dependencies)
    require(dependencies == binding["driver_needed"], "Driver dependencies changed")
    llvm_dependencies, _ = needed(payload / LLVM_NAME)
    require(llvm_dependencies == binding["llvm_needed"], "LLVM dependencies changed")
    print("Pinned LLVM22 runtime verified; native and gameplay results are separate.")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("download", "build", "verify"))
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    {"download": download, "build": build, "verify": verify}[args.action](args.output.resolve())


if __name__ == "__main__":
    main()
