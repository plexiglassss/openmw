#!/usr/bin/env python3
"""Record the reviewed staged renderer migration without changing historical gates.

Run only after reviewing and staging the complete candidate source. This prepares
the ordinary RC1 source plan; custom/rc1/verify-source.py still verifies the actual
committed tree, ancestry, working bytes and every recorded delta in CI.
"""

import argparse
import copy
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PLAN = "custom/rc1/source-plan.json"
BASE = "7bc8fd3da202238dc9a4873b4c8a5f1120aaf481"
DONOR = "c5e5a9a6362c35512823884753d2d5284af204fa"
DONOR_BASE = "baf128a7a8da7b64dbf39aaf6f949b8a5b143de0"


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT)


def tree(revision):
    result = {}
    for row in git("ls-tree", "-r", "-z", revision).split(b"\0"):
        if not row:
            continue
        metadata, path = row.split(b"\t", 1)
        mode, kind, identity = metadata.decode().split()
        if kind != "blob":
            raise ValueError("Unsupported staged entry: " + path.decode())
        result[path.decode()] = {"mode": mode, "blob": identity}
    return result


def purpose(path):
    if path == PLAN:
        return "Record exact reviewed source identities; keep the existing verifier and all historical baselines."
    if path == "custom/cell-streaming/verify-tests.py":
        return "Require all twelve canonical shader test identities and the seven reviewed renderer additions, retaining raw execution records, exact other suite counts and completed-case assertions."
    if path == "custom/combined-performance/tests/verify-rendering-profile.py":
        return "Keep byte-exact shader verification by default; allow explicitly requested CRLF/LF-only checkout equivalence with both raw hashes recorded, retaining all source, resource and native-case assertions."
    if path.startswith((".github/workflows/", "CI/", "custom/vulkan/")):
        return "Build and verify the separate opt-in Vulkan engine, preserve cumulative execution modes, and require named native tests to execute without skips."
    if path.startswith("custom/loading-frame-copy/"):
        return "Adapt the production-extraction fixture to the native frame hooks while retaining both OpenGL negative controls."
    if path == "custom/terrain-preparation/test-chunks.py":
        return "Include the production wrapped-terrain lookup in the existing extracted cache fixture; retain concurrency, cancellation, retry and fallback checks and verify wrapped template reuse."
    if path == "custom/performance-tests/test-streaming-paths.py":
        return "Extend counted interfaces for pending terrain and native preparation, execute the new routing, and retain all existing traversal, invalidation, cancellation and publication assertions."
    if path == "custom/performance-tests/test-loading-progress.py":
        return "Represent injected frame submission and frozen native loading in the production-body fixture while retaining all admission, widget-write, input, OpenGL service and compile-budget assertions."
    if path == "scripts/test_location_rendering_shaders.py":
        return "Select the actual OpenGL GLSL 120 entry in the shared shader fixture; retain every original location-profile link and GPU-skinning case."
    if path == "custom/performance-tests/verify-loading-quality.py":
        return "Bind the authorized renderer hook adaptation to exact source bytes while retaining Reporter, OpenGL service, progress, admission and save preservation checks."
    if path.endswith("CMakeLists.txt") or path.startswith(("cmake/", "extern/")):
        return "Add conditional Vulkan dependencies and source registration while retaining LuaJIT/sol and all cumulative native suites."
    if path.startswith(("apps/components_tests/", "apps/openmw_tests/", "components/testing/")):
        return "Exercise the native renderer and preserved host behavior with explicit capability fixtures; keep prior tests registered."
    if path.startswith("files/shaders/"):
        return "Compile the native SPIR-V path and preserve custom profile, authored-map and OpenGL shader semantics."
    if path.startswith(("apps/launcher/", "components/settings/")) or path == "files/settings-default.cfg":
        return "Expose explicit renderer selection and optional renderer controls while preserving all existing setting values and Lua settings."
    if path.startswith(("files/data/", "files/lang/", "files/licenses/", "docs/")):
        return "Supply renderer resources, translations, licenses or documentation without importing the donor Lua/UI rewrite."
    if path.startswith("apps/openmw/"):
        return "Integrate native rendering into the existing engine, loading, scene and UI lifecycles while preserving custom host, Lua, save and readiness behavior."
    if path.startswith("components/"):
        return "Add renderer support while retaining custom worker cancellation, resource, terrain, lighting-profile and OpenGL behavior."
    raise ValueError("No reviewed migration purpose for path: " + path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-plan", required=True, type=Path)
    parser.add_argument("--review-output", required=True, type=Path)
    args = parser.parse_args()
    subprocess.run(["git", "merge-base", "--is-ancestor", BASE, "HEAD"], cwd=ROOT, check=True)
    if git("ls-files", "-u").strip():
        raise ValueError("Resolve all conflicts before recording the source snapshot")
    unstaged = set(git("diff", "--name-only").decode().splitlines()) - {PLAN}
    if unstaged:
        raise ValueError("Review and stage all source edits first: " + ", ".join(sorted(unstaged)))
    candidate_tree = git("write-tree").decode().strip()
    prior = tree(BASE)
    actual = tree(candidate_tree)
    original_plan = json.loads(git("show", BASE + ":" + PLAN))
    plan = copy.deepcopy(original_plan)
    official = tree(plan["upstream_rc1"])
    changed = {path for path in prior.keys() | actual.keys() if prior.get(path) != actual.get(path)}
    immutable_prefixes = ("apps/openmw/mwlua/", "apps/openmw/mwstate/", "components/lua/",
                          "components/lua_ui/", "extern/sol3/", "files/data/scripts/")
    immutable_paths = {"components/esm3/aisequence.cpp", "components/settings/categories/lua.hpp",
                       "custom/rc1/verify-source.py", "custom/rc1/source-preservation-inventory.json"}
    forbidden = sorted(path for path in changed if path.startswith(immutable_prefixes)
                       or path in immutable_paths
                       or (path.startswith("custom/") and path.endswith("source-plan.json") and path != PLAN))
    if forbidden:
        raise ValueError("Protected host or historical gate changed: " + ", ".join(forbidden))

    review = []
    for path in sorted(changed - {PLAN}):
        review.append({"path": path, "accepted_custom": prior.get(path), "candidate": actual.get(path),
                       "purpose": purpose(path)})
    for path, row in plan["cumulative_path_coverage"].items():
        if path in plan["intentional_retirements"]:
            if path in actual:
                raise ValueError("An intentionally retired profile returned: " + path)
            continue
        if path not in actual:
            raise ValueError("A cumulative feature path was removed: " + path)
        row["ported"] = actual[path]
        row["status"] = "exactly_retained" if row["cumulative"] == actual[path] else "adapted_for_rc1"
    delta = {path for path in official.keys() | actual.keys() if official.get(path) != actual.get(path)} - {PLAN}
    changes = {}
    for path in sorted(delta):
        previous = original_plan["changes"].get(path)
        explanation = previous["purpose"] if previous else ""
        if path in changed:
            explanation = (explanation + " " if explanation else "") + "2026-11-30 Vulkan migration: " + purpose(path)
        if not explanation:
            raise ValueError("Unexplained candidate delta: " + path)
        changes[path] = {"upstream": official.get(path), "ported": actual.get(path), "purpose": explanation}
    plan["changes"] = changes
    plan["native_vulkan_migration"] = {
        "accepted_custom_baseline": BASE,
        "donor_repository": "https://gitlab.com/OursCodeur/openmw",
        "donor_branch": "clockwork-alpha", "donor_commit": DONOR, "donor_common_base": DONOR_BASE,
        "scope": "Renderer-only transplant into the custom host; donor Luau, Lua/UI rewrite and save-state changes excluded.",
        "default_renderer": "opengl",
        "new_appearance_groups": "Lighting, particles, weather and shadow upgrades require explicit opt-in; existing shader-water choices remain effective.",
        "runtime_gate": "custom/vulkan/required-runtime-tests.json",
        "cumulative_gate": ".github/workflows/push.yml",
        "meaning": "Exact source identity and scoped migration provenance only; compilation, native runtime and copied-save gameplay evidence are separate.",
    }
    args.output_plan.parent.mkdir(parents=True, exist_ok=True)
    args.output_plan.write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
    result = {
        "result": "SOURCE_EXPECTATIONS_PREPARED", "accepted_custom_baseline": BASE,
        "staged_tree_before_plan_update": candidate_tree, "migration_paths": review,
        "preserved_historical_heads": len(plan["preserved_heads"]),
        "cumulative_paths_recorded": len(plan["cumulative_path_coverage"]),
        "official_rc1_delta_paths": len(changes),
        "required_next_step": "Review and stage the generated plan, commit the source snapshot, then execute the unchanged RC1 verifier and all cumulative/native gates.",
        "native_or_gameplay_acceptance": False,
    }
    args.review_output.parent.mkdir(parents=True, exist_ok=True)
    args.review_output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(f"Prepared {len(changes)} exact RC1 deltas and {len(review)} scoped migration paths; runtime acceptance remains separate.")


if __name__ == "__main__":
    main()
