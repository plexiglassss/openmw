#ifndef LIB_LIGHT_SLOTMASK
#define LIB_LIGHT_SLOTMASK

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

const int sLocalSlots = @localShadowSlots;

/// Mirrors SlotData in components/sceneutil/localshadows.hpp.
struct LocalShadowSlot
{
    mat4 matrix;
    vec4 projection;
    vec4 volume;
    vec4 anchor;
    vec4 rect;
    vec4 light;
    vec4 attenuation;
    vec4 color;
    vec4 weight;
    vec4 floorGrid[2];
    uvec4 floorCells[4];
    vec4 world;
};

layout(std430, set = 0, binding = 24) restrict readonly buffer localShadowSSBO
{
    LocalShadowSlot localShadowSlots[];
};

// Draw stages may not write storage buffers.
#if @lightCullWrite
#define OPENMW_SLOT_ACCESS
#else
#define OPENMW_SLOT_ACCESS readonly
#endif

/// Planes a slot's receiver volume takes.
const uint sSlotPlanes = 6u;
// Slot planes, then a mask per cluster.
const uint sSlotHead = uint(sLocalSlots) * sSlotPlanes * 4u;

layout(std430, set = 0, binding = 31) restrict OPENMW_SLOT_ACCESS buffer slotGridSSBO
{
    uint slotGrid[];
};

// Tiles outside the grid reach every slot.
uint slotGridAt(int tile)
{
    uint at = sSlotHead + uint(tile);
    if (tile < 0 || at >= uint(slotGrid.length()))
        return 0u;
    return slotGrid[at];
}

#endif

#endif
