#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#define OPENMW_NO_COLOR_OUTPUT
#include "lib/core/profile_fragment.glsl"

#include "lib/core/material_fragment.h.glsl"

osg_Varying(vec2, diffuseMapUV)

osg_Varying(float, alphaPassthrough)

osg_ParamsBegin(ShadowcastingParams, 2, 24)
osg_Param(bool, useDiffuseMapForShadowAlpha)
osg_Param(bool, alphaTestShadows)
osg_ParamsEnd

#if __VERSION__ >= 450
#include "lib/light/shadowparams.glsl"
// Layer zero holds the casters.
layout(set = 0, binding = 34) uniform sampler2DArrayShadow localShadowAtlas;
#if @cascadeBlocker
// Every entry holds this cascade's casters.
layout(set = 0, binding = 37) uniform sampler2D sunCascadeDepth[3];
#if @earlyBlockers
// The caster depth test runs first; blending keeps the nearest.
layout(early_fragment_tests) in;
layout(location = 0) out float blockerDepth;
#endif
#endif
#endif

#include "lib/material/alpha.glsl"
#if __VERSION__ >= 450
#include "lib/util/dither.glsl"
#if @gpuInstanced
osg_VaryingFlat(int, gpuFade)
#endif
#if @casterColour
#include "lib/light/gialbedo.glsl"
osg_Varying(vec4, passColor)
osg_Varying(float, waterDepth)
layout(std430, set = 0, binding = 60) restrict buffer GiAlbedo
{
    uint giAlbedo[];
};

/// Sample texels keep the nearest surface's colour.
void leaveAlbedo()
{
    ivec2 texel = ivec2(gl_FragCoord.xy);
    int stride = albedoCells.x;
    if (any(notEqual(texel % stride, ivec2(stride / 2))))
        return;
    // Water nearer the light hides the surface's colour.
    bool submerged = waterDepth < gl_FragCoord.z;
    // The smallest level holds the texture's mean.
    vec3 colour = submerged ? sAlbedoWater : sampleDiffuseMapLod(diffuseMapUV, 16.0).rgb * passColor.rgb;
    ivec2 cell = texel / stride;
    uint index = uint(albedoCells.y + cell.y * albedoCells.z + cell.x);
    atomicMin(giAlbedo[index], albedoPack(submerged ? waterDepth : gl_FragCoord.z, colour));
}
#endif
#endif

void main()
{
#if __VERSION__ >= 450
#if @ditherFade
    // The caster dissolves in the map's own texels.
    bool faded = ditherDiscards(gl_FragCoord.xy, intBitsToFloat(gpuFade));
#elif @gpuInstanced
    bool faded = staticFadeDiscards(gl_FragCoord.xy, gpuFade);
#else
    bool faded = false;
#endif
    discardIf(faded);
#if @cascadeBlocker
    // Only a surface behind the sun's caster blocks it.
    float caster = texelFetch(sunCascadeDepth[0], ivec2(gl_FragCoord.xy), 0).r;
    discardIf(!gl_FrontFacing || gl_FragCoord.z <= caster + 0.00002);
#endif
    if (localShadowPeel)
    {
        vec2 cell = gl_FragCoord.xy / vec2(textureSize(localShadowAtlas, 0).xy);
        // A blocker stands in the caster's shadow.
        discardIf(!gl_FrontFacing
            || texture(localShadowAtlas, vec4(cell, 0.0, gl_FragCoord.z - 0.00002)) > 0.5);
    }
#endif
    osg_FragColor.rgb = vec3(1.0);
    if (useDiffuseMapForShadowAlpha)
        osg_FragColor.a = sampleDiffuseMap(diffuseMapUV).a * alphaPassthrough;
    else
        osg_FragColor.a = alphaPassthrough;

    osg_FragColor.a = alphaTest(osg_FragColor.a, getAlphaRef());

    OPENMW_FINISH_ALPHA

    // Prevent translucent things casting shadow (including the player using an invisibility effect).
    // This replaces alpha blending, which obviously doesn't work with depth buffers
    if (alphaTestShadows && osg_FragColor.a <= 0.5)
        discard;
#if __VERSION__ >= 450 && @casterColour
    if (albedoCells.x > 0)
        leaveAlbedo();
#endif
#if __VERSION__ >= 450 && @cascadeBlocker && @earlyBlockers
    blockerDepth = gl_FragCoord.z;
#endif
}
