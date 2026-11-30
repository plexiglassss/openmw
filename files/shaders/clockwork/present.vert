#version 450

#include "lib/core/profile_varyings.glsl"

layout(location = OSG_VARYING_uv) out vec2 uv;

void main()
{
    uv = vec2(float((gl_VertexIndex & 1) << 1), float(gl_VertexIndex & 2));
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
