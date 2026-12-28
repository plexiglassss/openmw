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
        new = subprocess.check_output(["git", "show", "HEAD:" + source], cwd=source_root)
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
for name, digest in baseline["stable_sha256"].items():
    file = root / name
    expected = custom_updates.get(name, reviewed_updates.get(name, digest))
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
          "previous_paths_present": len(required), "stable_files_byte_identical": len(baseline["stable_sha256"]) - len(reviewed_updates) - len(custom_updates),
          "combat_resources_verified": custom_updates,
          "official_final_resources_verified": reviewed_updates,
          "adapter_manifests_verified": len(baseline["adapter_manifests"]),
          "scope": "File inventory and stable tool/resource bytes; new executable behavior covered by cumulative tests"}
(root / "verification" / "STARTUP-CUMULATIVE-PRESERVATION.json").write_text(json.dumps(report, indent=2) + "\n")
print(json.dumps(report, indent=2))
