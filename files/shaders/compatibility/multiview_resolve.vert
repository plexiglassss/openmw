#version @glslVersion
#include "lib/core/profile_vertex.glsl"

osg_Varying(vec2, uv)

void main()
{
    gl_Position = vec4(osg_Vertex.xy, 0.0, 1.0);
    uv = gl_Position.xy * 0.5 + 0.5;
}
