#!/usr/bin/env python3

import argparse
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


SKIPS = {
    "VulkanAddressTable.a_bound_buffer_reads_back_by_name": {"No address binding reports on this device"},
    "VulkanBreadcrumbs.markers_name_the_last_pass_edge": {"No buffer markers on this device"},
    "VulkanBreadcrumbs.names_past_the_table_as_other_passes": {"No buffer markers on this device"},
    "VulkanBreadcrumbs.draw_marks_name_the_bucket_behind_the_last_marker": {
        "No buffer markers on this device"
    },
    "VulkanFrame.times_one_pair": {"The device has no timestamp queries"},
    "VulkanFrame.continues_after_the_previous_pair": {"The device has no timestamp queries"},
    "VulkanFrame.labels_a_recorded_scope": {"The device has no timestamp queries"},
    "VulkanPipelineCache.merges_what_another_cache_saved": {"The driver reports no cache hits"},
    "VulkanPipelineCache.counts_creation_feedback": {"The driver reports no cache hits"},
    "VulkanPipelineCache.keeps_its_own_save_past_the_limit": {"The driver keeps no pipelines in the cache"},
    "VulkanPipelineCache.keeps_a_file_it_hits_past_the_limit": {"The driver reports no cache hits"},
    "VulkanDevice.picks_one_device_for_both": {"One entry has no device here"},
    "VulkanDeviceProfile.round_trips_through_the_profiles_layer": {
        "The Profiles layer is not installed"
    },
    "VulkanImages.decodes_blocks_the_device_does_not_sample": {"The Profiles layer is not installed"},
    # GPU-AV in the 1.4.313 layer caps this limit on Lavapipe.
    "VulkanLayers.gpu_mode_reaches_the_layer": {
        "No device runs vulkan 1.3; device 0 lacks maxUpdateAfterBindDescriptorsInAllPools 16384 (has 32)"
    },
    "VulkanLayers.a_profile_constrains_what_the_probe_reads": {
        "No Vulkan device",
        "The Profiles layer is not installed",
    },
    "VulkanLayers.the_floor_refuses_a_push_descriptor": {
        "No Vulkan device",
        "The Profiles layer is not installed",
    },
    "VulkanRenderPasses.resolves_multisampled_attachments": {
        "No multisampling",
        "Depth format unsupported",
        "No depth resolve",
    },
    "VulkanRenderPasses.stores_depth_and_stencil": {"Depth stencil format unsupported"},
    "MWRenderGpuSceneVk.resolves_an_edge_between_its_samples": {"No standard 4x pattern"},
    "MWRenderGpuSceneVk.resolves_depth_to_its_sample_zero": {"No standard 4x pattern"},
    "MWRenderGpuSceneVk.draws_line_polygons_as_their_edges": {"no fillModeNonSolid"},
    "MWRenderGpuSceneVk.draws_the_scene_as_edges_in_wireframe": {"no fillModeNonSolid"},
    "MWRenderGpuSceneVk.clamps_a_bucket_beyond_the_far_plane": {"no depthClamp"},
    "MWRenderGpuSceneVk.bounds_clusters_by_every_sample": {"No sampled 4x depth"},
    "MWRenderGpuSceneVk.gi_views_select_sources": {"The raw bounce needs voxel tracing"},
    "MWRenderGpuSceneVk.spreads_the_voxel_bounce_across_groups": {"the voxel bounce needs a discrete GPU"},
    "MWRenderGpuSceneVk.traces_a_shared_world_point_once": {"the voxel bounce needs a discrete GPU"},
    "MWRenderGpuSceneVk.steadies_the_voxel_bounce_on_a_small_surface": {"the voxel bounce needs a discrete GPU"},
    "MWRenderGpuSceneVk.tints_the_cube_bounce_with_the_wall": {"Only discrete GPUs keep the voxels"},
    "MWRenderGpuSceneVk.returns_sunlight_from_a_floor_to_a_wall": {"Only discrete GPUs keep the voxels"},
    "MWRenderGpuSceneVk.tints_the_sun_bounce_with_the_floor": {"Only discrete GPUs keep the voxels"},
    "MWRenderGpuSceneVk.tints_sun_cells_under_water": {"Only discrete GPUs keep the colour cells"},
    "MWRenderGpuSceneVk.adds_particle_light": {"Only discrete GPUs keep the voxels"},
    "MWRenderGpuSceneVk.returns_glow_from_a_floor_to_a_wall": {"Only discrete GPUs keep the voxels"},
    "MWRenderGpuSceneVk.fades_the_sun_bounce_smoothly_with_distance": {"Only discrete GPUs keep the voxels"},
    "MWGuiLoadingScreenTest.shownLoadReturnsFreedHeap": {"Sanitizers replace the glibc heap"},
}

ATOMICS = {
    "MWRenderGpuSceneVk.composites_crossing_layers_whichever_draws_first",
    "MWRenderGpuSceneVk.keeps_a_single_layer_as_blending_drew_it",
    "MWRenderGpuSceneVk.layers_a_deep_stack_within_its_tail_error",
    "MWRenderGpuSceneVk.keeps_crossing_layers_at_every_sample_count",
    "MWRenderGpuSceneVk.keeps_blended_light_past_one",
    "MWRenderGpuSceneVk.draws_later_bins_over_the_layers",
}
for test in ATOMICS:
    SKIPS[test] = {"No 64-bit fragment atomics"}

IDS = {
    "VulkanDevice.reports_a_lost_device_once": {"VUID-vkGetDeviceFaultInfoEXT-device-07336"},
    "VulkanLayers.core_mode_runs_the_stateless_checks": {"VUID-VkBufferCreateInfo-sType-sType"},
    "VulkanLayers.sync_mode_finds_a_hazard": {"SYNC-HAZARD-WRITE-AFTER-WRITE"},
    "VulkanLayers.gpu_mode_reaches_the_layer": {
        "VALIDATION-SETTINGS",
        "WARNING-Setting-Limit-Adjusted",
        "WARNING-GPU-Assisted-Validation",
    },
    "VulkanLayers.the_floor_refuses_a_push_descriptor": {
        "VUID-VkDescriptorSetLayoutCreateInfo-flags-parameter",
        "VUID-VkDescriptorSetLayoutCreateInfo-flags-10354",
        "VUID-VkDescriptorSetLayoutCreateInfo-flags-00281",
    },
}

WARNINGS = {
    "Undefined-Value-ShaderOutputNotConsumed-DynamicRendering",
    "WARNING-Shader-OutputNotConsumed",
}

WITNESSES = {
    "VulkanDevice.creates_an_instance",
    "MWRenderGpuSceneVk.lays_the_opaque_depth_down_before_shading",
}


def test_name(case):
    suite = case.get("classname", "")
    return f"{suite}.{case.get('name', '')}"


def skip_text(case):
    skipped = case.find("skipped")
    if skipped is None:
        return None
    lines = (skipped.get("message") or skipped.text or "").strip().splitlines()
    return lines[-1] if lines else ""


def skip_allowed(name, text):
    if text in SKIPS.get(name, set()):
        return True
    return name == "VulkanDevice.meets_the_requirements_of_1_4" and text.startswith(
        "No device runs vulkan 1.4"
    )


def read_cases(path):
    try:
        root = ET.parse(path).getroot()
    except (OSError, ET.ParseError) as error:
        raise ValueError(f"Unreadable XML: {path.name}") from error
    return list(root.iter("testcase"))


def check_cases(cases, errors, seen):
    if not cases:
        errors.append("Test XML is empty")
        return
    for case in cases:
        name = test_name(case)
        seen[name] = case
        if case.find("failure") is not None or case.find("error") is not None:
            errors.append(f"Failed test: {name}")
        skipped = skip_text(case)
        status = case.get("status", "run")
        result = case.get("result", "completed")
        if skipped is None and (status != "run" or result != "completed"):
            errors.append(f"Test did not run: {name}")
        if skipped is not None and not skip_allowed(name, skipped):
            errors.append(f"Unexpected skip: {name}: {skipped}")


def check_runs(folder, errors):
    path = folder / "runner.json"
    try:
        runs = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError("Unreadable runner result") from error
    records = runs.get("runs", [])
    names = {run.get("name") for run in records}
    for name in ("components", "openmw"):
        if name not in names:
            errors.append(f"Missing run: {name}")
    for run in records:
        if run.get("timed_out"):
            errors.append(f"Timed out: {run.get('name', 'suite')}")
        if run.get("returncode") != 0:
            errors.append(f"Bad exit: {run.get('name', 'suite')}")


def scan_log(path, errors):
    current = None
    run = re.compile(r"^\[ RUN      \] (\S+)")
    done = re.compile(r"^\[\s+(?:OK|FAILED|SKIPPED)\s+\]")
    identity = re.compile(r"(?:^|\]\s+)Vulkan ([^\s:]+):")
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as error:
        raise ValueError(f"Unreadable log: {path.name}") from error
    for line in lines:
        match = run.match(line)
        if match:
            current = match.group(1)
        ids = set(identity.findall(line))
        if "Vulkan :" in line:
            ids.add("UNNAMED")
        if "Validation Error:" in line and not ids:
            ids.add("Validation Error")
        for message in ids:
            if message in WARNINGS:
                continue
            if message not in IDS.get(current, set()):
                errors.append(f"Validation error: {current or 'startup'}: {message}")
        if done.match(line):
            current = None


def check_folder(folder):
    errors = []
    seen = {}
    check_runs(folder, errors)
    for name in ("components", "openmw"):
        check_cases(read_cases(folder / f"{name}.xml"), errors, seen)
        scan_log(folder / f"{name}.log", errors)
    for witness in WITNESSES:
        case = seen.get(witness)
        if case is None or skip_text(case) is not None:
            errors.append(f"Missing witness: {witness}")
    permutations = [
        case for name, case in seen.items() if "SpirvPermutations" in name and skip_text(case) is None
    ]
    if len(permutations) < 2:
        errors.append("Missing SPIR-V permutations")
    return errors


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", required=True, type=Path)
    args = parser.parse_args()
    try:
        errors = check_folder(args.input)
    except ValueError as error:
        errors = [str(error)]
    if errors:
        for error in errors:
            print(error, file=sys.stderr)
        return 1
    print("Vulkan test results passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
