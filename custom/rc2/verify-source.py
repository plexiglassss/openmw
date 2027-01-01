"""Verify all RC1 custom-only and RC2 upstream-only source blobs and both historical ancestors."""
from pathlib import Path
import hashlib
import json
import subprocess
import argparse

ROOT = Path(__file__).resolve().parents[2]
PLAN_PATH = ROOT / "custom/rc2/source-plan.json"

def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT)

def check(value, reason):
    if not value:
        raise ValueError(reason)

def tree(ref):
    out = {}
    for row in git("ls-tree", "-r", "-z", ref).split(b"\0"):
        if row:
            metadata, name = row.split(b"\t", 1)
            mode, kind, sha = metadata.decode().split()
            check(kind == "blob", "Unexpected non-file record: " + name.decode())
            out[name.decode()] = (mode, sha)
    return out

def git_blob(data):
    return hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()

def verify_final52(head_tree):
    # This layer is separate from the immutable historical RC2 source plan.
    path = ROOT / "custom/final52/source-plan.json"
    if not path.exists():
        return None, head_tree
    plan = json.loads(path.read_text())
    rc2 = "6faeafe1b60997cb2234b1a0d682f4cd451c77c4"
    upstream = "6624b6b9355a58d3f6f79a629c9694d904dc1b3c"
    custom = "1247c4844250a0855419e12e57a8e74d996620cd"
    merge = "4be8ba3b7ee8187b3a00bdca3df16abe2a917642"
    check([plan[k] for k in ("upstream_rc2", "upstream_final", "custom_rc2", "final_merge")]
          == [rc2, upstream, custom, merge], "Unexpected 0.52 final source anchors")
    for revision in (upstream, custom, merge):
        subprocess.run(["git", "merge-base", "--is-ancestor", revision, "HEAD"], cwd=ROOT, check=True)
    check(git("show", "-s", "--format=%P", merge).decode().split() == [upstream, custom],
          "Final release merge parent identity changed")
    historical, ours, theirs, merged = [tree(x) for x in (rc2, custom, upstream, merge)]
    upstream_paths = {p for p in set(historical) | set(theirs) if historical.get(p) != theirs.get(p)}
    actual_merge = {p for p in set(ours) | set(merged) if ours.get(p) != merged.get(p)}
    recorded = plan["merged_blobs"]
    check(upstream_paths == set(recorded) and actual_merge == upstream_paths and len(upstream_paths) == 45,
          "Final release merge did not account for every upstream change")
    for p in upstream_paths:
        check(merged[p][1] == recorded[p], "Merged final release file differs: " + p)
        if historical.get(p) == ours.get(p):
            check(merged.get(p) == theirs.get(p), "Upstream-only change lost: " + p)
        else:
            check(merged.get(p, (None, None))[0] == theirs.get(p, (None, None))[0],
                  "Merged source mode changed: " + p)
    check((ROOT / "custom/rc2/source-plan.json").read_bytes()
          == git("show", custom + ":custom/rc2/source-plan.json"), "Prior RC2 plan changed")
    p27_receipt = {}
    p27_plan = "custom/final52/p27-plan.json"
    p27_path = ROOT / p27_plan
    if p27_path.exists():
        p27 = json.loads(p27_path.read_text())
        anchor = "d86bea8f7fe62d52b478fc865a5117961f89a626"
        check(p27["baseline"] == anchor, "Unexpected p27 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p27["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P27 layer must preserve all earlier plans")
        check(changed == set(expected) | {p27_plan},
              "Unexpected p27 delta: " + repr(sorted(changed ^ (set(expected) | {p27_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P27 reviewed blob differs: " + p)
        p27_receipt = {"p27_baseline": anchor,
            "p27_source_plan_sha256": hashlib.sha256(p27_path.read_bytes()).hexdigest(),
            "p27_changed_paths": len(changed)}
        head_tree = previous
    p26_receipt = {}
    p26_plan = "custom/final52/p26-plan.json"
    p26_path = ROOT / p26_plan
    if p26_path.exists():
        p26 = json.loads(p26_path.read_text())
        anchor = "347820bbaf45a5730e404a49b908a22be10aee0e"
        check(p26["baseline"] == anchor, "Unexpected p26 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p26["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P26 layer must preserve all earlier plans")
        check(changed == set(expected) | {p26_plan},
              "Unexpected p26 delta: " + repr(sorted(changed ^ (set(expected) | {p26_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P26 reviewed blob differs: " + p)
        p26_receipt = {"p26_baseline": anchor,
            "p26_source_plan_sha256": hashlib.sha256(p26_path.read_bytes()).hexdigest(),
            "p26_changed_paths": len(changed)}
        head_tree = previous
    p24_receipt = {}
    p24_plan = "custom/final52/p24-plan.json"
    p24_path = ROOT / p24_plan
    if p24_path.exists():
        p24 = json.loads(p24_path.read_text())
        anchor = "2af3b2225b7d49eee2c511fb041fe4753d95a878"
        check(p24["baseline"] == anchor, "Unexpected p24 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p24["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P24 layer must preserve all earlier plans")
        check(changed == set(expected) | {p24_plan},
              "Unexpected p24 delta: " + repr(sorted(changed ^ (set(expected) | {p24_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P24 reviewed blob differs: " + p)
        p24_receipt = {"p24_baseline": anchor,
            "p24_source_plan_sha256": hashlib.sha256(p24_path.read_bytes()).hexdigest(),
            "p24_changed_paths": len(changed)}
        head_tree = previous
    p19_receipt = {}
    p19_plan = "custom/final52/p19-plan.json"
    p19_path = ROOT / p19_plan
    if p19_path.exists():
        p19 = json.loads(p19_path.read_text())
        anchor = "9ccd6ca1d2e35906e4d5a56c580380571cb150a6"
        check(p19["baseline"] == anchor, "Unexpected p19 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p19["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P19 layer must preserve all earlier plans")
        check(changed == set(expected) | {p19_plan},
              "Unexpected p19 delta: " + repr(sorted(changed ^ (set(expected) | {p19_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P19 reviewed blob differs: " + p)
        p19_receipt = {"p19_baseline": anchor,
            "p19_source_plan_sha256": hashlib.sha256(p19_path.read_bytes()).hexdigest(),
            "p19_changed_paths": len(changed)}
        head_tree = previous
    p16_receipt = {}
    p16_plan = "custom/final52/p16-plan.json"
    p16_path = ROOT / p16_plan
    if p16_path.exists():
        p16 = json.loads(p16_path.read_text())
        anchor = "3a7df38b22f165c8e6c25184c074e5ce538320b9"
        check(p16["baseline"] == anchor, "Unexpected p16 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p16["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P16 layer must preserve all earlier plans")
        check(changed == set(expected) | {p16_plan},
              "Unexpected p16 delta: " + repr(sorted(changed ^ (set(expected) | {p16_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P16 reviewed blob differs: " + p)
        p16_receipt = {"p16_baseline": anchor,
            "p16_source_plan_sha256": hashlib.sha256(p16_path.read_bytes()).hexdigest(),
            "p16_changed_paths": len(changed)}
        head_tree = previous
    p15_receipt = {}
    p15_plan = "custom/final52/p15-plan.json"
    p15_path = ROOT / p15_plan
    if p15_path.exists():
        p15 = json.loads(p15_path.read_text())
        anchor = "53408344a36a4a9f2e8f5b38ff34cd7eff1b938c"
        check(p15["baseline"] == anchor, "Unexpected p15 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p15["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P15 layer must preserve all earlier plans")
        check(changed == set(expected) | {p15_plan},
              "Unexpected p15 delta: " + repr(sorted(changed ^ (set(expected) | {p15_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P15 reviewed blob differs: " + p)
        p15_receipt = {"p15_baseline": anchor,
            "p15_source_plan_sha256": hashlib.sha256(p15_path.read_bytes()).hexdigest(),
            "p15_changed_paths": len(changed)}
        head_tree = previous
    p14_receipt = {}
    p14_plan = "custom/final52/p14-plan.json"
    p14_path = ROOT / p14_plan
    if p14_path.exists():
        p14 = json.loads(p14_path.read_text())
        anchor = "420d46444c2b9f96ae336b98a4d31a5f9e20e345"
        check(p14["baseline"] == anchor, "Unexpected p14 baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = p14["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "P14 layer must preserve all earlier plans")
        check(changed == set(expected) | {p14_plan},
              "Unexpected p14 delta: " + repr(sorted(changed ^ (set(expected) | {p14_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "P14 reviewed blob differs: " + p)
        p14_receipt = {"p14_baseline": anchor,
            "p14_source_plan_sha256": hashlib.sha256(p14_path.read_bytes()).hexdigest(),
            "p14_changed_paths": len(changed)}
        head_tree = previous
    pacing_receipt = {}
    pacing_plan = "custom/final52/pacing-plan.json"
    pacing_path = ROOT / pacing_plan
    if pacing_path.exists():
        pacing = json.loads(pacing_path.read_text())
        anchor = "47ce1f4da0613bdc271a78fe3c8895c17f02b8cf"
        check(pacing["baseline"] == anchor, "Unexpected pacing baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = pacing["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Pacing layer must preserve all earlier plans")
        check(changed == set(expected) | {pacing_plan},
              "Unexpected pacing delta: " + repr(sorted(changed ^ (set(expected) | {pacing_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Pacing reviewed blob differs: " + p)
        pacing_receipt = {"pacing_baseline": anchor,
            "pacing_source_plan_sha256": hashlib.sha256(pacing_path.read_bytes()).hexdigest(),
            "pacing_changed_paths": len(changed)}
        head_tree = previous
    routepackage_receipt = {}
    routepackage_plan = "custom/final52/route-package-plan.json"
    routepackage_path = ROOT / routepackage_plan
    if routepackage_path.exists():
        routepackage = json.loads(routepackage_path.read_text())
        anchor = "0151dee735e4eecec0504088a0763b138beb3bbf"
        check(routepackage["baseline"] == anchor, "Unexpected routepackage baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = routepackage["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "RoutePackage layer must preserve all earlier plans")
        check(changed == set(expected) | {routepackage_plan},
              "Unexpected routepackage delta: " + repr(sorted(changed ^ (set(expected) | {routepackage_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "RoutePackage reviewed blob differs: " + p)
        routepackage_receipt = {"routepackage_baseline": anchor,
            "routepackage_source_plan_sha256": hashlib.sha256(routepackage_path.read_bytes()).hexdigest(),
            "routepackage_changed_paths": len(changed)}
        head_tree = previous
    route_receipt = {}
    route_plan = "custom/final52/route-plan.json"
    route_path = ROOT / route_plan
    if route_path.exists():
        route = json.loads(route_path.read_text())
        anchor = "677b51fb28525fa75b6db730bb2e2b6791496126"
        check(route["baseline"] == anchor, "Unexpected route baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = route["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Route layer must preserve all earlier plans")
        check(changed == set(expected) | {route_plan},
              "Unexpected route delta: " + repr(sorted(changed ^ (set(expected) | {route_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Route reviewed blob differs: " + p)
        route_receipt = {"route_baseline": anchor,
            "route_source_plan_sha256": hashlib.sha256(route_path.read_bytes()).hexdigest(),
            "route_changed_paths": len(changed)}
        head_tree = previous
    handoff_receipt = {}
    handoff_plan = "custom/final52/handoff-plan.json"
    handoff_path = ROOT / handoff_plan
    if handoff_path.exists():
        handoff = json.loads(handoff_path.read_text())
        anchor = "66f35e177ff799cc0849c38749aab5473793f84c"
        check(handoff["baseline"] == anchor, "Unexpected handoff baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = handoff["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Handoff layer must preserve all earlier plans")
        check(changed == set(expected) | {handoff_plan},
              "Unexpected handoff delta: " + repr(sorted(changed ^ (set(expected) | {handoff_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Handoff reviewed blob differs: " + p)
        handoff_receipt = {"handoff_baseline": anchor,
            "handoff_source_plan_sha256": hashlib.sha256(handoff_path.read_bytes()).hexdigest(),
            "handoff_changed_paths": len(changed)}
        head_tree = previous
    insertion_receipt = {}
    insertion_plan = "custom/final52/insertion-plan.json"
    insertion_path = ROOT / insertion_plan
    if insertion_path.exists():
        insertion = json.loads(insertion_path.read_text())
        anchor = "9c836cdd14e8c8c727f00afeba43ad8d2ce2ba5a"
        check(insertion["baseline"] == anchor, "Unexpected insertion baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = insertion["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Insertion layer must preserve all earlier plans")
        check(changed == set(expected) | {insertion_plan},
              "Unexpected insertion delta: " + repr(sorted(changed ^ (set(expected) | {insertion_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Insertion reviewed blob differs: " + p)
        insertion_receipt = {"insertion_baseline": anchor,
            "insertion_source_plan_sha256": hashlib.sha256(insertion_path.read_bytes()).hexdigest(),
            "insertion_changed_paths": len(changed)}
        head_tree = previous
    movement_receipt = {}
    movement_plan = "custom/final52/movement-plan.json"
    movement_path = ROOT / movement_plan
    if movement_path.exists():
        movement = json.loads(movement_path.read_text())
        anchor = "424af10571cd1aa90eac17119f0bb60a30e97396"
        check(movement["baseline"] == anchor, "Unexpected movement baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = movement["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Movement layer must preserve all earlier plans")
        check(changed == set(expected) | {movement_plan},
              "Unexpected movement delta: " + repr(sorted(changed ^ (set(expected) | {movement_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Movement reviewed blob differs: " + p)
        movement_receipt = {"movement_baseline": anchor,
            "movement_source_plan_sha256": hashlib.sha256(movement_path.read_bytes()).hexdigest(),
            "movement_changed_paths": len(changed)}
        head_tree = previous
    travel_receipt = {}
    travel_plan = "custom/final52/travel-plan.json"
    travel_path = ROOT / travel_plan
    if travel_path.exists():
        travel = json.loads(travel_path.read_text())
        anchor = "e7fb9f1a876d67ba03c229c45ecd2bc12159b536"
        check(travel["baseline"] == anchor, "Unexpected travel baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = travel["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Travel layer must preserve all earlier plans")
        check(changed == set(expected) | {travel_plan},
              "Unexpected travel delta: " + repr(sorted(changed ^ (set(expected) | {travel_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Travel reviewed blob differs: " + p)
        travel_receipt = {"travel_baseline": anchor,
            "travel_source_plan_sha256": hashlib.sha256(travel_path.read_bytes()).hexdigest(),
            "travel_changed_paths": len(changed)}
        head_tree = previous
    gameplay_receipt = {}
    gameplay_plan = "custom/final52/gameplay-plan.json"
    gameplay_path = ROOT / gameplay_plan
    if gameplay_path.exists():
        gameplay = json.loads(gameplay_path.read_text())
        anchor = "3b6aa9bd74dc85c25fddbf484e1778f998b9aaa8"
        check(gameplay["baseline"] == anchor, "Unexpected gameplay baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = gameplay["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Gameplay layer must preserve all earlier plans")
        check(changed == set(expected) | {gameplay_plan},
              "Unexpected gameplay delta: " + repr(sorted(changed ^ (set(expected) | {gameplay_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Gameplay reviewed blob differs: " + p)
        gameplay_receipt = {"gameplay_baseline": anchor,
            "gameplay_source_plan_sha256": hashlib.sha256(gameplay_path.read_bytes()).hexdigest(),
            "gameplay_changed_paths": len(changed)}
        head_tree = previous
    arrival_receipt = {}
    arrival_plan = "custom/final52/arrival-plan.json"
    arrival_path = ROOT / arrival_plan
    if arrival_path.exists():
        arrival = json.loads(arrival_path.read_text())
        anchor = "bfeee0501f4ea484531368ea45762edd88fe4bb6"
        check(arrival["baseline"] == anchor, "Unexpected arrival baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = arrival["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Arrival layer must preserve all earlier plans")
        check(changed == set(expected) | {arrival_plan},
              "Unexpected arrival delta: " + repr(sorted(changed ^ (set(expected) | {arrival_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Arrival reviewed blob differs: " + p)
        arrival_receipt = {"arrival_baseline": anchor,
            "arrival_source_plan_sha256": hashlib.sha256(arrival_path.read_bytes()).hexdigest(),
            "arrival_changed_paths": len(changed)}
        head_tree = previous
    combat_receipt = {}
    combat_plan = "custom/final52/combat-plan.json"
    combat_path = ROOT / combat_plan
    if combat_path.exists():
        combat = json.loads(combat_path.read_text())
        anchor = "6c2f222cf7adba51981731c5ab0a8d9e0dbda324"
        check(combat["baseline"] == anchor, "Unexpected combat baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = combat["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Combat layer must preserve all earlier plans")
        check(changed == set(expected) | {combat_plan},
              "Unexpected combat delta: " + repr(sorted(changed ^ (set(expected) | {combat_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Combat reviewed blob differs: " + p)
        combat_receipt = {"combat_baseline": anchor,
            "combat_source_plan_sha256": hashlib.sha256(combat_path.read_bytes()).hexdigest(),
            "combat_changed_paths": len(changed)}
        head_tree = previous
    streaming_receipt = {}
    streaming_plan = "custom/final52/streaming-plan.json"
    streaming_path = ROOT / streaming_plan
    if streaming_path.exists():
        streaming = json.loads(streaming_path.read_text())
        anchor = "7d5e080a448fe83e1859062869a064d5ce934037"
        check(streaming["baseline"] == anchor, "Unexpected streaming baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = streaming["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Streaming layer must preserve all earlier plans")
        check(changed == set(expected) | {streaming_plan},
              "Unexpected streaming delta: " + repr(sorted(changed ^ (set(expected) | {streaming_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Streaming reviewed blob differs: " + p)
        streaming_receipt = {"streaming_baseline": anchor,
            "streaming_source_plan_sha256": hashlib.sha256(streaming_path.read_bytes()).hexdigest(),
            "streaming_changed_paths": len(changed)}
        head_tree = previous
    effects_receipt = {}
    effects_plan = "custom/final52/effects-audio-plan.json"
    effects_path = ROOT / effects_plan
    if effects_path.exists():
        effects = json.loads(effects_path.read_text())
        anchor = "18ab49419f18893e0f1e52e8a29202836814fee1"
        check(effects["baseline"] == anchor, "Unexpected effects and audio baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = effects["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Effects and audio layer must preserve all earlier plans")
        check(changed == set(expected) | {effects_plan},
              "Unexpected effects and audio delta: " + repr(sorted(changed ^ (set(expected) | {effects_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Effects and audio reviewed blob differs: " + p)
        effects_receipt = {"effects_audio_baseline": anchor,
            "effects_audio_source_plan_sha256": hashlib.sha256(effects_path.read_bytes()).hexdigest(),
            "effects_audio_changed_paths": len(changed)}
        head_tree = previous
    scene_receipt = {}
    scene_plan = "custom/final52/scene-lua-plan.json"
    scene_path = ROOT / scene_plan
    if scene_path.exists():
        scene = json.loads(scene_path.read_text())
        anchor = "dc7d50f484925247f00f8b4b88674776b4d3cecc"
        check(scene["baseline"] == anchor, "Unexpected scene and Lua baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = scene["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Scene and Lua layer must preserve all earlier plans")
        check(changed == set(expected) | {scene_plan},
              "Unexpected scene and Lua delta: " + repr(sorted(changed ^ (set(expected) | {scene_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Scene and Lua reviewed blob differs: " + p)
        scene_receipt = {"scene_lua_baseline": anchor,
            "scene_lua_source_plan_sha256": hashlib.sha256(scene_path.read_bytes()).hexdigest(),
            "scene_lua_changed_paths": len(changed)}
        head_tree = previous
    cache_receipt = {}
    cache_plan = "custom/final52/occlusion-cache-plan.json"
    cache_path = ROOT / cache_plan
    if cache_path.exists():
        cache = json.loads(cache_path.read_text())
        anchor = "e4fcf9a704888970a2755a20034137c98e5d1e0e"
        check(cache["baseline"] == anchor, "Unexpected occlusion cache baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected = cache["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(not any(p.startswith("custom/final52/") and p.endswith("-plan.json") for p in expected),
              "Occlusion cache layer must preserve all earlier plans")
        check(changed == set(expected) | {cache_plan},
              "Unexpected occlusion cache delta: " + repr(sorted(changed ^ (set(expected) | {cache_plan}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Occlusion cache reviewed blob differs: " + p)
        cache_receipt = {"occlusion_cache_baseline": anchor,
            "occlusion_cache_source_plan_sha256": hashlib.sha256(cache_path.read_bytes()).hexdigest(),
            "occlusion_cache_changed_paths": len(changed)}
        head_tree = previous
    launcher_receipt = {}
    launcher_path = ROOT / "custom/final52/launcher-plan.json"
    if launcher_path.exists():
        launcher = json.loads(launcher_path.read_text())
        anchor = "272880c598bd54c460226afdaa9da7ee55a40d67"
        check(launcher["baseline"] == anchor, "Unexpected launcher baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        check((ROOT / "custom/final52/moc-plan.json").read_bytes()
              == git("show", anchor + ":custom/final52/moc-plan.json"), "Prior MOC plan changed")
        expected = launcher["candidate_blobs"]
        changed = {p for p in set(previous) | set(head_tree) if previous.get(p) != head_tree.get(p)}
        check(changed == set(expected) | {"custom/final52/launcher-plan.json"},
              "Unexpected launcher delta: " + repr(sorted(changed ^ (set(expected) | {"custom/final52/launcher-plan.json"}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (previous.get(p, ("100644", ""))[0], sha),
                  "Launcher reviewed blob differs: " + p)
        launcher_receipt = {"launcher_baseline": anchor,
            "launcher_source_plan_sha256": hashlib.sha256(launcher_path.read_bytes()).hexdigest(),
            "launcher_changed_paths": len(changed)}
        head_tree = previous
    moc_receipt = {}
    moc_path = ROOT / "custom/final52/moc-plan.json"
    if moc_path.exists():
        moc = json.loads(moc_path.read_text())
        baseline = "d05e9350f34edf426d8aeb61c394a395e21228a5"
        check(moc["baseline"] == baseline, "Unexpected optional MOC baseline")
        subprocess.run(["git", "merge-base", "--is-ancestor", baseline, "HEAD"], cwd=ROOT, check=True)
        mbase = tree(baseline)
        check(path.read_bytes() == git("show", baseline + ":custom/final52/source-plan.json"),
              "Stage-one source plan changed")
        changes = {p for p in set(mbase) | set(head_tree) if mbase.get(p) != head_tree.get(p)}
        expected = moc["candidate_blobs"]
        check(changes == set(expected) | {"custom/final52/moc-plan.json"},
              "Unexpected MOC source delta: " + repr(sorted(changes ^ (set(expected) | {"custom/final52/moc-plan.json"}))))
        for p, sha in expected.items():
            check(head_tree.get(p) == (mbase.get(p, ("100644", ""))[0], sha),
                  "MOC reviewed blob differs: " + p)
        moc_receipt = {"moc_baseline": baseline, "moc_source_plan_sha256": hashlib.sha256(moc_path.read_bytes()).hexdigest(),
                       "moc_changed_paths": len(changes)}
        head_tree = mbase
    delta = {p for p in set(merged) | set(head_tree) if merged.get(p) != head_tree.get(p)}
    approved = plan["candidate_blobs"]
    check(delta == set(approved) | {"custom/final52/source-plan.json"},
          "Unexpected post-merge final source delta: " + repr(sorted(delta ^ (set(approved) | {"custom/final52/source-plan.json"}))))
    for p, expected in approved.items():
        check(head_tree.get(p) == (merged.get(p, ("100644", ""))[0], expected),
              "Post-merge reviewed source differs: " + p)
    return {"upstream_final": upstream, "final_merge": merge, "previous_custom": custom,
            "final_upstream_paths": len(upstream_paths), "final_source_plan_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "post_merge_paths": len(delta), **moc_receipt, **launcher_receipt, **cache_receipt, **scene_receipt, **effects_receipt, **streaming_receipt, **combat_receipt, **arrival_receipt, **gameplay_receipt, **travel_receipt, **movement_receipt, **insertion_receipt, **handoff_receipt, **route_receipt, **routepackage_receipt, **pacing_receipt, **p14_receipt, **p15_receipt, **p16_receipt, **p19_receipt, **p24_receipt, **p26_receipt, **p27_receipt}, ours

def run(phase):
    plan = json.loads(PLAN_PATH.read_text())
    base, custom, upstream = (plan[key] for key in ("upstream_rc1", "custom_rc1", "upstream_rc2"))
    commit = git("rev-parse", "HEAD").decode().strip()
    for historical in (base, custom, upstream, plan["merge_commit"]):
        subprocess.run(["git", "merge-base", "--is-ancestor", historical, "HEAD"], cwd=ROOT, check=True)
    check(git("show", "-s", "--format=%P", plan["merge_commit"]).decode().split()
          == ["ad063e67f88412bf9f7120167dfd5550a05947c7", upstream], "Original RC2 merge parents changed")
    for path in ("custom/rc1/source-plan.json", "custom/rc1/source-preservation-inventory.json"):
        check((ROOT/path).read_bytes() == git("show",custom+":"+path), "Historical RC1 source identity changed: "+path)
    old, ours, theirs, final = [tree(x) for x in (base,custom,upstream,"HEAD")]
    head_tree = final
    final52_receipt, ci_candidate = verify_final52(head_tree)
    final = ci_candidate
    ci_base = plan["text_input_ci_base"]
    check(ci_base == "fe205205da5dffa5346a250021ee46ca86915442", "Unexpected text input CI baseline")
    subprocess.run(["git", "merge-base", "--is-ancestor", ci_base, "HEAD"], cwd=ROOT, check=True)
    text_candidate = tree(ci_base)
    ci_changes = plan["reviewed_text_input_ci_blobs"]
    check(set(ci_changes) == {
        "apps/openmw_tests/mwgui/testluauilayout.cpp",
        "custom/town-performance/verify-layout-parity.py",
        "custom/rc2/verify-source.py",
    }, "Unexpected text input CI review scope")
    changed = {p for p in set(ci_candidate) | set(text_candidate)
               if ci_candidate.get(p) != text_candidate.get(p)}
    check(changed == set(ci_changes) | {"custom/rc2/source-plan.json"}, "Unexpected text input CI changes")
    for path, expected in ci_changes.items():
        check(ci_candidate.get(path) == (text_candidate[path][0], expected), "Text input CI file mismatch: " + path)
    prior = json.loads(git("show", ci_base + ":custom/rc2/source-plan.json"))
    check(plan == {**prior, "text_input_ci_base": ci_base, "reviewed_text_input_ci_blobs": ci_changes},
          "Historical text input source plan changed")
    plan = prior
    text_base = plan["text_input_base"]
    check(text_base == "342591ce6b33c01633e5514eb2edf580e504847b", "Unexpected text input cumulative baseline")
    subprocess.run(["git", "merge-base", "--is-ancestor", text_base, "HEAD"], cwd=ROOT, check=True)
    active_candidate = tree(text_base)
    text_changes = plan["reviewed_text_input_blobs"]
    check(set(text_changes) == {
        ".github/workflows/push.yml",
        "apps/openmw/mwbase/environment.hpp",
        "apps/openmw/mwbase/inputmanager.hpp",
        "apps/openmw/mwgui/windowmanagerimp.cpp",
        "apps/openmw/mwinput/inputmanagerimp.cpp",
        "apps/openmw/mwinput/inputmanagerimp.hpp",
        "apps/openmw/mwinput/keyboardmanager.cpp",
        "apps/openmw/mwinput/keyboardmanager.hpp",
        "apps/openmw/mwlua/inputbindings.cpp",
        "apps/openmw_tests/mwgui/testluauilayout.cpp",
        "components/lua_ui/textedit.hpp",
        "components/lua_ui/textinputfocus.hpp",
        "components/misc/textinputkeys.hpp",
        "components/sdlutil/events.hpp",
        "components/sdlutil/sdlinputwrapper.cpp",
        "components/sdlutil/sdlinputwrapper.hpp",
        "custom/text-input-focus/test-ownership.cpp",
        "custom/rc2/verify-source.py",
    }, "Unexpected text input review scope")
    changed = {p for p in set(text_candidate) | set(active_candidate)
               if text_candidate.get(p) != active_candidate.get(p)}
    check(changed == set(text_changes) | {"custom/rc2/source-plan.json"}, "Unexpected text input changes")
    for path, expected in text_changes.items():
        check(text_candidate.get(path) == ("100644", expected), "Text input file mismatch: " + path)
    prior = json.loads(git("show", text_base + ":custom/rc2/source-plan.json"))
    check(plan == {**prior, "text_input_base": text_base, "reviewed_text_input_blobs": text_changes},
          "Historical active-play source plan changed")
    plan = prior
    active_base = plan["active_play_base"]
    check(active_base == "5267d16a7c9171500165ae4de7bbd122174092e4", "Unexpected cumulative startup baseline")
    subprocess.run(["git", "merge-base", "--is-ancestor", active_base, "HEAD"], cwd=ROOT, check=True)
    startup_candidate = tree(active_base)
    active = plan["reviewed_active_play_blobs"]
    check(set(active) == {
        ".github/workflows/push.yml",
        "apps/components_tests/lua/testlua.cpp",
        "apps/openmw/mwlua/magicbindings.cpp",
        "apps/openmw/mwmechanics/activespellreadcache.hpp",
        "apps/openmw/mwmechanics/activespells.hpp",
        "components/lua/luastate.cpp",
        "components/lua/scriptscontainer.cpp",
        "custom/rc2/verify-source.py",
    },
          "Unexpected active play review scope")
    changed = {p for p in set(active_candidate) | set(startup_candidate)
               if active_candidate.get(p) != startup_candidate.get(p)}
    check(changed == set(active) | {"custom/rc2/source-plan.json"}, "Unexpected active play changes")
    for path, expected in active.items():
        check(active_candidate.get(path) == (startup_candidate[path][0], expected), "Active play file mismatch: " + path)
    prior = json.loads(git("show", active_base + ":custom/rc2/source-plan.json"))
    check(plan == {**prior, "active_play_base": active_base, "reviewed_active_play_blobs": active},
          "Historical startup source plan changed")
    plan = prior
    startup_base = plan["startup_timing_base"]
    check(startup_base == "81e17f08d886a9cc2cb8e6089c0e281bc7b03cde", "Unexpected startup timing baseline")
    subprocess.run(["git", "merge-base", "--is-ancestor", startup_base, "HEAD"], cwd=ROOT, check=True)
    final = tree(startup_base)
    startup = plan["reviewed_startup_timing_blobs"]
    check(set(startup) == {
        "apps/openmw/engine.cpp", "apps/openmw/main.cpp", "apps/openmw/options.cpp",
        "apps/openmw/mwworld/worldimp.cpp", "components/diagnostics/startuptiming.hpp",
        "components/esmloader/load.cpp", "components/vfs/manager.cpp", "components/vfs/registerarchives.cpp",
        ".github/workflows/push.yml", "custom/rc2/verify-source.py",
        "custom/cumulative/check-startup.ps1", "custom/rc2/verify-startup-package.py",
        "custom/rc2/startup-package-baseline.json",
    }, "Unexpected startup timing review scope")
    changed = {p for p in set(startup_candidate) | set(final) if startup_candidate.get(p) != final.get(p)}
    check(changed == set(startup) | {"custom/rc2/source-plan.json"}, "Unexpected startup timing changes")
    for path, expected in startup.items():
        check(startup_candidate.get(path, (None, None))[1] == expected, "Startup timing file mismatch: " + path)
    prior = json.loads(git("show", startup_base + ":custom/rc2/source-plan.json"))
    check(plan == {**prior, "startup_timing_base": startup_base, "reviewed_startup_timing_blobs": startup},
          "Historical rig lifetime source plan changed")
    plan = prior
    allowed = set(plan["permitted_migration_paths"])
    # Check every historical gate against the exact compiled Ground Insight tree.
    # Then require the candidate to contain precisely the pinned wind delta.
    # Validate the new loader independently, then check the unchanged historical
    # integrations at their original pinned revisions.
    # Verify the lifetime repair against the exact compiled VFS build. Use that
    # build's original plan and tree for all earlier checks, including its verifier.
    rig_candidate = final
    rig_base = plan["rig_lifetime_base"]
    check(rig_base == "fe4b576807335021f017b312b510f63a89f92b77", "Unexpected rig baseline")
    subprocess.run(["git", "merge-base", "--is-ancestor", rig_base, "HEAD"], cwd=ROOT, check=True)
    vfs_candidate = tree(rig_base)
    rig = plan["reviewed_rig_lifetime_blobs"]
    check(set(rig) == {"components/sceneutil/riggeometry.cpp", "components/sceneutil/riggeometry.hpp",
                       "apps/components_tests/sceneutil/testgpuskinning.cpp", "custom/rc2/verify-source.py"},
          "Unexpected rig lifetime review scope")
    changed = {p for p in set(rig_candidate) | set(vfs_candidate) if rig_candidate.get(p) != vfs_candidate.get(p)}
    check(changed == set(rig) | {"custom/rc2/source-plan.json"}, "Unexpected rig lifetime changes")
    for path, expected in rig.items():
        check(rig_candidate.get(path) == (vfs_candidate[path][0], expected), "Rig file mismatch: " + path)
    prior = json.loads(git("show", rig_base + ":custom/rc2/source-plan.json"))
    check(plan == {**prior, "rig_lifetime_base": rig_base, "reviewed_rig_lifetime_blobs": rig},
          "Historical VFS source plan changed")
    plan = prior
    vfs_base = plan["vfs_startup_base"]
    subprocess.run(["git", "merge-base", "--is-ancestor", vfs_base, "HEAD"], cwd=ROOT, check=True)
    final = tree(vfs_base)
    vfs = plan["reviewed_vfs_startup_blobs"]
    check(set(vfs) == {"components/vfs/registerarchives.cpp", "custom/rc2/verify-source.py"},
          "Unexpected VFS review scope")
    changed = {p for p in set(final) | set(vfs_candidate) if final.get(p) != vfs_candidate.get(p)}
    check(changed == set(vfs) | {"custom/rc2/source-plan.json"}, "Unexpected VFS startup changes")
    for path, expected in vfs.items():
        check(vfs_candidate.get(path) == (final[path][0], expected), "VFS file mismatch: " + path)
    previous_plan = json.loads(git("show", vfs_base + ":custom/rc2/source-plan.json"))
    check(plan == {**previous_plan, "vfs_startup_base": vfs_base, "reviewed_vfs_startup_blobs": vfs},
          "Historical source plan changed")
    swim_candidate = final
    swim = plan.get("reviewed_swim_wake_blobs")
    if swim is not None:
        anchor = plan["swim_wake_base"]
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        final = tree(anchor)
    candidate = final
    wind = plan.get("reviewed_wind_blobs")
    if wind is not None:
        anchor = plan["wind_integration_base"]
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        final = tree(anchor)
    overlaps = set()
    custom_ok = upstream_ok = 0
    violations = []
    for path in set(old)|set(ours)|set(theirs)|set(final):
        a,b,c,d=old.get(path),ours.get(path),theirs.get(path),final.get(path)
        is_custom, is_upstream=b!=a,c!=a
        if is_custom and is_upstream:
            overlaps.add(path)
            if (b or c) and not d:
                violations.append(path+": both-source file lost")
        elif is_custom:
            if d!=b and path not in allowed:
                violations.append(path+": custom-only change discarded")
            else:
                custom_ok+=1
        elif is_upstream:
            if d!=c and path not in allowed:
                violations.append(path+": upstream-only RC2 change discarded")
            else:
                upstream_ok+=1
        elif d!=a and path not in allowed:
            violations.append(path+": unreviewed additional change")
    check(not violations, "Preservation failed: "+repr(violations[:30]))
    for path, expected_blob in plan.get("reviewed_water_blobs", {}).items():
        check(path in allowed and final.get(path, (None, None))[1] == expected_blob,
              "Reviewed water change does not match recorded blob: " + path)
    # Retain all previous gates and pin the exact integration delta.
    if "reviewed_combined_blobs" in plan:
        anchor = plan["combined_integration_base"]
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected_paths = set(plan["reviewed_combined_blobs"]) | set(plan.get("reviewed_ground_insight_blobs", {})) | {
            "custom/rc2/source-plan.json", "custom/rc2/verify-source.py"
        }
        actual_paths = {p for p in set(previous) | set(final) if previous.get(p) != final.get(p)}
        check(actual_paths == expected_paths,
              "Unexpected integration changes: " + repr(sorted(actual_paths ^ expected_paths)))
        for path, expected_blob in plan["reviewed_combined_blobs"].items():
            check(path in allowed and final.get(path, (None, None))[1] == expected_blob,
                  "Combined change does not match reviewed blob: " + path)
    if "reviewed_ground_insight_blobs" in plan:
        anchor = plan["ground_insight_base"]
        subprocess.run(["git", "merge-base", "--is-ancestor", anchor, "HEAD"], cwd=ROOT, check=True)
        previous = tree(anchor)
        expected_paths = set(plan["reviewed_ground_insight_blobs"]) | {
            "custom/rc2/source-plan.json", "custom/rc2/verify-source.py"
        }
        actual_paths = {p for p in set(previous) | set(final) if previous.get(p) != final.get(p)}
        check(actual_paths == expected_paths, "Unexpected Ground Insight changes: " + repr(sorted(actual_paths ^ expected_paths)))
        for path, expected_blob in plan["reviewed_ground_insight_blobs"].items():
            check(path in allowed and final.get(path, (None, None))[1] == expected_blob,
                  "Ground Insight change does not match reviewed blob: " + path)
    check(set(plan["integration_conflict_paths"]) <= overlaps, "Reviewed RC2 collision paths not accounted for")
    if wind is not None:
        expected_paths = set(wind) | {"custom/rc2/source-plan.json"}
        actual_paths = {p for p in set(final) | set(candidate) if final.get(p) != candidate.get(p)}
        check(actual_paths == expected_paths, "Unexpected wind integration changes: " + repr(sorted(actual_paths ^ expected_paths)))
        for path, expected_blob in wind.items():
            check(path in allowed and candidate.get(path, (None, None))[1] == expected_blob,
                  "Wind change does not match reviewed blob: " + path)
        final = candidate
    if swim is not None:
        expected_paths = set(swim) | {"custom/rc2/source-plan.json"}
        actual_paths = {p for p in set(final) | set(swim_candidate) if final.get(p) != swim_candidate.get(p)}
        check(actual_paths == expected_paths, "Unexpected swim wake changes: " + repr(sorted(actual_paths ^ expected_paths)))
        for path, expected_blob in swim.items():
            check(path in allowed and swim_candidate.get(path, (None, None))[1] == expected_blob,
                  "Swim wake change does not match reviewed blob: " + path)
        final = swim_candidate
    final = head_tree
    for path,(mode,sha) in final.items():
        f=ROOT/path
        check(f.is_file() and not f.is_symlink() and git_blob(f.read_bytes())==sha,
              "Source working tree does not match checked out commit: "+path)
    for path in ("files/data/shader_profiles/horror_mod.yaml","components/loadinglistener/gameplayhandoff.hpp","custom/loading-repair/handoff-test.cpp"):
        check(path not in final,"Retired/rejected path reintroduced: "+path)
    combined={
      "apps/openmw/engine.cpp":("mStartupScreen","VFS::registerArchives"),
      "apps/openmw/mwlua/uibindings.cpp":("deferUntilAttached","uiResourceManager()"),
      "components/lua_ui/element.cpp":("resourceManager()","keptAttached"),
      "components/lua_ui/element.hpp":("mChangedLayouts","mResources"),
      "components/lua_ui/widget.cpp":("updateCursor()",),
      "components/vfs/registerarchives.cpp":("Misc::parallelFor","if (listener)")
    }
    for path,markers in combined.items():
        contents=(ROOT/path).read_text(encoding="utf-8")
        for marker in markers:
            check(marker in contents,"RC2/custom behavior missing in "+path+": "+marker)
    report={"schema_version":1,"result":"PASS","phase":phase,"commit":commit,
            "upstream_rc1":base,"custom_rc1":custom,"upstream_rc2":upstream,
            "source_plan_sha256":hashlib.sha256(PLAN_PATH.read_bytes()).hexdigest(),
            "preserved_ancestry_verified":True,"tracked_paths_verified":len(final),
            "custom_only_paths_preserved":custom_ok,"upstream_only_paths_preserved":upstream_ok,
            "reviewed_conflicts":plan["integration_conflict_paths"],"overlap_paths":sorted(overlaps),
            "gameplay_tested":False,"meaning":"Source integrity only; native and in-game tests are separate evidence"}
    if final52_receipt is not None:
        report.update(final52_receipt)
    target="rc2-build-source-manifest.json" if phase=="build" else "rc2-source-manifest.json"
    (ROOT/target).write_text(json.dumps(report,indent=2)+"\n")
    if phase=="build":
        paths=["apps/openmw/mwworld/worldmodel.cpp","apps/openmw/mwworld/worldmodel.hpp"]
        receipt={"commit":commit,"mode":"committed_source","build_time_edits":0,
                 "files":{p:{"mode":final[p][0],"blob":final[p][1]} for p in paths},
                 "postload_waiting_stage":"absent"}
        (ROOT/"loading-repair-source-manifest.json").write_text(json.dumps(receipt,indent=2)+"\n")
        (ROOT/"loading-repair-applied.patch").write_bytes(git("diff",custom,"HEAD","--",*paths))
    print("PASS: custom-only",custom_ok,"upstream-only",upstream_ok,
          "tracked files",len(final),"phase",phase)

if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--phase",choices=("source","build"),default="source")
    run(parser.parse_args().phase)
