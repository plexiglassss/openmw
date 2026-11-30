#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"

osg_ParamsBegin(DebugVertexParams, 2, 23)
osg_Param(vec3, color)
osg_Param(vec3, trans)
osg_Param(vec3, scale)
osg_Param(bool, useNormalAsColor)
osg_ParamInit(bool, useAdvancedShader, false)
osg_ParamsEnd

osg_VaryingCentroid(vec4, passColor)
osg_Varying(vec3, vertexNormal)

void main()
{
    if(!useAdvancedShader)
    {
        gl_Position = modelToClip( vec4(osg_Vertex));
        vertexNormal = vec3(1., 1., 1.);
        passColor  = osg_Color;
    }
    else
    {
        gl_Position = modelToClip( vec4(osg_Vertex.xyz * scale + trans,1));

        vertexNormal = useNormalAsColor ? vec3(1., 1., 1.) : osg_Normal.xyz;
        vec3 colorOut = useNormalAsColor? osg_Normal.xyz : color;
        passColor = vec4(colorOut, 1.);
    }
}
