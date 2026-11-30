#version @glslVersion
#include "lib/core/profile_vertex.glsl"

osg_Varying(vec2, diffuseMapUV)
osg_Varying(vec4, passColor)

void main()
{
    gl_Position = vec4(osg_Vertex.xyz, 1.0);
#if __VERSION__ >= 450
    // Vulkan clips depth below zero; map OpenGL's range.
    gl_Position.z = 0.5 * (gl_Position.z + 1.0);
#endif
    diffuseMapUV = osg_MultiTexCoord0.xy;
    passColor = osg_Color;
}
