"""Require actual native executions for the selected 0.53-to-RC1 backports.

The optional predecessor comparison preserves every prior test identity in every
XML execution record; totals alone cannot establish regression preservation.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET

REQUIRED = {
    "components-tests.xml": [
        "Esm3EsmWriterTest.emitsUnchangedRecordBytesWithoutSeeking",
        "Esm3EsmWriterTest.restartingAfterUnclosedRecordDiscardsPendingBytes",
        "Esm3EsmWriterTest.encodedRecordsMatchOrdinarySerializationAndRecordCounts",
        "Esm3EsmWriterTest.encodedRecordsRejectTruncationAndNestedUse",
        "DetourNavigatorNavMeshDbFileTest.should_commit_into_write_ahead_log",
        "DetourNavigatorNavMeshDbFileTest.should_keep_rollback_journal_while_another_connection_reads",
        "LoadingAsyncListenerTest.changingTheRangeDiscardsProgressFromThePreviousPhase",
        "LoadingAsyncListenerTest.progressReportedAfterANewRangeIsPreserved",
    ],
    "openmw-tests.xml": [
        "MWWorldSafePtrTest.unsetRefNumDoesNotCacheAnUnregisteredObject",
        "MWWorldSafePtrTest.registeredObjectRemainsUsableUntilDestroyed",
        "MWWorldCellRefTest.integerChargeChangesAreIncludedInSavedState",
        "MWWorldCellRefTest.floatingChargeChangesAreIncludedInSavedState",
        "MWWorldCellRefTest.accumulatedChargeUseMarksThePersistedIntegerChange",
        "MWWorldCellRefTest.changedOwnerIsIncludedInSavedState",
        "MWWorldCellRefTest.lockingAtZeroMarksChangedEvenWhenTheLevelDoesNotChange",
        "MWWorldCellRefTest.unlockingAtZeroMarksChangedEvenWhenTheLevelDoesNotChange",
        "MWWorldCellRefTest.lockingAtTheExistingLevelLeavesUnchangedStateClean",
        "MWWorldStoreTest.shouldIndexRefCellsExteriorsFirst",
    ],
}


def read_executed(path):
    result = {}
    root = ET.parse(path).getroot()
    for case in root.iter("testcase"):
        identity = (case.get("classname"), case.get("name"))
        if not all(identity) or identity in result:
            raise ValueError(f"Missing/duplicate identity in {path}: {identity}")
        if (case.get("status"), case.get("result")) != ("run", "completed"):
            raise ValueError(f"Case was not executed to completion in {path}: {identity}")
        if any(case.find(tag) is not None for tag in ("failure", "error", "skipped")):
            raise ValueError(f"Case did not pass in {path}: {identity}")
        result[identity] = case
    if not result:
        raise ValueError(f"No executed test cases in {path}")
    for suite in root.iter():
        if suite.tag in ("testsuites", "testsuite"):
            for field in ("failures", "errors", "disabled", "skipped"):
                if int(suite.get(field, "0")):
                    raise ValueError(f"Nonzero {field} in {path}")
    return result


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify(current, predecessor=None):
    records = {}
    for name, required in REQUIRED.items():
        path = current / name
        cases = read_executed(path)
        actual = {f"{suite}.{test}" for suite, test in cases}
        missing = set(required) - actual
        if missing:
            raise ValueError(f"Required native backport cases missing from {name}: {sorted(missing)}")
        records[name] = {"sha256": digest(path), "executed_cases": len(cases), "required": required}
    comparison = None
    if predecessor is not None:
        sources = sorted(predecessor.glob("*.xml"))
        if not sources:
            raise ValueError("Predecessor contains no XML execution records")
        comparison = {}
        for old in sources:
            new = current / old.name
            previous = read_executed(old)
            now = read_executed(new)
            missing = previous.keys() - now.keys()
            if missing:
                raise ValueError(f"Prior cases removed from {old.name}: {sorted(missing)}")
            comparison[old.name] = {
                "predecessor_sha256": digest(old), "current_sha256": digest(new),
                "preserved_executions": len(previous), "current_executions": len(now),
                "added": [list(identity) for identity in sorted(now.keys() - previous.keys())],
            }
    return {"result": "PASS", "native_records": records, "predecessor_comparison": comparison,
            "gameplay_tested": False, "performance_measured": False,
            "meaning": "Executed native regressions; not an installed-modlist or gameplay benchmark."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--current", type=Path, default=Path("."))
    parser.add_argument("--predecessor", type=Path)
    parser.add_argument("--output", type=Path, default=Path("backport-native-verification.json"))
    args = parser.parse_args()
    report = verify(args.current, args.predecessor)
    report["commit"] = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    print("PASS: required backport cases executed; predecessor comparison:",
          "not requested" if report["predecessor_comparison"] is None else len(report["predecessor_comparison"]))


if __name__ == "__main__":
    main()
