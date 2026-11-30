#version @glslVersion
#include "lib/core/profile_fragment.glsl"

osg_Varying(vec2, uv)

osg_Sampler2D(diffuseMap, @diffuseMapUnit)

osg_ParamsBegin(TerrainCompositeParams, 2, 24)
osg_Param(mat4, texMat0)
osg_Param(mat4, texMat1)
osg_ParamsEnd

#if @blendMap
osg_Sampler2D(blendMap, @blendMapUnit)
#endif

void main()
{
    vec2 adjustedUV = (texMat0 * vec4(uv, 0.0, 1.0)).xy;

    vec4 diffuseTex = texture2D(diffuseMap, adjustedUV);
    osg_FragColor = vec4(diffuseTex.xyz, 1.0);

#if @blendMap
    vec2 blendMapUV = (texMat1 * vec4(uv, 0.0, 1.0)).xy;
    osg_FragColor.a *= texture2D(blendMap, blendMapUV).a;
#endif
}
