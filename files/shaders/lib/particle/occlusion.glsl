#ifndef LIB_PARTICLE_OCCLUSION
#define LIB_PARTICLE_OCCLUSION

#if __VERSION__ >= 450
float orthoDepthTap(sampler2D depthMap, ivec2 coord, ivec2 size)
{
    if (any(lessThan(coord, ivec2(0))) || any(greaterThanEqual(coord, size)))
        return 0.0;
    return texelFetch(depthMap, coord, 0).r;
}

float sampleOrthoDepth(sampler2D depthMap, vec2 uv)
{
    ivec2 size = textureSize(depthMap, 0);
    vec2 position = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(position));
    vec2 weight = fract(position);
#if @surfaceWeather
    // Leaves fill even texels only: merge each with its pair.
    int even = base.x & ~1;
    vec2 texel = 1.0 / vec2(size);
    vec4 left = textureGather(depthMap, (vec2(even, base.y) + 1.0) * texel, 0);
    vec4 right = textureGather(depthMap, (vec2(even + 2, base.y) + 1.0) * texel, 0);
    // Each pair's lower row, then its upper row.
#if @reverseZ
    vec2 first = max(left.wx, left.zy);
    vec2 second = max(right.wx, right.zy);
#else
    vec2 first = min(left.wx, left.zy);
    vec2 second = min(right.wx, right.zy);
#endif
    vec2 rows = mix(first, (base.x & 1) != 0 ? second : first, weight.x);
    return mix(rows.x, rows.y, weight.y);
#else
    float lower = mix(
        orthoDepthTap(depthMap, base, size), orthoDepthTap(depthMap, base + ivec2(1, 0), size), weight.x);
    float upper = mix(orthoDepthTap(depthMap, base + ivec2(0, 1), size),
        orthoDepthTap(depthMap, base + ivec2(1, 1), size), weight.x);
    return mix(lower, upper, weight.y);
#endif
}
#endif

void applyOcclusionDiscard(in vec3 coord, float sceneDepth)
{
#if @reverseZ
    if (coord.z < sceneDepth)
        discard;
#else
    if (coord.z * 0.5 + 0.5 > sceneDepth)
        discard;
#endif
}

#if __VERSION__ >= 450 && defined(OPENMW_VULKAN12)
bool occlusionDiscards(in vec3 coord, float sceneDepth)
{
#if @reverseZ
    return coord.z < sceneDepth;
#else
    return coord.z * 0.5 + 0.5 > sceneDepth;
#endif
}
#endif

#endif
