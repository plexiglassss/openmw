#version @glslVersion
#pragma import_defines(FORCE_OPAQUE)

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#if @depthAlpha && !@alphaToCoverage
#define OPENMW_NO_COLOR_OUTPUT
#endif
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)
osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)
osg_Varying(float, passFalloff)

osg_ParamsBegin(BsNolightingParams, 2, 24)
osg_Param(bool, useFalloff)
osg_ParamsEnd

#include "lib/core/fragment.h.glsl"
#include "lib/material/alpha.glsl"
#if __VERSION__ >= 450 && @depthAlpha && @alphaToCoverage
#include "lib/util/dither.glsl"
#endif
#include "lib/material/vertexcolors.glsl"

#include "compatibility/fog.glsl"
#include "compatibility/shadows_fragment.glsl"

#if @softParticles
#include "lib/particle/soft.glsl"

osg_ParamsBegin(BsNolightingSoftParticleParams, 2, 25)
osg_Param(float, particleSize)
osg_Param(bool, particleFade)
osg_Param(float, softFalloffDepth)
osg_ParamsEnd
#endif

osg_VaryingCentroid(vec4, passColor)

void main()
{
    Material material = getMaterial();

#if @diffuseMap
    if (hasMap(@diffuseMapIndex))
    {
        osg_FragColor = sampleDiffuseMap(diffuseMapUV);
        osg_FragColor.a *= mapCoverageScale(@diffuseMapIndex, diffuseMapUV);
    }
    else
        osg_FragColor = vec4(1.0);
#else
    osg_FragColor = vec4(1.0);
#endif

    osg_FragColor *= getDiffuseColor(material, passColor);

    if (useFalloff)
        osg_FragColor.a *= passFalloff;

    osg_FragColor.a = alphaTest(osg_FragColor.a, getAlphaRef());

#if __VERSION__ >= 450 && @depthAlpha
#if @alphaToCoverage
    // The prepass pipeline leaves coverage to the shader.
    gl_SampleMask[0] = alphaCoverageMask(osg_FragColor.a, gl_FragCoord.xy);
#endif
    OPENMW_FINISH_ALPHA
    // The prepass needs the alpha test alone.
    return;
#endif

    osg_FragColor = applyFogAtDist(osg_FragColor, passViewPos, euclideanDepth, linearDepth, near, far);

#if !defined(FORCE_OPAQUE) && @softParticles
    vec2 screenCoords = gl_FragCoord.xy / screenRes;
    vec3 viewVec = normalize(passViewPos.xyz);
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);

    osg_FragColor.a *= calcSoftParticleFade(
        viewVec,
        passViewPos,
        viewNormal,
        near,
        far,
        sampleOpaqueDepthTex(screenCoords).x,
        particleSize,
        particleFade,
        softFalloffDepth,
        waterEnabled,
        isReflection,
        waterHeight,
        osg_ViewMatrixInverse
    );
#endif

#if defined(FORCE_OPAQUE) && FORCE_OPAQUE
    osg_FragColor.a = 1.0;
#endif

#if !defined(FORCE_OPAQUE) && !@disableNormals
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
    osg_FragNormal.xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();

    OPENMW_FINISH_ALPHA
}
