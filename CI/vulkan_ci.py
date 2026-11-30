#!/usr/bin/env python3

import os
import signal
import subprocess
import sys
from pathlib import Path

# Loader, layer and test overrides a runner must not inherit.
OVERRIDES = (
    "OPENMW_TEST_VULKAN_PROFILE",
    "VK_ADD_LAYER_PATH",
    "VK_ICD_FILENAMES",
    "VK_INSTANCE_LAYERS",
    "VK_LAYER_ENABLES",
    "VK_LAYER_PATH",
    "VK_LOADER_DEBUG",
    "VK_LOADER_DRIVERS_DISABLE",
    "VK_LOADER_DRIVERS_SELECT",
    "VK_LOADER_LAYERS_ALLOW",
    "VK_LOADER_LAYERS_DISABLE",
    "VK_LOADER_LAYERS_ENABLE",
)


def lavapipe(folder=Path("/usr/share/vulkan/icd.d")):
    manifests = sorted(path for path in folder.glob("lvp_icd*.json") if path.is_file())
    if len(manifests) != 1:
        raise RuntimeError(f"Expected one Lavapipe ICD, found {len(manifests)}")
    return manifests[0]


def clean_env():
    """The environment without Vulkan overrides or GoogleTest settings."""
    prefixes = ("VK_KHRONOS_VALIDATION_", "GTEST_")
    return {
        name: value for name, value in os.environ.items() if not name.startswith(prefixes) and name not in OVERRIDES
    }


def stop_group(process):
    """Stops the process group; returns its piped output, if any."""
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        return process.communicate(timeout=5)[0]
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        return process.communicate()[0]


def main():
    try:
        print(lavapipe())
    except RuntimeError as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
