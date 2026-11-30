#version 450

#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "lib/core/layerpack.glsl"

// layers.frag's block, as far as the blocks need.
layout(push_constant) uniform LayerParams
{
    LayerSlots slots;
    uint width;
    uint pixels;
    layout(offset = 20) uint count;
    uint bounds;
}
params;

layout(location = 0) flat out uint layerSample;

// Two triangles: bit one right edge, bit two bottom edge.
const uint LAYER_CORNERS[6] = uint[6](0u, 1u, 2u, 1u, 3u, 2u);

void main()
{
    layerSample = uint(gl_InstanceIndex);
    // Two triangles per block; blocks without stores collapse.
    uint block = uint(gl_VertexIndex) / 6u;
    uint columns = (params.width + 15u) >> LAYER_BLOCK_SHIFT;
    uvec2 low = uvec2(block % columns, block / columns) << LAYER_BLOCK_SHIFT;
    LayerBlocks blocks = layerBlocks(params.slots, params.count, params.pixels);
    if (blocks.flags[layerBlockFlag(low, params.width, params.bounds)] == 0u)
    {
        gl_Position = vec4(-2.0, -2.0, 0.0, 1.0);
        return;
    }
    // Blocks at the edge stop there.
    uvec2 size = uvec2(params.width, params.pixels / params.width);
    uvec2 high = min(low + (1u << LAYER_BLOCK_SHIFT), size);
    uint corner = LAYER_CORNERS[uint(gl_VertexIndex) % 6u];
    vec2 at = vec2((corner & 1u) != 0u ? high.x : low.x, (corner & 2u) != 0u ? high.y : low.y);
    // The pass's flipped viewport puts row zero at y one.
    gl_Position = vec4(2.0 * at.x / float(size.x) - 1.0, 1.0 - 2.0 * at.y / float(size.y), 0.0, 1.0);
}
