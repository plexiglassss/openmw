#version @glslVersion

#include "lib/core/profile_fragment.glsl"
#include "lib/core/passinputs.glsl"
#include "lib/core/fragment.h.glsl"

osg_Sampler2D(reflectionMap, OSG_PASS_REFLECTION)

vec4 sampleReflectionMap(vec2 uv)
{
    return texture2D(reflectionMap, uv);
}

osg_Sampler2D(lastShader, OSG_PASS_LAST_SHADER)

vec4 samplerLastShader(vec2 uv)
{
    return texture2D(lastShader, uv);
}

#if @skyBlending
osg_Sampler2D(sky, OSG_PASS_SKY)

vec3 sampleSkyColor(vec2 uv)
{
#if __VERSION__ >= 450
    return textureLod(sky, uv, 0.0).xyz;
#else
    return texture2D(sky, uv).xyz;
#endif
}
#endif

osg_Sampler2D(opaqueDepthTex, OSG_PASS_OPAQUE_DEPTH)
osg_Sampler2D(opaqueColorTex, OSG_PASS_OPAQUE_COLOR)

vec4 sampleOpaqueDepthTex(vec2 uv)
{
    return texture2D(opaqueDepthTex, uv);
}

vec4 sampleOpaqueColorTex(vec2 uv)
{
    return texture2D(opaqueColorTex, uv);
}
