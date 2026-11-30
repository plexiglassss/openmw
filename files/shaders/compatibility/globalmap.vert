#version @glslVersion
#include "lib/core/profile_vertex.glsl"

osg_Varying(vec2, diffuseMapUV)
osg_Varying(vec2, alphaMapUV)

void main()
{
    gl_Position = osg_ModelViewProjectionMatrix * osg_Vertex;

    diffuseMapUV = osg_MultiTexCoord0.xy;
    alphaMapUV = osg_MultiTexCoord1.xy;
}
