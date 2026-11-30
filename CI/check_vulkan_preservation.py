#!/usr/bin/env python3
"""Require named preservation tests in addition to the donor's strict Vulkan checks."""

import argparse
import json
import os
import xml.etree.ElementTree as ET
from pathlib import Path

import check_vulkan_tests


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument(
        "--required", type=Path,
        default=Path(__file__).resolve().parents[1] / "custom/vulkan/required-runtime-tests.json",
    )
    args = parser.parse_args()
    manifest = json.loads(args.required.read_text(encoding="utf-8"))
    required = manifest["required_tests"]
    if manifest["schema_version"] != 1 or not required or len(required) != len(set(required)):
        raise ValueError("Invalid required-test manifest")
    errors = []
    try:
        errors.extend(check_vulkan_tests.check_folder(args.input))
    except ValueError as error:
        errors.append(str(error))
    seen = {}
    for name in ("components.xml", "openmw.xml"):
        try:
            root = ET.parse(args.input / name).getroot()
            cases = list(root.iter("testcase"))
            if not cases or len(cases) != int(root.get("tests", "0")):
                errors.append(f"Incomplete native XML: {name}")
            for case in cases:
                identity = check_vulkan_tests.test_name(case)
                if identity in seen:
                    errors.append(f"Duplicate native testcase: {identity}")
                seen[identity] = case
        except (OSError, ET.ParseError, ValueError) as error:
            errors.append(f"Cannot read {name}: {error}")
    completed = []
    surfaces = {}
    for identity in required:
        case = seen.get(identity)
        if case is None:
            errors.append(f"Missing required native test: {identity}")
            continue
        if (case.get("status") != "run" or case.get("result") != "completed"
                or case.find("skipped") is not None or case.find("failure") is not None
                or case.find("error") is not None):
            errors.append(f"Required native test did not complete successfully: {identity}")
            continue
        completed.append(identity)
        for prop in case.findall("properties/property"):
            if prop.get("name") == "swapchain_surface":
                surfaces[identity] = prop.get("value")
    if os.environ.get("OPENMW_TEST_SWAPCHAIN_WINDOW") == "1":
        for identity in required:
            if identity.startswith("VulkanSwapchain.") and not surfaces.get(identity, "").startswith("SDL/"):
                errors.append(f"Required real-window surface was not recorded: {identity}")
    result = {
        "result": "PASS" if not errors else "FAIL",
        "required_tests": required,
        "completed_required_tests": completed,
        "swapchain_surfaces": surfaces,
        "errors": errors,
        "meaning": "Native test execution and validation-layer evidence; separate copied-save gameplay checks are still required.",
    }
    args.input.mkdir(parents=True, exist_ok=True)
    (args.input / "preservation.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    for error in errors:
        print(error)
    print(f"Required Vulkan preservation tests completed: {len(completed)}/{len(required)}; {result['result']}")
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
