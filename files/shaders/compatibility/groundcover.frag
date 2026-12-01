#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#if @depthAlpha && !@alphaToCoverage
#define OPENMW_NO_COLOR_OUTPUT
#endif
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

#include "lib/core/fragment.h.glsl"

#define GROUNDCOVER

#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

#if @normalMap
osg_Varying(vec2, normalMapUV)
#endif

osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)
#if @forcePPL
#include "lib/light/clamp.glsl"
#else
osg_VaryingCentroid(vec3, shadedLighting)
osg_VaryingCentroid(vec3, passLighting)
#endif

osg_Varying(vec3, passNormal)
osg_Varying(vec3, passViewPos)
#if __VERSION__ >= 450
osg_VaryingCentroid(float, grassRise)

// A tuft's root keeps this share, its top full light.
const float GRASS_ROOT = 0.55;
const float GRASS_TOP = 25.0;
#endif

#include "shadows_fragment.glsl"
#include "lib/material/alpha.glsl"
#include "fog.glsl"
#include "compatibility/normals.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#include "lib/light/surface.glsl"
#endif

osg_VaryingCentroid(vec4, passColor)

#if __VERSION__ >= 450
#include "lib/util/dither.glsl"
#if @depthAlpha
#define SLOT_SURFACE_OUTPUT
#include "lib/light/slotsurface.glsl"
#endif
#endif

void main()
{
#if __VERSION__ >= 450 && @depthAlpha
    // The slot pass reads this surface.
    writeSlotSurface(passViewPos, false, false);
#endif
    Material material = getMaterial();

#if @diffuseMap
    osg_FragColor = sampleDiffuseMap(diffuseMapUV);
#else
    osg_FragColor = vec4(1.0);
#endif

#if __VERSION__ >= 450
    // The far plane follows the view distance.
    float fadeEnd = min(@groundcoverFadeEnd, far);
    int kept = fadeSampleMask(gl_FragCoord.xy, 1.0 - smoothstep(0.9 * fadeEnd, fadeEnd, euclideanDepth), false, fadeSamples);
    if (kept == 0)
        discard;
    gl_SampleMask[0] = kept;
#else
    if (euclideanDepth > @groundcoverFadeStart)
        osg_FragColor.a *= 1.0-smoothstep(@groundcoverFadeStart, @groundcoverFadeEnd, euclideanDepth);
#endif

    osg_FragColor.a = alphaTest(osg_FragColor.a, getAlphaRef());

#if __VERSION__ >= 450 && @depthAlpha
#if @alphaToCoverage
    // The prepass pipeline leaves coverage to the shader.
    gl_SampleMask[0] = kept & alphaCoverageMask(osg_FragColor.a, gl_FragCoord.xy);
#endif
    OPENMW_FINISH_ALPHA
    // The prepass needs the alpha test alone.
    return;
#endif

    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#if @normalMap
    if (hasMap(@normalMapIndex))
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
    }
#endif

#if __VERSION__ >= 450 && @surfaceWeather
    // Wet grass darkens; its blades hold no film.
    vec4 amounts = surfaceAmounts(passViewPos);
    osg_FragColor.xyz
        = surfaceAlbedo(osg_FragColor.xyz, surfaceWater(amounts, passViewPos, viewNormal, osg_FragColor.xyz, true, -1.0));
    vec2 covers = surfaceCovers(amounts, passViewPos, viewNormal, false);
    float dust = covers.x;
    float snow = covers.y;
    vec3 faceNormal = normalize(osg_NormalMatrix * passNormal);
    osg_FragColor.xyz = mix(osg_FragColor.xyz, surfaceDustColour(amounts, passViewPos, faceNormal, dust, viewNormal), dust);
    vec3 snowColour = surfaceSnowColour(amounts, passViewPos, faceNormal, snow, viewNormal);
    osg_FragColor.xyz = mix(osg_FragColor.xyz, snowColour, snow);
#endif
    float shadowing = unshadowedLightRatio(linearDepth);
#if __VERSION__ >= 450 && @shadowTermView
    osg_FragColor = shadowTermColour(shadowing);
    return;
#endif
#if __VERSION__ >= 450
#if @cloudShadows
    shadowing *= cloudShadow(passViewPos);
#endif
#if @waterCaustics
    shadowing *= causticLight(passViewPos, fwidth(passViewPos));
#endif
#endif

    vec3 lighting;
#if !@forcePPL
    lighting = mix(shadedLighting, passLighting, shadowing);
#else
    vec3 diffuseLight, ambientLight, specularLight;
    doLighting(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, shadowing, true, diffuseLight, ambientLight, specularLight);
#if __VERSION__ >= 450
#if @skyLight || @skyVisibility
    ambientLight *= weatherAmbient(passViewPos, viewNormal, false);
#endif
    // Bounce skips the sky's share.
    vec3 bounce = indirectLighting(1.0, passViewPos, ambientLight, false);
    // Negative lights take ambient light only, keeping its hue.
    float left = ambientLeft(ambientLight + bounce);
    ambientLight *= left;
    bounce *= left;
#endif
    lighting = diffuseLight + ambientLight;
#if __VERSION__ >= 450
    // Local shadows subtract before the clamp.
#else
    clampLighting(lighting);
#endif
#endif
#if __VERSION__ >= 450
#if @localShadows
    if (localShadowsActive())
    {
        vec3 diffuseLoss, specularLoss;
        vec4 diffuseExtra;
        localLightingLoss(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, true, diffuseLoss, specularLoss, diffuseExtra);
        lighting = max(lighting - diffuseLoss, vec3(0.0));
        // Extended reach leaves the bounce light.
        lighting = max(lighting - diffuseExtra.xyz, lighting * (1.0 - 0.7 * diffuseExtra.w));
    }
#endif
#if @forcePPL
    lighting += bounce;
    clampLighting(lighting);
#endif
#if @backlitFoliage
    lighting += foliageTransmission(passViewPos) * shadowing;
#endif
#endif

#if __VERSION__ >= 450 && !@classicLighting
    // The tuft shades itself by height, steady as it sways.
    lighting *= mix(GRASS_ROOT, 1.0, smoothstep(0.0, GRASS_TOP, grassRise));
#endif
    osg_FragColor.xyz *= lighting;
    osg_FragColor = applyFogAtDist(osg_FragColor, passViewPos, euclideanDepth, linearDepth, near, far);

#if !@disableNormals
    osg_FragNormal.xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();

    OPENMW_FINISH_ALPHA
}
