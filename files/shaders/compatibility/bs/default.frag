#version @glslVersion
#include "lib/core/profile_fragment.glsl"

#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial
#pragma import_defines(FORCE_OPAQUE, DISTORTION)

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#if @depthAlpha && !@alphaToCoverage
#define OPENMW_NO_COLOR_OUTPUT
#endif
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"
#include "lib/light/objectlighting.glsl"
#if @fallbackNormalMap
osg_Varying(vec2, fallbackNormalMapUV)
#endif
#if @fallbackSpecularMap
osg_Varying(vec2, fallbackSpecularMapUV)
#endif


#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

#if @emissiveMap
osg_Varying(vec2, emissiveMapUV)
#endif

#if @normalMap
osg_Varying(vec2, normalMapUV)
#endif

osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)

osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)

osg_ParamsBegin(BsDefaultParams, 2, 24)
osg_Param(float, distortionStrength)
osg_ParamsEnd

#include "lib/core/fragment.h.glsl"
#include "lib/material/alpha.glsl"
#if __VERSION__ >= 450 && @depthAlpha && @alphaToCoverage
#include "lib/util/dither.glsl"
#endif
#include "lib/util/distortion.glsl"
#include "lib/light/clamp.glsl"
#include "lib/material/vertexcolors.glsl"

#include "compatibility/shadows_fragment.glsl"
#include "compatibility/fog.glsl"
#include "compatibility/normals.glsl"

osg_VaryingCentroid(vec4, passColor)


#if @fallbackNormalMap
mat3 fallbackNormalBasis()
{
#if @fallbackTangent
    vec3 n = normalize(osg_NormalMatrix * passNormal);
    vec3 dx = dFdx(passViewPos);
    vec3 dy = dFdy(passViewPos);
    vec2 ux = dFdx(fallbackNormalMapUV);
    vec2 uy = dFdy(fallbackNormalMapUV);
    float det = ux.x * uy.y - ux.y * uy.x;
    if (abs(det) > 1e-10)
    {
        vec3 t = (dx * uy.y - dy * ux.y) / det;
        vec3 b = (dy * ux.x - dx * uy.x) / det;
        t -= n * dot(n, t);
        if (dot(t, t) > 1e-10 && dot(b, b) > 1e-10)
        {
            t = normalize(t);
            return mat3(t, normalize(cross(n, t)) * (dot(cross(n, t), b) < 0.0 ? -1.0 : 1.0), n);
        }
    }
#endif
    return normalToViewMatrix;
}
#endif

void main()
{
    Material material = getMaterial();

#if @diffuseMap
    if (hasMap(@diffuseMapIndex))
    {
        osg_FragColor = sampleDiffuseMap(diffuseMapUV);

#if defined(DISTORTION) && DISTORTION
        vec2 screenCoords = gl_FragCoord.xy / (screenRes * @distorionRTRatio);
        osg_FragColor.a *= getDiffuseColor(material, passColor).a;
        osg_FragColor = applyDistortion(osg_FragColor, distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords).x);

        return;
#endif

        osg_FragColor.a *= mapCoverageScale(@diffuseMapIndex, diffuseMapUV);
    }
    else
        osg_FragColor = vec4(1.0);
#else
    osg_FragColor = vec4(1.0);
#endif

    vec4 diffuseColor = getDiffuseColor(material, passColor);
    if (!useTreeAnim)
        osg_FragColor.a *= diffuseColor.a;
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

    vec3 specularColor = getSpecularColor(material, passColor).xyz;
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#if @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        vec4 normalTex = sampleFallbackNormalMap(fallbackNormalMapUV);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @fallbackReconstructNormalZ
        normal.z = sqrt(max(0.0, 1.0 - dot(normal.xy, normal.xy)));
#endif
        viewNormal = normalize(fallbackNormalBasis() * normal);
        specularColor *= normalTex.a;
    }
#endif
#if @normalMap
    if (useOrdinaryNormalMap())
    {
        vec4 normalTex = sampleNormalMap(normalMapUV);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @reconstructNormalZ
#if __VERSION__ >= 450
        normal.z = reconstructNormalZ(normal.xy);
#else
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
#endif
        viewNormal = normalToView(normal);
        specularColor *= normalTex.a;
    }
#endif

    float shadowing = unshadowedLightRatio(linearDepth);
    vec3 diffuseLight, ambientLight, specularLight;
    doLighting(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, shadowing, true, diffuseLight, ambientLight, specularLight);
#if __VERSION__ >= 450
    ambientLight += indirectLighting(1.0, passViewPos, ambientLight, false);
#if @ambientOcclusion
    ambientLight *= ambientOcclusionAt(gl_FragCoord.xy, passViewPos, viewNormal);
#endif
    // Negative lights take ambient light only, keeping its hue.
    ambientLight *= ambientLeft(ambientLight);
#endif
    vec3 diffuse = diffuseColor.xyz * diffuseLight;
    vec3 ambient = getAmbientColor(material, passColor).xyz * ambientLight;
    vec3 emission = getEmissionColor(material, passColor).xyz * material.emissiveMult;
#if @emissiveMap
    if (hasMap(@emissiveMapIndex))
        emission *= sampleEmissiveMap(emissiveMapUV).xyz;
#endif
    vec3 lighting = diffuse + ambient + emission;
    vec3 specular = specularColor * specularLight * material.specStrength;

    clampLighting(lighting);

    osg_FragColor.xyz = osg_FragColor.xyz * lighting + specular;

    osg_FragColor = applyFogAtDist(osg_FragColor, passViewPos, euclideanDepth, linearDepth, near, far);

#if defined(FORCE_OPAQUE) && FORCE_OPAQUE
    // having testing & blending isn't enough - we need to write an opaque pixel to be opaque
    osg_FragColor.a = 1.0;
#endif

#if !defined(FORCE_OPAQUE) && !@disableNormals
    osg_FragNormal.xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();

    OPENMW_FINISH_ALPHA
}

#else
#pragma import_defines(FORCE_OPAQUE, DISTORTION)

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#if @diffuseMap
uniform sampler2D diffuseMap;
varying vec2 diffuseMapUV;
#endif

#if @emissiveMap
uniform sampler2D emissiveMap;
varying vec2 emissiveMapUV;
#endif

#if @normalMap
uniform sampler2D normalMap;
varying vec2 normalMapUV;
#endif
#if @fallbackNormalMap
uniform sampler2D fallbackNormalMap;
varying vec2 fallbackNormalMapUV;
#endif

varying float euclideanDepth;
varying float linearDepth;

varying vec3 passViewPos;
varying vec3 passNormal;

uniform float alphaRef;
uniform float distortionStrength;

#include "lib/light/objectlighting.glsl"
#include "lib/core/fragment.h.glsl"
#include "lib/material/alpha.glsl"
#include "lib/util/distortion.glsl"
#include "lib/light/clamp.glsl"
#include "lib/material/vertexcolors.glsl"

#include "compatibility/shadows_fragment.glsl"
#include "compatibility/fog.glsl"
#include "compatibility/normals.glsl"

centroid varying vec4 passColor;

void main()
{
    Material material = getMaterial();

#if @diffuseMap
    gl_FragData[0] = texture2D(diffuseMap, diffuseMapUV);

#if defined(DISTORTION) && DISTORTION
    vec2 screenCoords = gl_FragCoord.xy / (screenRes * @distorionRTRatio);
    gl_FragData[0].a *= getDiffuseColor(material, passColor).a;
    gl_FragData[0] = applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords).x);

    return;
#endif

    gl_FragData[0].a *= coveragePreservingAlphaScale(diffuseMap, diffuseMapUV);
#else
    gl_FragData[0] = vec4(1.0);
#endif

    vec4 diffuseColor = getDiffuseColor(material, passColor);
    if (!useTreeAnim)
        gl_FragData[0].a *= diffuseColor.a;
    gl_FragData[0].a = alphaTest(gl_FragData[0].a, alphaRef);

    vec3 specularColor = getSpecularColor(material, passColor).xyz;
    vec3 viewNormal = normalize(gl_NormalMatrix * passNormal);
#if @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        vec4 normalTex = texture2D(fallbackNormalMap, fallbackNormalMapUV);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @fallbackReconstructNormalZ
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
        viewNormal = normalToView(normal);
        specularColor *= normalTex.a;
    }
#endif
#if @normalMap
    if (useOrdinaryNormalMap())
    {
        vec4 normalTex = texture2D(normalMap, normalMapUV);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @reconstructNormalZ
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
        viewNormal = normalToView(normal);
        specularColor *= normalTex.a;
    }
#endif

    float shadowing = unshadowedLightRatio(linearDepth);
    vec3 diffuseLight, ambientLight, specularLight;
    doLighting(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, shadowing, true, diffuseLight, ambientLight, specularLight);
    vec3 diffuse = diffuseColor.xyz * diffuseLight;
    vec3 ambient = getAmbientColor(material, passColor).xyz * ambientLight;
    vec3 emission = getEmissionColor(material, passColor).xyz * material.emissiveMult;
#if @emissiveMap
    emission *= texture2D(emissiveMap, emissiveMapUV).xyz;
#endif
    vec3 lighting = diffuse + ambient + emission;
    vec3 specular = specularColor * specularLight * material.specStrength;

    clampLighting(lighting);

    gl_FragData[0].xyz = gl_FragData[0].xyz * lighting + specular;

    gl_FragData[0] = applyFogAtDist(gl_FragData[0], passViewPos, euclideanDepth, linearDepth, near, far);

#if defined(FORCE_OPAQUE) && FORCE_OPAQUE
    // having testing & blending isn't enough - we need to write an opaque pixel to be opaque
    gl_FragData[0].a = 1.0;
#endif

#if !defined(FORCE_OPAQUE) && !@disableNormals
    gl_FragData[1].xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();
}

#endif
