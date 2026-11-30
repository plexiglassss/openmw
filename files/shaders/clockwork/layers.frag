#version 450

#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "lib/core/layerpack.glsl"

// Lays each pixel's kept layers over the scene, nearest first.
// lib/core/layers.glsl's block, the depth mode for the side.
layout(push_constant) uniform LayerParams
{
    LayerSlots slots;
    uint width;
    uint pixels;
    // Bit one selects depth only, bit two keeps the slots.
    int depthPixels;
    uint count;
    uint bounds;
    uint samples;
}
params;

layout(location = 0) flat in uint layerSample;

// Blended as source plus destination times its alpha.
layout(location = 0) out vec4 result;

const uint LAYER_MAX = 8u;

void main()
{
    bool depthOnly = (params.depthPixels & 1) != 0;
    // Later blends read them; the next frame empties them.
    bool keep = (params.depthPixels & 2) != 0;
    uvec2 at = uvec2(gl_FragCoord.xy);
    uint pixel = at.y * params.width + at.x;
    // Several invocations may share a pixel; the last empties it.
    LayerMarks marks = layerMarks(params.slots, params.count, params.pixels);
    uint mine = uint(gl_SampleMaskIn[0]);
    if (!depthOnly)
    {
        // Equal samples take the first instance's one result.
        if ((marks.marks[pixel] & LAYER_SPLIT) != 0u)
            mine &= 1u << layerSample;
        else if (layerSample != 0u)
            discard;
        if (mine == 0u)
            discard;
    }
    gl_SampleMask[0] = int(mine);
    LayerDepths depths = layerDepths(params.slots, params.count, params.pixels);
    uint depth = depths.depths[pixel];
    if (depth == 0u && (depthOnly || params.slots.slots[pixel] == LAYER_EMPTY))
        discard;
    uint64_t kept[LAYER_MAX];
    uint count = 0u;
    for (uint i = 0u; !depthOnly && i < min(params.count, LAYER_MAX); ++i)
    {
        uint64_t value = params.slots.slots[i * params.pixels + pixel];
        if (value == LAYER_EMPTY)
            break;
        uint position = count++;
        while (position > 0u && value < kept[position - 1u])
        {
            kept[position] = kept[position - 1u];
            --position;
        }
        kept[position] = value;
    }
    // Only a full stack shed layers into the tails.
    LayerTails tails = layerTails(params.slots, params.count, params.pixels);
    uint64_t shed[2] = uint64_t[2](0ul, 0ul);
    if (count == params.count)
    {
        shed[0] = tails.tails[pixel * 2u];
        shed[1] = tails.tails[pixel * 2u + 1u];
    }
    uint mask = (1u << params.samples) - 1u;
    uint expected = mask;
    if (depth != 0u)
        expected |= mask << 8;
    mine <<= depthOnly ? 8 : 0;
    memoryBarrierBuffer();
    if (((atomicOr(marks.marks[pixel], mine) | mine) & ~(LAYER_SPLIT | LAYER_SLOT_MASK | LAYER_LIMIT_MASK)) == expected)
    {
        memoryBarrierBuffer();
        uint clearCount = depthOnly ? min(params.count, LAYER_MAX) : count;
        bool clearTails = clearCount > 0u && count == params.count;
        if (depthOnly && clearCount > 0u)
            clearTails = params.slots.slots[(clearCount - 1u) * params.pixels + pixel] != LAYER_EMPTY;
        if (clearTails)
        {
            tails.tails[pixel * 2u] = 0ul;
            tails.tails[pixel * 2u + 1u] = 0ul;
        }
        for (uint i = 0u; i < clearCount && !keep; ++i)
            params.slots.slots[i * params.pixels + pixel] = LAYER_EMPTY;
        if (depth != 0u)
            depths.depths[pixel] = 0u;
        marks.marks[pixel] = 0u;
    }
    gl_FragDepth = uintBitsToFloat(depth);
    if (depthOnly)
        return;
    result = vec4(0.0, 0.0, 0.0, 1.0);
    // The fade of the next body behind, once looked up.
    float fade = 0.0;
    bool found = false;
    // Light the present actor's nearer parts let through.
    float through = 1.0;
#if @layerTint
    // Nearer multiplies scale the light of farther layers.
    vec3 tint = vec3(1.0);
#endif
    for (uint i = 0u; i < count; ++i)
    {
        uint high = uint(kept[i] >> 32);
        if ((high & (1u << layerSample)) == 0u)
            continue;
#if @layerTint
        // Its blend already scaled the scene.
        if (layerMultiplies(kept[i]))
        {
            tint *= layerUnpackShared(uint(kept[i]));
            continue;
        }
#endif
        vec4 layer = layerColour(kept[i]);
#if @layerTint
        layer.rgb *= tint;
#endif
        uint kind = high & LAYER_BODY;
        if (kind == LAYER_PART || kind == LAYER_BODY)
        {
            for (uint j = i; !found && j < count; ++j)
            {
                uint next = uint(kept[j] >> 32);
                if ((next & (1u << layerSample)) != 0u && (next & LAYER_BODY) == LAYER_BODY)
                    fade = unpackUnorm4x8(uint(kept[j])).a;
                found = fade > 0.0 || j + 1u == count;
            }
            if (fade > 0.0)
            {
                // Present exactly when its body is, under nearer parts.
                float alpha = min(layer.a / fade, 1.0);
                layer *= through / max(1.0 - fade * (1.0 - through), 1e-6);
                through *= 1.0 - alpha;
            }
            if (kind == LAYER_BODY)
            {
                fade = 0.0;
                found = false;
                through = 1.0;
            }
        }
        result.rgb += result.a * layer.rgb;
        result.a *= 1.0 - layer.a;
    }
    // Shed layers lie behind the kept ones as haze.
    vec4 haze = vec4(uvec4(uint(shed[0]), uint(shed[0] >> 32), uint(shed[1]), uint(shed[1] >> 32)))
        / (LAYER_TAIL_ONE * float(params.samples));
#if @layerTint
    haze.rgb *= tint;
#endif
    float hidden = exp(-haze.a);
    result.rgb += result.a * haze.rgb * (haze.a > 1e-4 ? (1.0 - hidden) / haze.a : 1.0);
    result.a *= hidden;
}
