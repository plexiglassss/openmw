#ifndef LIB_VIEW_SCREEN_DEPTH
#define LIB_VIEW_SCREEN_DEPTH

// Needs inverseProjection, and the depth size in shape.zw.

// Sample zero of a multisampled depth, as its resolve.
#if @multisample
layout(set = 2, binding = OSG_PASS_OPAQUE_DEPTH) uniform sampler2DMS sourceDepth;
#else
layout(set = 2, binding = OSG_PASS_OPAQUE_DEPTH) uniform sampler2D sourceDepth;
#endif

// Rows run from the top under Vulkan.
vec3 viewFrom(vec2 coord, float stored)
{
    vec2 uv = (coord + 0.5) / shape.zw;
    vec4 clip = inverseProjection * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, stored, 1.0);
    return clip.xyz / clip.w;
}

vec3 viewAt(ivec2 coord)
{
    coord = clamp(coord, ivec2(0), ivec2(shape.zw) - 1);
    return viewFrom(vec2(coord), texelFetch(sourceDepth, coord, 0).r);
}

#endif
