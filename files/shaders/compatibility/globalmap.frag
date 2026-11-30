#version @glslVersion
#include "lib/core/profile_fragment.glsl"

osg_Sampler2D(diffuseMap, @diffuseMapUnit)
osg_Sampler2D(alphaMap, @alphaMapUnit)

osg_Varying(vec2, alphaMapUV)
osg_Varying(vec2, diffuseMapUV)

void main()
{
    vec4 diffuseTex = texture2D(diffuseMap, diffuseMapUV);
    float alpha = texture2D(alphaMap, alphaMapUV).a;
    osg_FragColor = vec4(diffuseTex.rgb, diffuseTex.a * alpha);
}
