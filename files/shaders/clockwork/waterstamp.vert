#version 450
#extension GL_EXT_buffer_reference : require

#include "lib/water/reflection.glsl"

// gpuscene_waterrect.comp's bounds in 1/65535 steps.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer WaterRect
{
    uvec4 bounds;
};

layout(push_constant) uniform StampParams
{
    WaterRect waterRect;
    vec2 extent;
};

void main()
{
    uvec4 raw = waterRect.bounds;
    // Water reads this far off, plus bilinear texels.
    vec2 reach = vec2(REFL_BUMP) + 2.0 / extent;
    vec4 kept = clamp(vec4(raw) / 65535.0 + vec4(-reach, reach), 0.0, 1.0);
    // Without water the first band covers everything.
    if (raw.x > raw.z || raw.y > raw.w)
        kept = vec4(1.0);
    // Four bands around the kept rectangle, rows running down.
    const int corners[6] = int[6](0, 1, 2, 2, 1, 3);
    const int band = gl_VertexIndex / 6;
    const int corner = corners[gl_VertexIndex % 6];
    vec4 box = vec4(kept.z, kept.y, 1.0, kept.w);
    if (band == 0)
        box = vec4(0.0, 0.0, 1.0, kept.y);
    else if (band == 1)
        box = vec4(0.0, kept.w, 1.0, 1.0);
    else if (band == 2)
        box = vec4(0.0, kept.y, kept.x, kept.w);
    const vec2 uv = mix(box.xy, box.zw, vec2(corner & 1, corner >> 1));
    // Reversed depth: one is the near plane.
    gl_Position = vec4(uv * 2.0 - 1.0, 1.0, 1.0);
}
