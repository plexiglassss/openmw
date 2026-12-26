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
for name, digest in baseline["stable_sha256"].items():
    file = root / name
    if file.is_file() and hashlib.sha256(file.read_bytes()).hexdigest() != digest:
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
          "previous_paths_present": len(required), "stable_files_byte_identical": len(baseline["stable_sha256"]),
          "adapter_manifests_verified": len(baseline["adapter_manifests"]),
          "scope": "File inventory and stable tool/resource bytes; new executable behavior covered by cumulative tests"}
(root / "verification" / "STARTUP-CUMULATIVE-PRESERVATION.json").write_text(json.dumps(report, indent=2) + "\n")
print(json.dumps(report, indent=2))
