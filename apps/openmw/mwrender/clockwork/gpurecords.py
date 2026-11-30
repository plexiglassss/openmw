"""Writes C++ copies of GLSL push blocks: gpurecords.py SHADERS out.hpp"""

import re
import sys
from pathlib import Path

# C++ name and the shader declaring its push block.
RECORDS = [
    ("CommandParams", "compatibility/gpuscene_commands.comp"),
    ("SlotMaskParams", "core/lighting/slots.comp"),
    ("ParticleParams", "compatibility/gpuscene_particles.comp"),
    ("PoseParams", "compatibility/gpuscene_pose.comp"),
    ("LayerParams", "lib/core/layers.glsl"),
    ("HeatParams", "clockwork/heat.frag"),
    ("CullParams", "compatibility/gpuscene_cull.comp"),
    ("DownsampleParams", "compatibility/gpuscene_downsample.comp"),
    ("SunParams", "compatibility/gpuscene_sun.comp"),
    ("AmbientBlurParams", "compatibility/gpuscene_ambientblur.comp"),
    ("WorldRoomParams", "compatibility/gpuscene_worldroom.comp"),
    ("WorldBoundsParams", "compatibility/gpuscene_worldbounds.comp"),
    ("LightBoundParams", "core/lighting/bound.comp"),
    ("PackParams", "compatibility/gpuscene_slabpack.comp"),
    ("ClusterBuildParams", "core/lighting/cluster.comp"),
    ("LightCullParams", "core/lighting/cull.comp"),
    ("SkinParams", "compatibility/gpuscene_skin.comp"),
    ("RaycastParams", "compatibility/gpuscene_raycast.comp"),
    ("AmbientParams", "compatibility/gpuscene_ambient.comp"),
    ("SlotShadeParams", "compatibility/gpuscene_slotshade.comp"),
    ("FogLightParams", "compatibility/gpuscene_fogfill.comp"),
]
# C++ element, element count and std430 alignment.
TYPES = {
    "uint": ("std::uint32_t", 1, 4),
    "uint32_t": ("std::uint32_t", 1, 4),
    "bool": ("std::uint32_t", 1, 4),
    "int": ("std::int32_t", 1, 4),
    "float": ("float", 1, 4),
    "vec2": ("float", 2, 8),
    "vec3": ("float", 3, 16),
    "vec4": ("float", 4, 16),
    "uvec2": ("std::uint32_t", 2, 8),
    "uvec4": ("std::uint32_t", 4, 16),
    "mat4": ("float", 16, 16),
}

shaders = "".join(path.read_text("utf-8") for path in Path(sys.argv[1]).rglob("*.*"))
references = set(re.findall(r"buffer_reference[^)]*\)[\w\s]*?\bbuffer\s+(\w+)", shaders))
out = ["#include <cstdint>\n\n#include <vulkan/vulkan_core.h>\n\nnamespace MWRender::GpuRecords\n{"]
for record, path in RECORDS:
    text = re.sub(r"//[^\n]*", "", Path(sys.argv[1], path).read_text("utf-8"))
    body = re.search(r"layout\(push_constant\)[^{]*\{([^}]*)\}", text).group(1)
    # Variants may drop members; the record keeps every one.
    body = re.sub(r"#(if|endif)[^\n]*", "", body)
    if "layout(" in body or "#" in body:
        sys.exit(f"{path}: explicit offsets or alternatives in the push block")
    out.append(f"    struct {record}\n    {{")
    offset = 0
    for kind, member, count in re.findall(r"(\w+)\s+(\w+)\s*(?:\[(\w+)\])?\s*;", body):
        if kind not in TYPES and kind not in references:
            sys.exit(f"{path}: no C++ type for {kind}")
        element, width, align = TYPES.get(kind, ("VkDeviceAddress", 1, 8))
        size = 8 if element == "VkDeviceAddress" else 4
        start = -(-offset // align) * align
        if start != offset:
            out.append(f"        std::uint32_t mPad{offset}[{(start - offset) // 4}];")
        # Array elements start on their alignment.
        total = (-(-width * size // align) * align // size if count else width) * int(count or 1)
        out.append(f"        {element} m{member[0].upper()}{member[1:]}{f'[{total}]' if total > 1 else ''};")
        offset = start + total * size
    out.append("    };")
out.append("}")
text = "\n".join(out) + "\n"
# Shader edits elsewhere keep the header's time stamp.
if not Path(sys.argv[2]).exists() or Path(sys.argv[2]).read_text("utf-8") != text:
    Path(sys.argv[2]).write_text(text, "utf-8")
