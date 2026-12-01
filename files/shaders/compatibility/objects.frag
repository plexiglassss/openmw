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
#include "lib/core/passinputs.glsl"
#include "lib/core/scene.glsl"
#include "lib/light/objectlighting.glsl"
#if @fallbackNormalMap
osg_Varying(vec2, fallbackNormalMapUV)
#endif
#if @fallbackSpecularMap
osg_Varying(vec2, fallbackSpecularMapUV)
#endif


#if @diffuseMap
#if @particle && @simpleLighting
osg_VaryingCentroid(vec2, diffuseMapUV)
#else
osg_Varying(vec2, diffuseMapUV)
#endif
#endif

#if __VERSION__ >= 450 && @gpuUber && @gpuBindlessBindings && @normalMap && !@gpuUvSets && !@particle
// Other maps reuse diffuseMapUV or transform uberCoord here.
#define UBER_SHARED_UV
osg_Varying(vec2, uberCoord)
#define darkMapUV uberMapUV(@darkMapIndex, diffuseMapUV, uberCoord)
#define detailMapUV uberMapUV(@detailMapIndex, diffuseMapUV, uberCoord)
#define decalMapUV uberMapUV(@decalMapIndex, diffuseMapUV, uberCoord)
#define emissiveMapUV uberMapUV(@emissiveMapIndex, diffuseMapUV, uberCoord)
#define normalMapUV uberMapUV(@normalMapIndex, diffuseMapUV, uberCoord)
#define specularMapUV uberMapUV(@specularMapIndex, diffuseMapUV, uberCoord)
#define bumpMapUV uberMapUV(@bumpMapIndex, diffuseMapUV, uberCoord)
#define glossMapUV uberMapUV(@glossMapIndex, diffuseMapUV, uberCoord)
#endif

#ifndef UBER_SHARED_UV
#if @darkMap
osg_Varying(vec2, darkMapUV)
#endif

#if @detailMap
osg_Varying(vec2, detailMapUV)
#endif

#if @decalMap
osg_Varying(vec2, decalMapUV)
#endif

#if @emissiveMap
osg_Varying(vec2, emissiveMapUV)
#endif

#if @normalMap
#if __VERSION__ >= 450
#if @diffuseMap && @particle && @simpleLighting
// Shares diffuseMapUV's location, so takes its interpolation.
osg_VaryingCentroid(vec2, normalMapUV)
#else
osg_Varying(vec2, normalMapUV)
#endif
#else
osg_Varying(vec2, normalMapUV)
#endif
#endif
#endif

#if @envMap
osg_Varying(vec2, envMapUV)
#endif

#ifndef UBER_SHARED_UV
#if @specularMap
osg_Varying(vec2, specularMapUV)
#endif

#if @bumpMap
osg_Varying(vec2, bumpMapUV)
#endif

#if @glossMap
osg_Varying(vec2, glossMapUV)
#endif
#endif

osg_ParamsBegin(ObjectsParams, 2, 24)
osg_Param(float, distortionStrength)
osg_Param(float, alpha)
osg_Param(float, actorFade)
osg_Param(float, effectFade)
osg_ParamsEnd

osg_VaryingCentroid(vec4, passColor)

#if HAS_VERTEX_LIGHTING
osg_VaryingCentroid(vec3, shadedLighting)
osg_VaryingCentroid(vec3, shadedSpecular)
osg_VaryingCentroid(vec3, passLighting)
osg_VaryingCentroid(vec3, passSpecular)
#if __VERSION__ >= 450
#if @surfaceWeather && !@particle
osg_VaryingCentroid(vec3, shadedSnow)
osg_VaryingCentroid(vec3, passSnow)
#if @ambientOcclusion
osg_VaryingCentroid(vec3, snowAmbient)
#endif
#endif
#if @ambientOcclusion
osg_VaryingCentroid(vec3, passAmbient)
#endif
#endif
#endif
#include "lib/light/clamp.glsl"
osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)

#if @additiveBlending
#define ADDITIVE_BLENDING
#endif

#include "lib/core/fragment.h.glsl"
#include "lib/material/parallax.glsl"
#include "lib/material/alpha.glsl"
#include "lib/util/distortion.glsl"
#if __VERSION__ >= 450
#if @depthAlpha && @alphaToCoverage
#include "lib/util/dither.glsl"
#endif
#if @fadeBlend || @gpuInstanced
osg_VaryingFlat(int, gpuFade)
#endif
#if @gpuInstanced
#include "lib/util/dither.glsl"
#if !@depthAlpha
// Set per pipeline: no prepass cut this draw's fade holes.
layout(constant_id = 3) const bool fadeHoles = false;
#endif
#endif
// Set per pipeline: the draw blends its colour.
layout(constant_id = 0) const bool surfaceBlended = false;
#if @localShadows && @gpuMaterial && !@orderIndependent && !@depthAlpha && !@fadeCover && !@shadowTermView && !@useShadowDebugOverlay && !@alphaToCoverage && !defined(FORCE_OPAQUE)
// Left unset; its guards keep GCN fragments within 128 registers.
layout(constant_id = 8) const bool clearColour = false;
#define OPENMW_CLEAR_COLOUR
#elif HAS_PIXEL_LIGHTING && @gpuMaterial && !@orderIndependent && !@depthAlpha && !@fadeCover && !@shadowTermView && !@useShadowDebugOverlay && !@alphaToCoverage && !defined(FORCE_OPAQUE)
layout(constant_id = 9) const bool clearColour = false;
#define OPENMW_CLEAR_COLOUR
#endif
#endif

#include "fog.glsl"
#include "lib/material/vertexcolors.glsl"
#if __VERSION__ >= 450
#define SHADOW_REGION_FROM_VIEW
#endif
#include "shadows_fragment.glsl"
#include "compatibility/normals.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#if @surfaceRelief && @diffuseMap && HAS_PIXEL_LIGHTING && !@particle
#include "lib/material/relief.glsl"
#endif
#if @faceNormalCorrection && HAS_PIXEL_LIGHTING && !@particle
#include "lib/material/facenormal.glsl"
#if @gpuInstanced
osg_Varying(float, passFaceted)
// Linked lighting may declare it too.
#ifndef GPU_INSTANCE_FLAGS
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif
#endif
#endif
#if @surfaceWeather && !@particle
#include "lib/light/surface.glsl"
#if @gpuInstanced
// Linked lighting may declare it too.
#ifndef GPU_INSTANCE_FLAGS
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif
#endif
#endif
#endif

#if @softParticles
#include "lib/particle/soft.glsl"

osg_ParamsBegin(ObjectsSoftParticleParams, 2, 25)
osg_Param(float, particleSize)
osg_Param(bool, particleFade)
osg_Param(float, softFalloffDepth)
osg_ParamsEnd
#endif

#if @particleOcclusion
#include "lib/particle/occlusion.glsl"
osg_Sampler2D(orthoDepthMap, OSG_PASS_ORTHO_DEPTH)
osg_Varying(vec3, orthoDepthMapCoord)
#endif

#if __VERSION__ >= 450 && @layerFront
#include "lib/core/layerfront.glsl"
#endif

#if __VERSION__ >= 450
#if @orderIndependent
#include "lib/core/layers.glsl"
#if !@shadowTermView
#include "lib/core/layerlight.glsl"
#define OPENMW_LAYER_LIGHT
#endif
#elif @sunVolume && !@classicShadows && !@shadowTermView
#include "lib/core/layerlight.glsl"
#define OPENMW_SUN_VOLUME
#endif
#endif

#if __VERSION__ >= 450 && @localShadows && @particle && @particlePointLighting && !HAS_PIXEL_LIGHTING && !@simpleLighting && @gpuInstanced
// Set per pipeline: effects take local shadows per corner.
layout(constant_id = 5) const bool particleCorners = false;
#define PARTICLE_CORNERS particleCorners
#endif

#if __VERSION__ >= 450 && @depthAlpha && @gpuInstanced
// Linked lighting may declare it too.
#ifndef GPU_INSTANCE_FLAGS
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif
#define SLOT_SURFACE_OUTPUT
#include "lib/light/slotsurface.glsl"
#endif

#if __VERSION__ >= 450
#ifndef OPENMW_VULKAN12
#define OPENMW_EARLY_DROP discard
#elif @layerDemote
// SPIR-V 1.5 discard kills; demote keeps quad derivatives.
#define OPENMW_EARLY_DROP demote
#endif
#if defined(OPENMW_EARLY_DROP) && @particle && @softParticles && (@orderIndependent == 1 || @layerFront == 1) && !@layerDepth && !@shadowTermView && !@fadeBlend && !@fadeCover && !defined(FORCE_OPAQUE)
#define OPENMW_EARLY_LAYER_SOFT
#endif
#endif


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
#if __VERSION__ >= 450 && @depthAlpha && @gpuInstanced
    // The slot pass reads this surface.
    bool foliage = false;
#if @backlitFoliage && @gpuMaterial && !@particle
    foliage = materialFoliage();
#endif
    // Flag 128 marks an actor instance.
    writeSlotSurface(passViewPos, (gpuInstanceFlags & 128) != 0, foliage);
#endif

#if @particleOcclusion
#if __VERSION__ >= 450
#ifdef OPENMW_VULKAN12
    deferDiscard(occlusionDiscards(orthoDepthMapCoord,
        sampleOrthoDepth(orthoDepthMap, orthoDepthMapCoord.xy * 0.5 + 0.5)));
#else
    applyOcclusionDiscard(orthoDepthMapCoord, sampleOrthoDepth(orthoDepthMap, orthoDepthMapCoord.xy * 0.5 + 0.5));
#endif
#else
    applyOcclusionDiscard(orthoDepthMapCoord, texture2D(orthoDepthMap, orthoDepthMapCoord.xy * 0.5 + 0.5).r);
#endif
#endif

    Material material = getMaterial();
#if __VERSION__ >= 450 && @particle && @gpuMaterial
    // Read beside the material; a late load waits alone.
    bool spellClamp = materialSunAmbient().w > 0.0;
#endif

    // only offset diffuse and normal maps for now, other textures are more likely to be using a completely different UV set
    vec2 offset = vec2(0.0);

#if @parallax || @fallbackParallax || @diffuseParallax
    bool useParallax = false;
    float height = 0.0;
    mat3 parallaxBasis = normalToViewMatrix;
#if @fallbackParallax && @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        height = sampleFallbackNormalMap(fallbackNormalMapUV).a;
        parallaxBasis = fallbackNormalBasis();
        useParallax = true;
    }
#endif
#if @parallax && @normalMap
    if (!useParallax && useOrdinaryNormalMap())
    {
        height = sampleNormalMap(normalMapUV).a;
        useParallax = true;
    }
#endif
#if @diffuseParallax
    if (!useParallax)
    {
        height = sampleDiffuseMap(diffuseMapUV).a;
        useParallax = true;
    }
#endif
    if (useParallax)
        offset = getParallaxOffset(transpose(parallaxBasis) * normalize(-passViewPos), height);
#endif

vec2 screenCoords = gl_FragCoord.xy / screenRes;

#if @diffuseMap
    if (hasMap(@diffuseMapIndex))
    {
        osg_FragColor = sampleDiffuseMap(diffuseMapUV + offset);

#if defined(DISTORTION) && DISTORTION
        osg_FragColor.a *= getDiffuseColor(material, passColor).a;
        osg_FragColor = applyDistortion(osg_FragColor, distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords / @distorionRTRatio).x);
        OPENMW_FINISH_ALPHA
#if @orderIndependent && @layerInterlock
        discard;
#else
        return;
#endif
#endif

#if @diffuseParallax
        osg_FragColor.a = 1.0;
#else
        osg_FragColor.a *= mapCoverageScale(@diffuseMapIndex, diffuseMapUV + offset);
#endif
    }
    else
        osg_FragColor = vec4(1.0);
#else
    osg_FragColor = vec4(1.0);
#endif

    vec4 diffuseColor = getDiffuseColor(material, passColor);
#if @gpuMaterial
    vec2 transparency = getMaterialTransparency();
    osg_FragColor.a *= diffuseColor.a * transparency.x * transparency.y;
#else
    osg_FragColor.a *= diffuseColor.a * alpha * actorFade * (1.0 - effectFade);
#endif

#if @darkMap
    if (hasMap(@darkMapIndex))
    {
        osg_FragColor *= sampleDarkMap(darkMapUV);
        osg_FragColor.a *= mapCoverageScale(@darkMapIndex, darkMapUV);
    }
#endif

    osg_FragColor.a = alphaTest(osg_FragColor.a, getAlphaRef());

#if __VERSION__ >= 450 && @gpuInstanced && !@depthAlpha && !@fadeBlend && !@ditherFade && !@particle && !@orderIndependent && !@waterSide
    // The prepass's dither, for views it never ran in.
    discardIf(fadeHoles && staticFadeDiscards(gl_FragCoord.xy, gpuFade));
#endif

#if __VERSION__ >= 450 && defined(OPENMW_EARLY_DROP)
#if @particle && (@orderIndependent == 1 || @layerFront == 1) && !@layerDepth && !@shadowTermView && !@fadeBlend && !@fadeCover
#ifndef FORCE_OPAQUE
    if (osg_FragColor.a < 0.5 / 255.0)
        OPENMW_EARLY_DROP;
#endif
#elif @particle && (@orderIndependent == 1 || @orderIndependent == 2 || @layerFront == 1 || @layerFront == 2) && !@layerDepth && !@shadowTermView
#ifndef FORCE_OPAQUE
    if (osg_FragColor.a == 0.0)
        OPENMW_EARLY_DROP;
#endif
#elif !@particle && (@orderIndependent == 1 || @orderIndependent == 2) && !@shadowTermView && !@fadeBlend
#ifndef FORCE_OPAQUE
    // Later factors only shrink alpha: skip lighting a clear texel.
#if @orderIndependent == 1
    if (osg_FragColor.a < 0.5 / 255.0)
#else
    if (osg_FragColor.a == 0.0)
#endif
    {
        layerClear(passViewPos);
        discard;
    }
#endif
#endif
#endif

#if __VERSION__ >= 450 && @depthAlpha
#if @gpuInstanced
    int kept = staticFadeMask(gl_FragCoord.xy, gpuFade, fadeSamples);
#if @alphaToCoverage
    // The prepass pipeline leaves coverage to the shader.
    kept &= alphaCoverageMask(osg_FragColor.a, gl_FragCoord.xy);
#endif
    discardIf(kept == 0);
    gl_SampleMask[0] = kept;
#elif @alphaToCoverage
    // The prepass pipeline leaves coverage to the shader.
    gl_SampleMask[0] = alphaCoverageMask(osg_FragColor.a, gl_FragCoord.xy);
#endif
    OPENMW_FINISH_ALPHA
    // The prepass needs the alpha test alone.
#if @orderIndependent && @layerInterlock
    discard;
#else
    return;
#endif
#endif

    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#if __VERSION__ >= 450
#if @faceNormalCorrection && HAS_PIXEL_LIGHTING && !@particle
    float faceWeight = 1.0;
#if @gpuInstanced
    // Actors keep their rounded bodies (flag 128).
    // Rocks and soft edges keep their normals too.
    faceWeight = (gpuInstanceFlags & 128) == 0 ? passFaceted : 0.0;
#endif
    viewNormal = faceCorrectedNormal(viewNormal, passViewPos, faceWeight);
#endif
#if @surfaceWeather && !@particle
    // Snow lies on the face, not on its relief.
    vec3 snowBase = viewNormal;
#endif
#endif
#if @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        vec4 normalTex = sampleFallbackNormalMap(fallbackNormalMapUV + offset);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @fallbackReconstructNormalZ
        normal.z = sqrt(max(0.0, 1.0 - dot(normal.xy, normal.xy)));
#endif
        viewNormal = normalize(fallbackNormalBasis() * normal);
    }
#endif
#if @normalMap
    if (useOrdinaryNormalMap())
    {
        vec4 normalTex = sampleNormalMap(normalMapUV + offset);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @reconstructNormalZ
#if __VERSION__ >= 450
        // BC5/UNORM quantization can put a grazing normal just outside
        // the unit circle. Keep its reconstructed Z finite.
        normal.z = sqrt(max(0.0, 1.0 - dot(normal.xy, normal.xy)));
#else
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
#endif
        viewNormal = normalToView(normal);
    }
#endif
#if __VERSION__ >= 450 && @surfaceRelief && @diffuseMap && HAS_PIXEL_LIGHTING && !@particle
    // A normal map keeps its own relief.
    bool relief = hasMap(@diffuseMapIndex);
#if @normalMap
    relief = relief && !useObjectNormalMap();
#endif
    if (relief)
        viewNormal = reliefNormal(viewNormal, passViewPos, diffuseMapUV + offset);
#endif

    vec3 viewVec = normalize(passViewPos);
#if __VERSION__ >= 450 && defined(OPENMW_EARLY_LAYER_SOFT)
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
    if (osg_FragColor.a < 0.5 / 255.0)
        OPENMW_EARLY_DROP;
#endif
#if @detailMap
    if (hasMap(@detailMapIndex))
        osg_FragColor.xyz *= sampleDetailMap(detailMapUV).xyz * 2.0;
#endif

#if @decalMap
    if (hasMap(@decalMapIndex))
    {
        vec4 decalTex = sampleDecalMap(decalMapUV);
        osg_FragColor.xyz = mix(osg_FragColor.xyz, decalTex.xyz, decalTex.a * diffuseColor.a);
    }
#endif

#if @envMap
    vec3 envEffect = vec3(0.0);
    if (hasMap(@envMapIndex))
    {
        vec2 envTexCoordGen = envMapUV;
        float envLuma = 1.0;

#if @normalMap || @fallbackNormalMap
        // if using normal map + env map, take advantage of per-pixel normals for envTexCoordGen
        if (useObjectNormalMap())
        {
            vec3 r = reflect( viewVec, viewNormal );
            float m = 2.0 * sqrt( r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0) );
            envTexCoordGen = vec2(r.x/m + 0.5, r.y/m + 0.5);
        }
#endif

#if @bumpMap
        if (hasMap(@bumpMapIndex))
        {
            vec4 bumpTex = sampleBumpMap(bumpMapUV);
            envTexCoordGen += bumpTex.rg * getBumpMapMatrix();
            envLuma = clamp(bumpTex.b * getEnvMapLumaBias().x + getEnvMapLumaBias().y, 0.0, 1.0);
        }
#endif

        envEffect = sampleEnvMap(envTexCoordGen).xyz * getEnvMapColor().xyz * envLuma;

#if @glossMap
        if (hasMap(@glossMapIndex))
            envEffect *= sampleGlossMap(glossMapUV).xyz;
#endif

#if @preLightEnv
        osg_FragColor.xyz += envEffect;
#endif
    }
#endif

#if __VERSION__ >= 450 && @surfaceWeather && !@particle
#if @gpuInstanced
    // Flag 128 marks an actor: no puddles, dust or snow.
    bool actor = (gpuInstanceFlags & 128) != 0;
#else
    bool actor = false;
#endif
#if @parallax || @diffuseParallax
    float puddleHeight = height;
#else
    float puddleHeight = -1.0;
#endif
    // Self-lit faces keep cover and water off.
    vec3 glow = getEmissionColor(material, passColor).xyz * material.emissiveMult;
#if @emissiveMap
    if (hasMap(@emissiveMapIndex))
        glow += sampleEmissiveMap(emissiveMapUV).xyz;
#endif
    float keptShare = surfaceKept(glow);
    vec4 amounts = surfaceAmounts(passViewPos);
    // Puddles lie on the face itself, not its normal map.
    SurfaceWater water = surfaceWaterKept(
        surfaceWater(amounts, passViewPos, normalize(osg_NormalMatrix * passNormal) * (gl_FrontFacing ? 1.0 : -1.0),
            osg_FragColor.xyz, actor, puddleHeight),
        keptShare);
    osg_FragColor.xyz = surfaceAlbedo(osg_FragColor.xyz, water);
    // Dust settles matte like snow; snow settles over both.
    vec2 covers = surfaceCovers(amounts, passViewPos, viewNormal, actor);
    float dust = keptShare * covers.x;
    float snow = keptShare * covers.y;
    osg_FragColor.xyz = mix(osg_FragColor.xyz, surfaceDustColour(amounts, passViewPos, snowBase, dust, viewNormal), dust);
    osg_FragColor.xyz = mix(osg_FragColor.xyz, surfaceSnowColour(amounts, passViewPos, snowBase, snow, viewNormal), snow);
    diffuseColor.rgb = mix(diffuseColor.rgb, getDiffuseColor(material, vec4(1.0)).rgb, snow);
    float matte = max(dust, snow);
    viewNormal = surfaceNormal(viewNormal, water);
#endif
    bool contributes = true;
#ifdef OPENMW_CLEAR_COLOUR
    contributes = !clearColour || osg_FragColor.a != 0.0;
#endif
#if __VERSION__ >= 450 && @localShadows && (HAS_PIXEL_LIGHTING || (!@simpleLighting && (!@particle || @particlePointLighting)))
#ifdef PARTICLE_CORNERS
    bool localActive = localShadowsActive() && !PARTICLE_CORNERS;
#else
    bool localActive = localShadowsActive();
#endif
    vec3 diffuseLoss = vec3(0.0);
    vec3 specularLoss = vec3(0.0);
    vec4 diffuseExtra = vec4(0.0);
#if @particle && !HAS_PIXEL_LIGHTING && !(@additiveBlending && (@orderIndependent == 2 || @layerFront == 2) && !@layerDepth && !@shadowTermView && !defined(FORCE_OPAQUE))
    // Vertex-lit particles take losses first, holding fewer registers.
    if (localActive)
        localLightingLoss(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, contributes, diffuseLoss, specularLoss, diffuseExtra);
#endif
#endif
#if __VERSION__ >= 450
#ifdef OPENMW_LAYER_LIGHT
    // Layered surfaces share the sky volume.
    vec2 layerShares = layerLightAt(passViewPos);
#if @classicShadows
    float shadowing = unshadowedLightRatio(-passViewPos.z, contributes);
#else
    float shadowing = layerShares.x;
#endif
#elif defined(OPENMW_SUN_VOLUME)
    // Blended draws and particles read the volume's sun.
#if @particle
    const bool sunVolume = true;
#else
    const bool sunVolume = surfaceBlended;
#endif
    float shadowing = sunVolume ? layerLightAt(passViewPos).x : unshadowedLightRatio(-passViewPos.z);
#else
    float shadowing = unshadowedLightRatio(-passViewPos.z, contributes);
#endif
#else
    float shadowing = unshadowedLightRatio(-passViewPos.z, contributes);
#endif
#if __VERSION__ >= 450 && @shadowTermView
    osg_FragColor = shadowTermColour(shadowing);
#if @orderIndependent && @layerInterlock
    discard;
#else
    return;
#endif
#endif
#if __VERSION__ >= 450 && (!defined(OPENMW_LAYER_LIGHT) || @classicShadows)
#ifdef OPENMW_SUN_VOLUME
    // The volume already holds these terms.
    if (!sunVolume)
    {
#endif
#if SHADOWS && @distantShadows
    shadowing = min(shadowing, distantShadowRatio(passViewPos, viewNormal, -passViewPos.z, true));
#endif
#if @cloudShadows
    shadowing *= cloudShadow(passViewPos);
#endif
#if @waterCaustics
    shadowing *= causticLight(passViewPos, fwidth(passViewPos));
#endif
#ifdef OPENMW_SUN_VOLUME
    }
#endif
#endif
#if __VERSION__ >= 450
#if @ambientOcclusion && @sunContact && !@particle
    // Short sun rays ground what touches the surface.
    shadowing = min(shadowing, sunContactAt(gl_FragCoord.xy));
#endif
#if @particle && @simpleLighting && @classicShadows
    // OpenGL's sky root turns shadows off for weather.
    shadowing = 1.0;
#endif
    float occlusion = 1.0;
#endif
    vec3 lighting, specular;
#if __VERSION__ >= 450
    vec3 bounce = vec3(0.0);
#endif
#if HAS_VERTEX_LIGHTING
    if (!useObjectPerPixelLighting())
    {
#if __VERSION__ >= 450
#if @particle
    // Fully lit particles skip the shaded inputs.
    if (shadowing == 1.0)
    {
        lighting = passLighting;
        specular = passSpecular;
    }
    else
    {
        lighting = mix(shadedLighting, passLighting, shadowing);
        specular = mix(shadedSpecular, passSpecular, shadowing);
    }
#else
    lighting = mix(shadedLighting, passLighting, shadowing);
#if @surfaceWeather
    lighting = mix(lighting, mix(shadedSnow, passSnow, shadowing), snow);
#endif
    specular = mix(shadedSpecular, passSpecular, shadowing);
#endif
#else
    lighting = mix(shadedLighting, passLighting, shadowing);
    specular = mix(shadedSpecular, passSpecular, shadowing);
#endif
#if __VERSION__ >= 450
#if @surfaceWeather && !@particle
    specular += surfaceGlint(passViewPos, viewNormal, water, shadowing);
#endif
#if @ambientOcclusion && !@particle
    vec3 ambient = passAmbient;
#if @surfaceWeather && !@particle
    ambient = mix(ambient, snowAmbient, snow);
#endif
    occlusion = ambientOcclusionAt(gl_FragCoord.xy, passViewPos, viewNormal);
    lighting = max(lighting - ambient * (1.0 - occlusion), vec3(0.0));
#endif
#endif
    }
#if HAS_PIXEL_LIGHTING
    else
#endif
#endif
#if HAS_PIXEL_LIGHTING
    {
    float shininess = material.shininess;
    vec3 specularColor = getSpecularColor(material, passColor).xyz;
#if @fallbackSpecularMap
    if (useFallbackSpecularMap())
    {
        vec4 specTex = sampleFallbackSpecularMap(fallbackSpecularMapUV);
        shininess = specTex.a * 255.0;
        specularColor = specTex.xyz;
    }
#endif
#if @specularMap
    if (useOrdinarySpecularMap())
    {
        vec4 specTex = sampleSpecularMap(specularMapUV);
        shininess = specTex.a * 255.0;
        specularColor = specTex.xyz;
    }
#endif
    vec3 diffuseLight, ambientLight, specularLight;
#if __VERSION__ >= 450 && @surfaceWeather && !@particle
    // The water film's highlight takes over as it wets.
    shininess = mix(shininess, surfaceShininess(water), smoothstep(0.0, 0.1, surfaceGloss(water)));
#endif

#if __VERSION__ >= 450 && @backlitFoliage && @gpuMaterial && !@particle
    if (materialFoliage())
        setLeafTransmit(FOLIAGE_POINT);
#endif
    doLighting(gl_FragCoord.xy, passViewPos, viewNormal, shininess, shadowing, contributes, diffuseLight, ambientLight, specularLight);
#if __VERSION__ >= 450 && @ambientOcclusion && @sunContact && @pointContact && !@particle
    // Short rays toward the strongest lamps ground what touches.
    diffuseLight -= lampDiffuse() * (1.0 - lampContactAt(gl_FragCoord.xy));
#endif
#if __VERSION__ >= 450
    vec3 ambientShade = vec3(1.0);
#if (@skyLight || @skyVisibility) && !@particle
#ifdef OPENMW_LAYER_LIGHT
    ambientShade *= layerSkyAmbient(viewNormal, layerShares.y);
#else
    if (contributes)
        ambientShade *= weatherAmbient(passViewPos, viewNormal, true);
#endif
#endif
#if @ambientOcclusion && !@particle
    if (contributes)
        occlusion = ambientOcclusionAt(gl_FragCoord.xy, passViewPos, viewNormal);
    ambientShade *= occlusion;
#endif
#if @gpuMaterial
    // Spell effects take their own sun ambient, unshaded.
    vec4 ownAmbient = materialSunAmbient();
    ambientShade = mix(ambientShade, vec3(1.0), ownAmbient.w);
    ambientLight += (ownAmbient.rgb - sun.ambient.rgb) * ownAmbient.w;
#endif
    ambientLight *= ambientShade;
    // Bounce takes occlusion, not the sky's share.
    bounce = indirectLighting(occlusion, passViewPos, ambientLight, surfaceBlended, contributes);
    // Negative lights take ambient light only, keeping its hue.
    float left = ambientLeft(ambientLight + bounce);
    ambientLight *= left;
    bounce *= left;
#endif

    lighting = diffuseColor.xyz * diffuseLight + getAmbientColor(material, passColor).xyz * ambientLight + getEmissionColor(material, passColor).xyz * material.emissiveMult;
#if __VERSION__ >= 450 && @surfaceWeather && !@particle
    lighting += (getAmbientColor(material, vec4(1.0)).xyz - getAmbientColor(material, passColor).xyz) * ambientLight * snow;
#endif
    specular = specularColor * specularLight * material.specStrength;
#if __VERSION__ >= 450 && @surfaceWeather && !@particle
    specular = mix(specular, specularLight * (surfaceFresnel(passViewPos, viewNormal, water) * surfacePeak(water)), surfaceGloss(water));
#endif
#if __VERSION__ >= 450
    // Local shadows subtract before the clamp.
#else
    clampLighting(lighting);
#endif
    }
#endif
#if __VERSION__ >= 450
#if @ambientOcclusion && !@particle
    // Mirror occlusion here frees occlusion before local shadows.
#if @envMap && !@preLightEnv
    // Environment maps are sharp mirrors; glows keep their light.
#if @gpuMaterial
    if (!materialGlow())
#endif
        envEffect *= specularOcclusion(occlusion, passViewPos, viewNormal, 0.0);
#endif
#if @surfaceWeather
    float skyShade = specularOcclusion(occlusion, passViewPos, viewNormal, surfaceRoughness(water));
#endif
#endif
#if @localShadows && (HAS_PIXEL_LIGHTING || (!@simpleLighting && (!@particle || @particlePointLighting)))
    if (localActive)
    {
#if !(@particle && @additiveBlending && (@orderIndependent == 2 || @layerFront == 2) && !@layerDepth && !@shadowTermView && !defined(FORCE_OPAQUE)) && !(@particle && !HAS_PIXEL_LIGHTING)
        localLightingLoss(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, contributes, diffuseLoss, specularLoss, diffuseExtra);
#endif
#if @ambientOcclusion && @sunContact && @pointContact && !@particle && HAS_PIXEL_LIGHTING
        // Shadows take their share of what the rays left.
        diffuseLoss *= lampContactAt(gl_FragCoord.xy);
#endif
        lighting = max(lighting - diffuseColor.xyz * diffuseLoss, vec3(0.0));
        // Extended reach preserves emission and some bounce.
        vec3 emission = clamp(getEmissionColor(material, passColor).xyz * material.emissiveMult, vec3(0.0), lighting);
        lighting = max(lighting - diffuseColor.xyz * diffuseExtra.xyz,
            lighting * (1.0 - 0.7 * diffuseExtra.w) + emission * (0.7 * diffuseExtra.w));
        specular = max(specular - specularLoss, vec3(0.0));
    }
#endif
#if HAS_PIXEL_LIGHTING
    if (useObjectPerPixelLighting())
    {
        lighting += getAmbientColor(material, passColor).xyz * bounce;
        clampLighting(lighting);
    }
#endif
#if @backlitFoliage && @gpuMaterial && !@particle
    if (materialFoliage())
        lighting += diffuseColor.xyz * foliageTransmission(passViewPos) * shadowing;
#endif
#if @surfaceWeather && !@particle
    vec3 skyMirror = surfaceReflection(passViewPos, viewNormal, water);
#if @ambientOcclusion
    skyMirror *= skyShade;
#endif
    specular = (specular + skyMirror) * (1.0 - matte);
    lighting *= surfaceTransmission(passViewPos, viewNormal, water);
#endif
#endif

    osg_FragColor.xyz = osg_FragColor.xyz * lighting + specular;

#if @envMap && !@preLightEnv
    osg_FragColor.xyz += envEffect;
#endif

#if @emissiveMap
    if (hasMap(@emissiveMapIndex))
        osg_FragColor.xyz += sampleEmissiveMap(emissiveMapUV).xyz;
#endif

    if (contributes)
        osg_FragColor = applyFogAtPos(osg_FragColor, passViewPos, near, far);

#if !defined(FORCE_OPAQUE) && @softParticles && !defined(OPENMW_EARLY_LAYER_SOFT)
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
    // having testing & blending isn't enough - we need to write an opaque pixel to be opaque
    osg_FragColor.a = 1.0;
#endif

#if __VERSION__ >= 450
#if @gpuInstanced && !@depthAlpha && !@fadeBlend && !@ditherFade && (@orderIndependent || @waterSide)
    if ((gpuFade & 256) != 0)
    {
#if @waterSide && !@orderIndependent && !@particle
        discardIf(fadeHoles && staticFadeDiscards(gl_FragCoord.xy, gpuFade));
#else
        discardIf(staticFadeDiscards(gl_FragCoord.xy, gpuFade));
#endif
    }
    else
        osg_FragColor.a *= 1.0 - float(gpuFade & 127) / 127.0;
#endif
#if @fadeBlend
    // A fading actor blends by its opacity.
    osg_FragColor.a *= intBitsToFloat(gpuFade);
#if @fadeCover
    // The share of the body's fade this part leaves.
    float bodyFade = intBitsToFloat(gpuFade);
    osg_FragColor.a = (bodyFade - osg_FragColor.a) / max(1.0 - osg_FragColor.a, 1e-4);
#endif
#endif
#endif

#if __VERSION__ >= 450 && @surfaceWeather && !@particle && !@alphaToCoverage
    // Unblended alpha is free to carry the standing water.
    if (!surfaceBlended)
        osg_FragColor.a = water.puddle > 0.0 ? PUDDLE_MARK + water.puddle : min(osg_FragColor.a, 1.0);
#endif

#if !defined(FORCE_OPAQUE) && !@disableNormals
    osg_FragNormal.xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();

#if __VERSION__ >= 450 && @particle && @gpuMaterial
    // Spell effects clamp at one, as OpenGL's scene does.
    if (spellClamp)
        osg_FragColor.rgb = clamp(osg_FragColor.rgb, vec3(0.0), vec3(1.0));
#endif

    OPENMW_FINISH_ALPHA

#if __VERSION__ >= 450 && @layerFront
    osg_FragColor.rgb = layerFront(osg_FragColor.rgb);
#endif

#if __VERSION__ >= 450 && @orderIndependent
#if @orderIndependent == 4
    // Its blend scales the scene on this side only.
    if (!layerSide(passViewPos))
        discard;
#endif
#if @layerInterlock
    uint64_t layer = layerValue(osg_FragColor);
    // A shed multiply still blends.
#if @orderIndependent != 4
    if (layerSkip(layer, passViewPos))
        discard;
#endif
    beginInvocationInterlockARB();
    uint64_t shed = layerStore(layer, passViewPos);
    endInvocationInterlockARB();
    if (shed != LAYER_EMPTY)
    {
        u32vec2 at = u32vec2(gl_FragCoord.xy);
        layerSpill(shed, at.y * layerParams.width + at.x);
    }
#else
    layerStore(osg_FragColor, passViewPos);
#endif
#if @orderIndependent != 4
    discard;
#endif
#endif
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

#if @darkMap
uniform sampler2D darkMap;
varying vec2 darkMapUV;
#endif

#if @detailMap
uniform sampler2D detailMap;
varying vec2 detailMapUV;
#endif

#if @decalMap
uniform sampler2D decalMap;
varying vec2 decalMapUV;
#endif

#if @emissiveMap
uniform sampler2D emissiveMap;
varying vec2 emissiveMapUV;
#endif

#if @normalMap
uniform sampler2D normalMap;
varying vec2 normalMapUV;
#endif

#if @envMap
uniform sampler2D envMap;
varying vec2 envMapUV;
uniform vec4 envMapColor;
#endif

#if @specularMap
uniform sampler2D specularMap;
varying vec2 specularMapUV;
#endif

#if @fallbackNormalMap
uniform sampler2D fallbackNormalMap;
varying vec2 fallbackNormalMapUV;
#endif
#if @fallbackSpecularMap
uniform sampler2D fallbackSpecularMap;
varying vec2 fallbackSpecularMapUV;
#endif

#if @bumpMap
uniform sampler2D bumpMap;
varying vec2 bumpMapUV;
uniform vec2 envMapLumaBias;
uniform mat2 bumpMapMatrix;
#endif

#if @glossMap
uniform sampler2D glossMap;
varying vec2 glossMapUV;
#endif

uniform float alphaRef;
uniform float distortionStrength;
uniform float alpha;
uniform float actorFade;

#include "lib/light/objectlighting.glsl"

centroid varying vec4 passColor;

#if HAS_VERTEX_LIGHTING
centroid varying vec3 shadedLighting;
centroid varying vec3 shadedSpecular;
centroid varying vec3 passLighting;
centroid varying vec3 passSpecular;
#endif
#if HAS_PIXEL_LIGHTING
#include "lib/light/clamp.glsl"
#endif
varying vec3 passViewPos;
varying vec3 passNormal;
#if @normalMap || @fallbackNormalMap || @diffuseParallax
varying vec4 passTangent;
#endif

#if @additiveBlending
#define ADDITIVE_BLENDING
#endif

#include "lib/core/fragment.h.glsl"
#include "lib/material/parallax.glsl"
#include "lib/material/alpha.glsl"
#include "lib/util/distortion.glsl"

#include "fog.glsl"
#include "lib/material/vertexcolors.glsl"
#include "shadows_fragment.glsl"
#include "compatibility/normals.glsl"

#if @softParticles
#include "lib/particle/soft.glsl"

uniform float particleSize;
uniform bool particleFade;
uniform float softFalloffDepth;
#endif

#if @particleOcclusion
#include "lib/particle/occlusion.glsl"
uniform sampler2D orthoDepthMap;
varying vec3 orthoDepthMapCoord;
#endif

void main()
{
#if @particleOcclusion
    applyOcclusionDiscard(orthoDepthMapCoord, texture2D(orthoDepthMap, orthoDepthMapCoord.xy * 0.5 + 0.5).r);
#endif

    Material material = getMaterial();

    // only offset diffuse and normal maps for now, other textures are more likely to be using a completely different UV set
    vec2 offset = vec2(0.0);

#if @parallax || @fallbackParallax || @diffuseParallax
    bool useParallax = false;
    float height = 0.0;
#if @fallbackParallax && @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        height = texture2D(fallbackNormalMap, fallbackNormalMapUV).a;
        useParallax = true;
    }
#endif
#if @parallax && @normalMap
    if (!useParallax && useOrdinaryNormalMap())
    {
        height = texture2D(normalMap, normalMapUV).a;
        useParallax = true;
    }
#endif
#if @diffuseParallax
    if (!useParallax)
    {
        height = texture2D(diffuseMap, diffuseMapUV).a;
        useParallax = true;
    }
#endif
    if (useParallax)
        offset = getParallaxOffset(transpose(normalToViewMatrix) * normalize(-passViewPos), height);
#endif

vec2 screenCoords = gl_FragCoord.xy / screenRes;

#if @diffuseMap
    gl_FragData[0] = texture2D(diffuseMap, diffuseMapUV + offset);

#if defined(DISTORTION) && DISTORTION
    gl_FragData[0].a *= getDiffuseColor(material, passColor).a;
    gl_FragData[0] = applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords / @distorionRTRatio).x);
    return;
#endif

#if @diffuseParallax
    gl_FragData[0].a = 1.0;
#else
    gl_FragData[0].a *= coveragePreservingAlphaScale(diffuseMap, diffuseMapUV + offset);
#endif
#else
    gl_FragData[0] = vec4(1.0);
#endif

    vec4 diffuseColor = getDiffuseColor(material, passColor);
    gl_FragData[0].a *= diffuseColor.a * alpha * actorFade;

#if @darkMap
    gl_FragData[0] *= texture2D(darkMap, darkMapUV);
    gl_FragData[0].a *= coveragePreservingAlphaScale(darkMap, darkMapUV);
#endif

    gl_FragData[0].a = alphaTest(gl_FragData[0].a, alphaRef);

    vec3 viewNormal = normalize(gl_NormalMatrix * passNormal);
#if @fallbackNormalMap
    if (useFallbackNormalMap())
    {
        vec4 normalTex = texture2D(fallbackNormalMap, fallbackNormalMapUV + offset);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @fallbackReconstructNormalZ
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
        viewNormal = normalToView(normal);
    }
#endif
#if @normalMap
    if (useOrdinaryNormalMap())
    {
        vec4 normalTex = texture2D(normalMap, normalMapUV + offset);
        vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @reconstructNormalZ
        normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
        viewNormal = normalToView(normal);
    }
#endif

    vec3 viewVec = normalize(passViewPos);

#if @detailMap
    gl_FragData[0].xyz *= texture2D(detailMap, detailMapUV).xyz * 2.0;
#endif

#if @decalMap
    vec4 decalTex = texture2D(decalMap, decalMapUV);
    gl_FragData[0].xyz = mix(gl_FragData[0].xyz, decalTex.xyz, decalTex.a * diffuseColor.a);
#endif

#if @envMap

    vec2 envTexCoordGen = envMapUV;
    float envLuma = 1.0;

#if @normalMap || @fallbackNormalMap
    // if using normal map + env map, take advantage of per-pixel normals for envTexCoordGen
    if (useObjectNormalMap())
    {
        vec3 r = reflect( viewVec, viewNormal );
        float m = 2.0 * sqrt( r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0) );
        envTexCoordGen = vec2(r.x/m + 0.5, r.y/m + 0.5);
    }
#endif

#if @bumpMap
    vec4 bumpTex = texture2D(bumpMap, bumpMapUV);
    envTexCoordGen += bumpTex.rg * bumpMapMatrix;
    envLuma = clamp(bumpTex.b * envMapLumaBias.x + envMapLumaBias.y, 0.0, 1.0);
#endif

    vec3 envEffect = texture2D(envMap, envTexCoordGen).xyz * envMapColor.xyz * envLuma;

#if @glossMap
    envEffect *= texture2D(glossMap, glossMapUV).xyz;
#endif

#if @preLightEnv
    gl_FragData[0].xyz += envEffect;
#endif

#endif

    float shadowing = unshadowedLightRatio(-passViewPos.z);
    vec3 lighting, specular;
#if HAS_VERTEX_LIGHTING
    if (!useObjectPerPixelLighting())
    {
        lighting = mix(shadedLighting, passLighting, shadowing);
        specular = mix(shadedSpecular, passSpecular, shadowing);
    }
#if HAS_PIXEL_LIGHTING
    else
#endif
#endif
#if HAS_PIXEL_LIGHTING
    {
        float shininess = material.shininess;
        vec3 specularColor = getSpecularColor(material, passColor).xyz;
#if @fallbackSpecularMap
        if (useFallbackSpecularMap())
        {
            vec4 specTex = texture2D(fallbackSpecularMap, fallbackSpecularMapUV);
            shininess = specTex.a * 255.0;
            specularColor = specTex.xyz;
        }
#endif
#if @specularMap
        if (useOrdinarySpecularMap())
        {
            vec4 specTex = texture2D(specularMap, specularMapUV);
            shininess = specTex.a * 255.0;
            specularColor = specTex.xyz;
        }
#endif
        vec3 diffuseLight, ambientLight, specularLight;

        doLighting(gl_FragCoord.xy, passViewPos, viewNormal, shininess, shadowing, true, diffuseLight, ambientLight, specularLight);

        lighting = diffuseColor.xyz * diffuseLight + getAmbientColor(material, passColor).xyz * ambientLight + getEmissionColor(material, passColor).xyz * material.emissiveMult;
        specular = specularColor * specularLight * material.specStrength;
        clampLighting(lighting);
    }
#endif

    gl_FragData[0].xyz = gl_FragData[0].xyz * lighting + specular;

#if @envMap && !@preLightEnv
    gl_FragData[0].xyz += envEffect;
#endif

#if @emissiveMap
    gl_FragData[0].xyz += texture2D(emissiveMap, emissiveMapUV).xyz;
#endif

    gl_FragData[0] = applyFogAtPos(gl_FragData[0], passViewPos, near, far);

#if !defined(FORCE_OPAQUE) && @softParticles
    gl_FragData[0].a *= calcSoftParticleFade(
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
    // having testing & blending isn't enough - we need to write an opaque pixel to be opaque
    gl_FragData[0].a = 1.0;
#endif

#if !defined(FORCE_OPAQUE) && !@disableNormals
    gl_FragData[1].xyz = viewNormal * 0.5 + 0.5;
#endif

    applyShadowDebugOverlay();
}

#endif
