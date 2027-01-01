"""Check the new cumulative package against the exact prior accepted artifact inventory."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

root = Path(sys.argv[1]).resolve()
baseline = json.loads(Path(__file__).with_name("startup-package-baseline.json").read_text())
paths = {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()}
# The original manifest is written immediately after this gate, including the new receipt.
required = set(baseline["paths"]) - {"PACKAGE-SHA256.json"}
missing = sorted(required - paths)
changed = []
final_plan_path = Path(__file__).resolve().parents[1] / "final52/source-plan.json"
reviewed_updates = {}
if final_plan_path.exists():
    final = json.loads(final_plan_path.read_text())
    source_root = final_plan_path.parents[2]
    # Only the six official final-release shader/script updates change previously
    # stable resources. Preserve every other baseline hash, including tools.
    expected = {
        "resources/shaders/lib/core/fragment.glsl": "files/shaders/lib/core/fragment.glsl",
        "resources/shaders/lib/core/lighting_fragment_impl.glsl": "files/shaders/lib/core/lighting_fragment_impl.glsl",
        "resources/shaders/lib/core/lighting_vertex_impl.glsl": "files/shaders/lib/core/lighting_vertex_impl.glsl",
        "resources/shaders/lib/core/vertex.glsl": "files/shaders/lib/core/vertex.glsl",
        "resources/vfs/scripts/omw/combat/interface_local.lua": "files/data/scripts/omw/combat/interface_local.lua",
        "resources/vfs-mw/scripts/omw/combat/local.lua": "files/data-mw/scripts/omw/combat/local.lua",
    }
    if final["reviewed_package_updates"] != expected:
        raise SystemExit("Unexpected stable package update mapping")
    for installed, source in expected.items():
        if installed not in baseline["stable_sha256"] or source not in final["merged_blobs"]:
            raise SystemExit("Unbound final release package update: " + installed)
        old = subprocess.check_output(["git", "show", final["custom_rc2"] + ":" + source], cwd=source_root)
        revision = "HEAD"
        if source == "files/shaders/lib/core/lighting_vertex_impl.glsl" and final_plan_path.with_name("p16-plan.json").is_file():
            revision = "3a7df38b22f165c8e6c25184c074e5ce538320b9"
        new = subprocess.check_output(["git", "show", revision + ":" + source], cwd=source_root)
        official = subprocess.check_output(["git", "show", final["upstream_final"] + ":" + source], cwd=source_root)
        if (hashlib.sha256(old).hexdigest() != baseline["stable_sha256"][installed]
            or new != official or new == old):
            raise SystemExit("Unexpected official resource bytes: " + installed)
        reviewed_updates[installed] = hashlib.sha256(new).hexdigest()
    if (root / "FINAL52-SOURCE-PLAN.json").read_bytes() != final_plan_path.read_bytes():
        raise SystemExit("Packaged final plan differs from verified source")
# This shader has a reviewed P4 replacement. Verify the baseline, source,
# installed plan and resulting file independently. Preserve all other pins.
custom_updates = {}
combat_plan = final_plan_path.with_name("combat-plan.json")
if combat_plan.is_file():
    source = "files/shaders/lib/light/objectlighting.glsl"
    target = "resources/shaders/lib/light/objectlighting.glsl"
    plan = json.loads(combat_plan.read_bytes())
    original = "dc08f6ef7bc013fe3509583b685d2cbd2166686e60558c37f99f8255724054d8"
    replacement = "0ae57678abc0102cf5facffc677e44904a4a7ef517d39b0c7d9932c139c9e2f4"
    anchor = "6c2f222cf7adba51981731c5ab0a8d9e0dbda324"
    old = subprocess.check_output(["git", "show", anchor + ":" + source], cwd=source_root)
    new = subprocess.check_output(["git", "show", "HEAD:" + source], cwd=source_root)
    blob = subprocess.check_output(["git", "rev-parse", "HEAD:" + source], cwd=source_root, text=True).strip()
    if (plan.get("baseline") != anchor or baseline["stable_sha256"][target] != original
        or hashlib.sha256(old).hexdigest() != original or hashlib.sha256(new).hexdigest() != replacement
        or plan["candidate_blobs"][source] != blob
        or (root / "COMBAT-SOURCE-PLAN.json").read_bytes() != combat_plan.read_bytes()
        or (root / target).read_bytes() != new):
        raise SystemExit("Unreviewed combat shader, baseline or plan")
    custom_updates[target] = replacement
# Bind each P16 lighting change to both the P15 bytes and the current
# source plan. Earlier RC2 and 0.52 release checks still run independently.
p16_updates = {}
p26_plan = final_plan_path.with_name("p26-plan.json")
p26_anchor = "347820bbaf45a5730e404a49b908a22be10aee0e"
p19_updates = {}
p19_plan = final_plan_path.with_name("p19-plan.json")
p19_anchor = "9ccd6ca1d2e35906e4d5a56c580380571cb150a6"
p19_object = "files/shaders/compatibility/objects.vert"
p19_digest = "544d450dc003c65a4c8516b0f862be26214682381c6a483de0ed2609e30926e6"
p16_plan = final_plan_path.with_name("p16-plan.json")
p16_anchor = '3a7df38b22f165c8e6c25184c074e5ce538320b9'
p16_digests = {
    "files/shaders/compatibility/objects.vert": "21aa83f267f861c419c213cab1b6417a040accb769c5b9d5440ef2f30d454bb8",
    "files/shaders/lib/core/lighting_vertex_impl.glsl": "8d5e6af7cd2095a28afe783674f4182e20e5d13ed88f0503600602b2a97a5bd4",
    "files/shaders/lib/core/vertex.h.glsl": "039a1cd562f8858be00b7a63de4c55479e696d2cdd7724b3618c940f9d5f34f6",
    "files/shaders/lib/light/util.glsl": "f32b373999fd40bbb7c6e2d91891b5e6c6c0e29ba9b291914b503c2ce93fcfb3"
}
if p16_plan.is_file():
    p16 = json.loads(p16_plan.read_bytes())
    if p16["baseline"] != p16_anchor or (root / "P16-SOURCE-PLAN.json").read_bytes() != p16_plan.read_bytes():
        raise SystemExit("P16 baseline or installed plan mismatch")
    for source, digest in p16_digests.items():
        target = "resources/" + source.removeprefix("files/")
        old = subprocess.check_output(["git", "show", p16_anchor + ":" + source], cwd=source_root)
        # P16 owns the inherited shader bytes. P19 replaces only the object vertex stage.
        updated = p19_plan.is_file() and source == p19_object
        revision = p19_anchor if updated else "HEAD"
        new = subprocess.check_output(["git", "show", revision + ":" + source], cwd=source_root)
        blob = subprocess.check_output(["git", "rev-parse", revision + ":" + source], cwd=source_root, text=True).strip()
        prior = reviewed_updates.get(target, baseline["stable_sha256"][target])
        if (hashlib.sha256(old).hexdigest() != prior or hashlib.sha256(new).hexdigest() != digest
                or p16["candidate_blobs"][source] != blob):
            raise SystemExit("P16 shader mismatch: " + target)
        installed = (root / target).read_bytes()
        if updated:
            plan19 = json.loads(p19_plan.read_bytes())
            # P26 supersedes this stage only. Verify the exact P19 bytes in the P24 parent first.
            revision19 = p26_anchor if p26_plan.is_file() else "HEAD"
            current = subprocess.check_output(["git", "show", revision19 + ":" + source], cwd=source_root)
            current_blob = subprocess.check_output(["git", "rev-parse", revision19 + ":" + source], cwd=source_root, text=True).strip()
            if (plan19["baseline"] != p19_anchor or (root / "P19-SOURCE-PLAN.json").read_bytes() != p19_plan.read_bytes()
                    or hashlib.sha256(current).hexdigest() != p19_digest
                    or plan19["candidate_blobs"][source] != current_blob
                    or (not p26_plan.is_file() and installed != current)):
                raise SystemExit("P19 object shader mismatch: " + target)
            p19_updates[target] = p19_digest
        elif installed != new:
            raise SystemExit("P16 installed shader mismatch: " + target)
        p16_updates[target] = digest
        # Preserve the historical check above, report only current hashes here.
        reviewed_updates.pop(target, None)
# P24 keeps the P19 object program shared, and revises only the common fog function.
p24_updates = {}
p24_plan = final_plan_path.with_name("p24-plan.json")
if p24_plan.is_file():
    p24 = json.loads(p24_plan.read_bytes())
    source = "files/shaders/compatibility/fog.glsl"
    target = "resources/shaders/compatibility/fog.glsl"
    anchor = "2af3b2225b7d49eee2c511fb041fe4753d95a878"
    old = subprocess.check_output(["git", "show", anchor + ":" + source], cwd=source_root)
    new = subprocess.check_output(["git", "show", "HEAD:" + source], cwd=source_root)
    blob = subprocess.check_output(["git", "rev-parse", "HEAD:" + source], cwd=source_root, text=True).strip()
    if (p24["baseline"] != anchor or (root / "P24-SOURCE-PLAN.json").read_bytes() != p24_plan.read_bytes()
            or baseline["stable_sha256"][target] != "598a72c5605c6473dd06373c3d310ef2026075a581815bb52192c59be230eb86" or hashlib.sha256(old).hexdigest() != "598a72c5605c6473dd06373c3d310ef2026075a581815bb52192c59be230eb86"
            or p24["candidate_blobs"][source] != blob or hashlib.sha256(new).hexdigest() != "9c223a604ac37413ebcc84b2cc196abf76bd8ef62ffd458e85debb31acf4191f"
            or (root / target).read_bytes() != new):
        raise SystemExit("P24 fog shader, base, or packaged plan mismatch")
    p24_updates[target] = "9c223a604ac37413ebcc84b2cc196abf76bd8ef62ffd458e85debb31acf4191f"
# P26 keeps the P24 fog shader and changes only the shared object vertex stage.
p26_updates = {}
if p26_plan.is_file():
    p26 = json.loads(p26_plan.read_bytes())
    source = p19_object
    target = "resources/shaders/compatibility/objects.vert"
    old = subprocess.check_output(["git", "show", p26_anchor + ":" + source], cwd=source_root)
    new = subprocess.check_output(["git", "show", "HEAD:" + source], cwd=source_root)
    blob = subprocess.check_output(["git", "rev-parse", "HEAD:" + source], cwd=source_root, text=True).strip()
    if (p26["baseline"] != p26_anchor or (root / "P26-SOURCE-PLAN.json").read_bytes() != p26_plan.read_bytes()
            or p19_updates.get(target) != p19_digest or hashlib.sha256(old).hexdigest() != p19_digest
            or p26["candidate_blobs"][source] != blob or hashlib.sha256(new).hexdigest() != "68e441e545a335ced70ef72c86cd2ffedf54536c79ffa2450cec813cc88176f8"
            or (root / target).read_bytes() != new):
        raise SystemExit("P26 object vertex shader, parent or packaged plan mismatch")
    p26_updates[target] = "68e441e545a335ced70ef72c86cd2ffedf54536c79ffa2450cec813cc88176f8"
# P27 changes camera setup only. Every P26 shader and all earlier plan checks still apply.
p27_plan = final_plan_path.with_name("p27-plan.json")
if p27_plan.is_file():
    p27 = json.loads(p27_plan.read_bytes())
    if (p27["baseline"] != "d86bea8f7fe62d52b478fc865a5117961f89a626"
            or (root / "P27-SOURCE-PLAN.json").read_bytes() != p27_plan.read_bytes()
            or not p26_updates or any(k.startswith("files/") for k in p27["candidate_blobs"])):
        raise SystemExit("P27 parent, resource or packaged plan mismatch")
for name, digest in baseline["stable_sha256"].items():
    file = root / name
    expected = p16_updates.get(name, custom_updates.get(name, reviewed_updates.get(name, digest)))
    expected = p19_updates.get(name, expected)
    expected = p24_updates.get(name, expected)
    expected = p26_updates.get(name, expected)
    if file.is_file() and hashlib.sha256(file.read_bytes()).hexdigest() != expected:
        changed.append(name)
if missing or changed:
    raise SystemExit("Previous cumulative package not preserved: missing=" + repr(missing) + " changed=" + repr(changed))
commit = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
for name, expected in baseline["adapter_manifests"].items():
    data = json.loads((root / name).read_text())
    allowed = set(data.pop("allowed_revisions"))
    if data.pop("candidate_commit") != commit or commit not in allowed or commit[:10] not in allowed or data != expected:
        raise SystemExit("Adapter manifest changed beyond new revision registration: " + name)
report = {"result": "PASS", "baseline_commit": baseline["commit"], "baseline_artifact": baseline["artifact"],
          "baseline_archive_sha256": baseline["archive_sha256"], "candidate_commit": commit,
          "previous_paths_present": len(required), "stable_files_byte_identical": len(baseline["stable_sha256"]) - len(reviewed_updates) - len(custom_updates) - len(p16_updates) - len(p24_updates),
          "p16_resources_verified": p16_updates,
          "p19_resources_verified": p19_updates,
          "p24_resources_verified": p24_updates,
          "p26_resources_verified": p26_updates,
          "combat_resources_verified": custom_updates,
          "official_final_resources_verified": reviewed_updates,
          "adapter_manifests_verified": len(baseline["adapter_manifests"]),
          "scope": "File inventory and stable tool/resource bytes; new executable behavior covered by cumulative tests"}
(root / "verification" / "STARTUP-CUMULATIVE-PRESERVATION.json").write_text(json.dumps(report, indent=2) + "\n")
print(json.dumps(report, indent=2))
