#version @glslVersion
#include "lib/core/profile_vertex.glsl"

osg_Varying(vec2, uv)

void main(void)
{
    gl_Position = osg_ModelViewMatrix * osg_Vertex;

    uv = osg_MultiTexCoord0.xy;
}
