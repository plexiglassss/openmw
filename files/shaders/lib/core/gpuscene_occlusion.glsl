#ifndef LIB_CORE_GPUSCENE_OCCLUSION
#define LIB_CORE_GPUSCENE_OCCLUSION

#include "lib/core/passinputs.glsl"

layout(set = 2, binding = OSG_PASS_DEPTH_PYRAMID) uniform sampler2D depthPyramid;

// The caller pushes pyramidLevels.

// Zero maxTexels tests any width; margin widens the rectangle.
bool hiddenBox(mat4 clip, vec3 minimum, vec3 maximum, float maxTexels, vec2 margin)
{
    vec2 rectMin = vec2(1.0);
    vec2 rectMax = vec2(-1.0);
#if @reverseZ
    float nearest = 0.0;
#else
    float nearest = 1.0;
#endif
    for (uint corner = 0u; corner < 8u; ++corner)
    {
        vec3 side = vec3(float(corner & 1u), float((corner >> 1u) & 1u), float((corner >> 2u) & 1u));
        vec4 position = clip * vec4(mix(minimum, maximum, side), 1.0);
        if (position.w <= 0.0)
            return false;
        vec3 ndc = position.xyz / position.w;
        rectMin = min(rectMin, ndc.xy);
        rectMax = max(rectMax, ndc.xy);
#if @reverseZ
        // The view matrix already maps to reversed depth.
        nearest = max(nearest, ndc.z);
#else
        nearest = min(nearest, ndc.z * 0.5 + 0.5);
#endif
    }
    rectMin = clamp(rectMin * 0.5 + 0.5 - margin, 0.0, 1.0);
    rectMax = clamp(rectMax * 0.5 + 0.5 + margin, 0.0, 1.0);
#if __VERSION__ >= 450
    // The pass draws through a negative-height viewport.
    float lowest = 1.0 - rectMax.y;
    rectMax.y = 1.0 - rectMin.y;
    rectMin.y = lowest;
#endif
    vec2 rectTexels = (rectMax - rectMin) * vec2(textureSize(depthPyramid, 0));
    if (maxTexels > 0.0 && any(greaterThanEqual(rectTexels, vec2(maxTexels))))
        return false;
    int level = clamp(
        int(ceil(log2(max(max(rectTexels.x, rectTexels.y), 1.0)))), 0, pyramidLevels - 1);
    ivec2 levelSize = textureSize(depthPyramid, level);
    vec2 baseSize = vec2(textureSize(depthPyramid, 0));
    float divisor = exp2(float(level));
    ivec2 first = clamp(ivec2(floor(rectMin * baseSize / divisor)), ivec2(0), levelSize - 1);
    // Odd source sizes extend the final texel.
    ivec2 last = clamp(ivec2(floor(rectMax * (baseSize + 0.5) / divisor)), ivec2(0), levelSize - 1);
#if @reverseZ
    float occluder = 1.0;
    for (int y = first.y; y <= last.y; ++y)
        for (int x = first.x; x <= last.x; ++x)
            occluder = min(occluder, texelFetch(depthPyramid, ivec2(x, y), level).r);
    return nearest < occluder;
#else
    float occluder = 0.0;
    for (int y = first.y; y <= last.y; ++y)
        for (int x = first.x; x <= last.x; ++x)
            occluder = max(occluder, texelFetch(depthPyramid, ivec2(x, y), level).r);
    return nearest > occluder;
#endif
}

bool hiddenBox(mat4 clip, vec3 minimum, vec3 maximum, float maxTexels)
{
    return hiddenBox(clip, minimum, maximum, maxTexels, vec2(0.0));
}

#endif
