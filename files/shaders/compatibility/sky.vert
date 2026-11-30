#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

#include "lib/sky/passes.glsl"

osg_ParamsBegin(SkyVertexParams, 2, 23)
osg_Param(int, pass)
osg_ParamsEnd

osg_Varying(vec4, passColor)
osg_Varying(vec2, diffuseMapUV)
#if __VERSION__ >= 450
osg_Varying(vec3, passViewPos)
#endif

void main()
{
    vec4 vertex = instanceWorld() * osg_Vertex;
    gl_Position = modelToClip(vertex);
#if __VERSION__ >= 450
    // The glare and the floor give clip positions directly.
    if (pass == PASS_SUNGLARE || pass == PASS_FLOOR)
        gl_Position = vec4(osg_Vertex.xy, 0.0, 1.0);
    // Each sky pixel's direction, right in any viewport.
    passViewPos = modelToView(vertex).xyz;
#endif
    passColor = osg_Color;

    if (pass == PASS_CLOUDS)
        diffuseMapUV = mapUV(@diffuseMapIndex, 0, osg_MultiTexCoord0);
    else
        diffuseMapUV = osg_MultiTexCoord0.xy;
}
