#ifndef LIB_CORE_LAYERFRONT
#define LIB_CORE_LAYERFRONT

// A plain blend after the composite, under nearer kept layers.
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "lib/core/layerpack.glsl"

#if @layerCoverage == 1
// The mask then holds only samples the depth test kept.
#extension GL_ARB_post_depth_coverage : require
layout(early_fragment_tests) in;
layout(post_depth_coverage) in;
#endif

// lib/core/layers.glsl's block, as far as reads need.
layout(push_constant) uniform LayerFrontParams
{
    LayerSlots slots;
    uint32_t width;
    uint32_t pixels;
    layout(offset = 20) uint32_t count;
}
layerFrontParams;

const uint32_t LAYER_FRONT_MAX = 8u;

// Soft particles cross layers over their existing fade distance.
float frontWeight(uint64_t value, uint32_t depth, uint32_t covered)
{
    uint32_t high = uint32_t(value >> 32);
    if ((high & covered) == 0u)
        return 0.0;
#if @softParticles
    uint32_t bits = 0x3f800000u - ((high >> LAYER_DEPTH_SHIFT) << 10);
    float delta = viewDepth(uintBitsToFloat(bits), near, far) - passViewPos.z;
    float fade = pow(clamp(abs(delta) / (particleSize * 0.33), 0.0, 1.0), 1.30);
    return 0.5 + 0.5 * sign(delta) * fade;
#else
    return (high >> LAYER_DEPTH_SHIFT) < depth ? 1.0 : 0.0;
#endif
}

// The light a kept layer lets through from behind.
vec3 layerThrough(uint64_t value, float weight)
{
    if (layerMultiplies(value))
        return mix(vec3(1.0), layerUnpackShared(uint32_t(value)), weight);
    return vec3(1.0 - layerColour(value).a * weight);
}

// The blend output that puts the kept layers in front.
vec3 layerFront(vec3 colour)
{
    u32vec2 at = u32vec2(gl_FragCoord.xy);
    uint32_t pixel = at.y * layerFrontParams.width + at.x;
    // lib/core/layers.glsl's depth key for this fragment.
    uint32_t bits = min(floatBitsToUint(max(gl_FragCoord.z, 0.0)), 0x3f800000u);
    uint32_t depth = (0x3f800000u - bits) >> 10;
    // One covered sample: per-sample stores repeat a surface.
    uint32_t covered = uint32_t(gl_SampleMaskIn[0]) & 255u;
    covered &= ~covered + 1u;
    uint32_t count = min(layerFrontParams.count, LAYER_FRONT_MAX);
    // No sorted copy: indexed arrays cost GCN sixteen registers.
    vec3 through = vec3(1.0);
#if @layerFront == 1
    vec3 added = vec3(0.0);
#endif
    for (uint32_t i = 0u; i < count; ++i)
    {
        uint64_t value = layerFrontParams.slots.slots[i * layerFrontParams.pixels + pixel];
        if (value == LAYER_EMPTY)
            break;
        float weight = frontWeight(value, depth, covered);
        if (weight == 0.0)
            continue;
        through *= layerThrough(value, weight);
#if @layerFront == 1
        if (layerMultiplies(value))
            continue;
        // Nearer layers dim this one; equal keys keep slot order.
        vec3 nearer = vec3(1.0);
        for (uint32_t j = 0u; j < count; ++j)
        {
            uint64_t other = layerFrontParams.slots.slots[j * layerFrontParams.pixels + pixel];
            if (other == LAYER_EMPTY)
                break;
            if (other < value || (other == value && j < i))
                nearer *= layerThrough(other, frontWeight(other, depth, covered));
        }
        added += nearer * layerColour(value).rgb * weight;
#endif
    }
#if @layerFront == 1
    // Over blending keeps one minus alpha of the nearer light.
    return through * colour + added;
#else
    return through * colour;
#endif
}

#endif
