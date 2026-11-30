#version @glslVersion
#include "lib/core/profile_fragment.glsl"

#include "lib/core/fragment.h.glsl"

#include "lib/material/vertexcolors.glsl"

osg_VaryingCentroid(vec4, passColor)

osg_Varying(vec3, vertexNormal)

osg_ParamsBegin(DebugParams, 2, 24)
osg_ParamInit(bool, useAdvancedShader, false)
osg_ParamsEnd

void main()
{
    Material material = getMaterial();

    vec3 lightDir = normalize(vec3(-1., -0.5, -2.));

    float lightAttenuation = dot(-lightDir, vertexNormal) * 0.5 + 0.5;

    if(!useAdvancedShader)
    {
        osg_FragColor = getDiffuseColor(material, passColor);
    }
    else
    {
        osg_FragColor = vec4(passColor.xyz * lightAttenuation, 1.);
    }
}
