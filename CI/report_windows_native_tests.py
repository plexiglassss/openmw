#!/usr/bin/env python3
"""Record native execution separately from Vulkan GPU availability on hosted runners."""

import argparse
import json
import os
import xml.etree.ElementTree as ET
from pathlib import Path


GPU_WITNESSES = {
    "VulkanDevice.creates_an_instance",
    "MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading",
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--vulkan", action="store_true")
    args = parser.parse_args()
    result = {
        "vulkan_compiled": args.vulkan,
        "reports": [],
        "completed": 0,
        "skipped": 0,
        "failures": 0,
        "disabled": 0,
        "errors": [],
        "completed_gpu_witnesses": [],
        "runtime_validation_claim": "not_claimed",
    }
    completed_names = set()
    for name in ("components-tests.xml", "openmw-tests.xml"):
        path = args.build / name
        try:
            report = ET.parse(path).getroot()
            cases = list(report.iter("testcase"))
            if not cases or len(cases) != int(report.get("tests", "0")):
                raise ValueError("empty or incomplete testcase list")
            seen = set()
            counts = {"completed": 0, "skipped": 0, "failures": 0, "disabled": 0}
            for case in cases:
                identity = f"{case.get('classname', '')}.{case.get('name', '')}"
                if identity in seen:
                    raise ValueError(f"duplicate testcase: {identity}")
                seen.add(identity)
                if case.find("failure") is not None or case.find("error") is not None:
                    counts["failures"] += 1
                elif case.find("skipped") is not None or case.get("result") == "skipped":
                    counts["skipped"] += 1
                elif case.get("status") == "notrun" or case.get("result") == "suppressed":
                    counts["disabled"] += 1
                elif case.get("status") == "run" and case.get("result") in (None, "completed"):
                    counts["completed"] += 1
                    completed_names.add(identity)
                else:
                    raise ValueError(f"unrecognized execution status: {identity}")
            result["reports"].append({"file": name, "tests": len(cases), **counts})
            for key, value in counts.items():
                result[key] += value
            if int(report.get("errors", "0")):
                raise ValueError("native test runner reported errors")
        except (OSError, ET.ParseError, ValueError) as error:
            result["errors"].append(f"{name}: {error}")
    result["completed_gpu_witnesses"] = sorted(completed_names & GPU_WITNESSES)
    result["gpu_witnesses_complete"] = args.vulkan and GPU_WITNESSES <= completed_names
    result["native_execution_passed"] = not result["errors"] and result["failures"] == 0
    args.build.mkdir(parents=True, exist_ok=True)
    (args.build / "native-execution-summary.json").write_text(
        json.dumps(result, indent=2) + "\n", encoding="utf-8"
    )
    summary = (
        "### Native Windows execution\n\n"
        f"Completed: {result['completed']}; skipped: {result['skipped']}; "
        f"disabled: {result['disabled']}; failed: {result['failures']}.\n\n"
    )
    if args.vulkan:
        summary += (
            f"Vulkan GPU witnesses completed: {result['gpu_witnesses_complete']}. "
            "A compiled backend or skipped device tests do not establish rendering success. "
            "Full Vulkan validation and copied-save playthrough checks remain separate gates.\n"
        )
    if result["errors"]:
        summary += "\n" + "\n".join(result["errors"]) + "\n"
    print(summary)
    if path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with Path(path).open("a", encoding="utf-8") as stream:
            stream.write(summary)
    return 0 if result["native_execution_passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
