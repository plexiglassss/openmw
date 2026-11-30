#version 450

#include "lib/core/profile_fragment.glsl"
#include "lib/core/passinputs.glsl"
#include "lib/core/gamma.glsl"

#if @giView
layout(set = 2, binding = OSG_PASS_LAST_SHADER) uniform usampler2D giSource;
#else
osg_Sampler2D(lastShader, OSG_PASS_LAST_SHADER)
#endif

osg_ParamsBegin(PresentParams, 2, 24)
osg_Param(float, gamma)
osg_Param(float, contrast)
// One when the post chain's bottom-up rows are shown.
osg_Param(float, flip)
osg_ParamsEnd

osg_Varying(vec2, uv)

void main()
{
    const vec2 at = vec2(uv.x, mix(uv.y, 1.0 - uv.y, flip));
#if @giView
    const ivec2 size = textureSize(giSource, 0);
    const uvec4 packed = texelFetch(giSource, clamp(ivec2(at * vec2(size)), ivec2(0), size - 1), 0);
    const vec3 light = max(vec3(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y).x), vec3(0.0));
    osg_FragColor = vec4(pow(light / (1.0 + light), vec3(1.0 / 2.2)), 1.0);
#else
    osg_FragColor = vec4(applyGamma(texture2D(lastShader, at).rgb, gamma, contrast), 1.0);
#endif
}
