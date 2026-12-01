#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

osg_Varying(vec2, uv)
#if __VERSION__ >= 450 && @gpuInstanced && @gpuMaterial && @forcePPL && @surfaceWeather && @blendMap && !@normalMap && !@specularMap && !@parallax
#define TERRAIN_PAIR 1
osg_VaryingFlat(uvec2, terrainPair)
#endif

osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)

#if !@forcePPL
osg_VaryingCentroid(vec3, shadedLighting)
osg_VaryingCentroid(vec3, shadedSpecular)
osg_VaryingCentroid(vec3, passLighting)
osg_VaryingCentroid(vec3, passSpecular)
#if __VERSION__ >= 450
#if @surfaceWeather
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
#else
#include "lib/light/clamp.glsl"
#endif
osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)

#include "lib/core/fragment.h.glsl"

#include "lib/material/vertexcolors.glsl"
#if __VERSION__ >= 450
#define SHADOW_REGION_FROM_VIEW
#endif
#include "shadows_fragment.glsl"

#include "lib/material/parallax.glsl"
#include "fog.glsl"
#include "compatibility/normals.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#include "lib/light/surface.glsl"
#endif

osg_VaryingCentroid(vec4, passColor)

#if defined(TERRAIN_PAIR) && !@shadowTermView && !@useShadowDebugOverlay
#define TERRAIN_BLANK 1
// True when all four lanes of the quad hold it.
bool quadAll(bool value)
{
    float own = value ? 1.0 : 0.0;
    float across = abs(dFdxFine(own)) + abs(dFdyFine(own));
    float sides = across == 0.0 ? own : 0.0;
    return sides - abs(dFdxFine(sides)) > 0.5;
}
#endif

void main()
{
    Material material = getMaterial();

    vec2 adjustedUV = transformUV(0, uv);

#if @detailFade
    // Detail maps fade out before composite chunks.
    float detailFade = clamp((euclideanDepth - @detailFadeStart) / (@detailFadeEnd - @detailFadeStart), 0.0, 1.0);
#else
    float detailFade = 0.0;
#endif

#if @parallax
    float height = sampleNormalMap(adjustedUV).a;
    adjustedUV += getParallaxOffset(transpose(normalToViewMatrix) * normalize(-passViewPos), height) * (1.0 - detailFade);
#endif
#ifdef TERRAIN_BLANK
    // Dry quads without colour end as the full path would.
    float ownAlpha = getDiffuseColor(material, passColor).a * sampleBlendMap(transformUV(1, uv)).a;
    bool pairDry = weather.levels.w > 0.0 && weather.levels.z == 0.0 && surfaceAmounts(passViewPos) == vec4(0.0);
    bool blank = terrainPair.x != 0u ? terrainPair.y == 2u : ownAlpha == 0.0;
    if (quadAll(pairDry && blank))
    {
        osg_FragColor = vec4(0.0);
#if !@disableNormals
        osg_FragNormal = vec4(normalize(osg_NormalMatrix * passNormal) * 0.5 + 0.5, ownAlpha);
#endif
        return;
    }
#endif
    vec4 diffuseTex = sampleDiffuseMap(adjustedUV);
    osg_FragColor = vec4(diffuseTex.xyz, 1.0);

    vec4 diffuseColor = getDiffuseColor(material, passColor);
#ifdef TERRAIN_BLANK
    osg_FragColor.a = ownAlpha;
#else
    osg_FragColor.a *= diffuseColor.a;

#if @blendMap
    vec2 blendMapUV = transformUV(1, uv);
    osg_FragColor.a *= sampleBlendMap(blendMapUV).a;
#endif
#endif

#ifdef TERRAIN_PAIR
    float normalAlpha = osg_FragColor.a;
#endif
#ifdef TERRAIN_BLANK
    vec2 pairDx = dFdx(uv);
    vec2 pairDy = dFdy(uv);
    if (terrainPair.x != 0u && pairDry)
    {
        if (terrainPair.y == 1u)
        {
            vec4 partner = terrainPartner(terrainPair.x - 1u, uv, pairDx, pairDy);
            float weight = partner.a * diffuseColor.a;
            float total = osg_FragColor.a + weight;
            if (total > 0.0)
                osg_FragColor.rgb = (osg_FragColor.rgb * osg_FragColor.a + partner.rgb * weight) / total;
            osg_FragColor.a = total;
        }
        else
            osg_FragColor = vec4(0.0);
    }
#endif

    bool contributes = true;
#if __VERSION__ >= 450 && @blendMap && !@shadowTermView
    contributes = osg_FragColor.a != 0.0;
#endif

#if @normalMap
    vec4 normalTex = sampleNormalMap(adjustedUV);
    vec3 normal = normalTex.xyz * 2.0 - 1.0;
#if @reconstructNormalZ
#if __VERSION__ >= 450
    normal.z = reconstructNormalZ(normal.xy);
#else
    normal.z = sqrt(1.0 - dot(normal.xy, normal.xy));
#endif
#endif
    vec3 viewNormal = normalToView(mix(normal, vec3(0.0, 0.0, 1.0), detailFade));
#else
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#endif

#if __VERSION__ >= 450 && @surfaceWeather
#if @parallax
    float puddleHeight = height;
#else
    float puddleHeight = -1.0;
#endif
    vec4 amounts = surfaceAmounts(passViewPos);
    // Puddles lie on the land itself, not its normal map.
    SurfaceWater water = surfaceWater(
        amounts, passViewPos, normalize(osg_NormalMatrix * passNormal), osg_FragColor.xyz, false, puddleHeight);
    osg_FragColor.xyz = surfaceAlbedo(osg_FragColor.xyz, water);
    // Dust settles matte like snow; snow settles over both.
    vec2 covers = surfaceCovers(amounts, passViewPos, viewNormal, false);
    float dust = covers.x;
    float snow = covers.y;
    vec3 faceNormal = normalize(osg_NormalMatrix * passNormal);
    osg_FragColor.xyz = mix(osg_FragColor.xyz, surfaceDustColour(amounts, passViewPos, faceNormal, dust, viewNormal), dust);
    vec3 snowColour = surfaceSnowColour(amounts, passViewPos, faceNormal, snow, viewNormal);
    osg_FragColor.xyz = mix(osg_FragColor.xyz, snowColour, snow);
    diffuseColor.rgb = mix(diffuseColor.rgb, getDiffuseColor(material, vec4(1.0)).rgb, snow);
    float matte = max(dust, snow);
    viewNormal = surfaceNormal(viewNormal, water);
#endif
    float shadowing = unshadowedLightRatio(linearDepth, contributes);
#if __VERSION__ >= 450 && @shadowTermView
    osg_FragColor = shadowTermColour(shadowing);
    return;
#endif
#if __VERSION__ >= 450
#if SHADOWS && @distantShadows
    shadowing = min(shadowing, distantShadowRatio(passViewPos, viewNormal, linearDepth, false));
#endif
#if @cloudShadows
    shadowing *= cloudShadow(passViewPos);
#endif
#if @waterCaustics
    shadowing *= causticLight(passViewPos, fwidth(passViewPos));
#endif
#if @ambientOcclusion && @sunContact
    // Short sun rays ground what touches the surface.
    shadowing = min(shadowing, sunContactAt(gl_FragCoord.xy));
#endif
    float occlusion = 1.0;
#endif
    vec3 lighting, specular;
#if !@forcePPL
    lighting = mix(shadedLighting, passLighting, shadowing);
#if __VERSION__ >= 450 && @surfaceWeather
    lighting = mix(lighting, mix(shadedSnow, passSnow, shadowing), snow);
#endif
    specular = mix(shadedSpecular, passSpecular, shadowing);
#if __VERSION__ >= 450
#if @surfaceWeather
    specular += surfaceGlint(passViewPos, viewNormal, water, shadowing);
#endif
#if @ambientOcclusion
    vec3 ambient = passAmbient;
#if @surfaceWeather
    ambient = mix(ambient, snowAmbient, snow);
#endif
    occlusion = ambientOcclusionAt(gl_FragCoord.xy, passViewPos, viewNormal);
    lighting = max(lighting - ambient * (1.0 - occlusion), vec3(0.0));
#endif
#endif
#else
#if @specularMap
    float shininess = mix(128.0, material.shininess, detailFade);
    vec3 specularColor = mix(vec3(diffuseTex.a), getSpecularColor(material, passColor).xyz, detailFade);
#else
    float shininess = material.shininess;
    vec3 specularColor = getSpecularColor(material, passColor).xyz;
#endif
    vec3 diffuseLight, ambientLight, specularLight;
#if __VERSION__ >= 450 && @surfaceWeather
    // The water film's highlight takes over as it wets.
    shininess = mix(shininess, surfaceShininess(water), smoothstep(0.0, 0.1, surfaceGloss(water)));
#endif
    doLighting(gl_FragCoord.xy, passViewPos, viewNormal, shininess, shadowing, contributes, diffuseLight, ambientLight, specularLight);
#if __VERSION__ >= 450
    if (contributes)
    {
#if @ambientOcclusion && @sunContact && @pointContact
        // Short rays toward the strongest lamps ground what touches.
        diffuseLight -= lampDiffuse() * (1.0 - lampContactAt(gl_FragCoord.xy));
#endif
#if @skyLight || @skyVisibility
        ambientLight *= weatherAmbient(passViewPos, viewNormal, false);
#endif
#if @ambientOcclusion
        occlusion = ambientOcclusionAt(gl_FragCoord.xy, passViewPos, viewNormal);
        ambientLight *= occlusion;
#endif
    }
    // Bounce takes occlusion, not the sky's share.
    vec3 bounce = indirectLighting(occlusion, passViewPos, ambientLight, false, contributes);
    // Negative lights take ambient light only, keeping its hue.
    float left = ambientLeft(ambientLight + bounce);
    ambientLight *= left;
    bounce *= left;
#endif
    lighting = diffuseColor.xyz * diffuseLight + getAmbientColor(material, passColor).xyz * ambientLight + getEmissionColor(material, passColor).xyz;
#if __VERSION__ >= 450 && @surfaceWeather
    lighting += (getAmbientColor(material, vec4(1.0)).xyz - getAmbientColor(material, passColor).xyz) * ambientLight * snow;
#endif
    specular = specularColor * specularLight;
#if __VERSION__ >= 450 && @surfaceWeather
    specular = mix(specular, specularLight * (surfaceFresnel(passViewPos, viewNormal, water) * surfacePeak(water)), surfaceGloss(water));
#endif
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
        localLightingLoss(gl_FragCoord.xy, passViewPos, viewNormal, material.shininess, contributes, diffuseLoss, specularLoss, diffuseExtra);
#if @ambientOcclusion && @sunContact && @pointContact && @forcePPL
        // Shadows take their share of what the rays left.
        diffuseLoss *= lampContactAt(gl_FragCoord.xy);
#endif
        lighting = max(lighting - diffuseColor.xyz * diffuseLoss, vec3(0.0));
        // Extended reach leaves the bounce light.
        lighting = max(lighting - diffuseColor.xyz * diffuseExtra.xyz, lighting * (1.0 - 0.7 * diffuseExtra.w));
        specular = max(specular - specularLoss, vec3(0.0));
    }
#endif
#if @forcePPL
    lighting += getAmbientColor(material, passColor).xyz * bounce;
    clampLighting(lighting);
#endif
    if (contributes)
    {
#if @surfaceWeather
        vec3 skyMirror = surfaceReflection(passViewPos, viewNormal, water);
#if @ambientOcclusion
        skyMirror *= specularOcclusion(occlusion, passViewPos, viewNormal, surfaceRoughness(water));
#endif
        specular = (specular + skyMirror) * (1.0 - matte);
        lighting *= surfaceTransmission(passViewPos, viewNormal, water);
#endif
#endif

        osg_FragColor.xyz = osg_FragColor.xyz * lighting + specular;

        osg_FragColor = applyFogAtDist(osg_FragColor, passViewPos, euclideanDepth, linearDepth, near, far);
#if __VERSION__ >= 450
    }
#endif

#if !@disableNormals
    // Terrain normals are now additively blended the same way as terrain color is, thus using color's alpha.
#ifdef TERRAIN_PAIR
    osg_FragNormal = vec4(viewNormal * 0.5 + 0.5, normalAlpha);
#else
    osg_FragNormal = vec4(viewNormal * 0.5 + 0.5, osg_FragColor.a);
#endif
#endif

#if __VERSION__ >= 450 && @surfaceWeather
    if (weather.levels.w > 0.0)
    {
#if @blendMap
        // Layers add alpha squared; each carries its mark share.
        float mark = PUDDLE_MARK + water.puddle;
        osg_FragColor = vec4(osg_FragColor.xyz * sqrt(osg_FragColor.a / mark), sqrt(osg_FragColor.a * mark));
#else
        osg_FragColor.a = PUDDLE_MARK + water.puddle;
#endif
    }
#endif

    applyShadowDebugOverlay();
}
