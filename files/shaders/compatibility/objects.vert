#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial
#pragma import_defines(OPENMW_NO_CLIP)
#if __VERSION__ >= 450
#pragma import_defines(OPENMW_PULL_VERTEX)
#endif

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_vertex.glsl"
#include "lib/light/objectlighting.glsl"
#if @fallbackNormalMap
osg_Varying(vec2, fallbackNormalMapUV)
#endif
#if @fallbackSpecularMap
osg_Varying(vec2, fallbackSpecularMapUV)
#endif

#if __VERSION__ >= 450 && defined(OPENMW_PULL_VERTEX)
#include "lib/core/pullvertex.glsl"
#endif
#include "lib/core/scene.glsl"

#if @diffuseMap
#if @particle && @simpleLighting
osg_VaryingCentroid(vec2, diffuseMapUV)
#else
osg_Varying(vec2, diffuseMapUV)
#endif
#endif

#if __VERSION__ >= 450 && @gpuUber && @gpuBindlessBindings && @normalMap && !@gpuUvSets && !@particle
// Other maps reuse diffuseMapUV or transform uberCoord per fragment.
#define UBER_SHARED_UV
osg_Varying(vec2, uberCoord)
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
#if @bumpMap
osg_Varying(vec2, bumpMapUV)
#endif

#if @specularMap
osg_Varying(vec2, specularMapUV)
#endif

#if @glossMap
osg_Varying(vec2, glossMapUV)
#endif
#endif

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
#include "lib/light/clamp.glsl"
#endif
osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)
#if __VERSION__ >= 450 && @faceNormalCorrection && HAS_PIXEL_LIGHTING && !@particle && @gpuInstanced
osg_Varying(float, passFaceted)
#endif

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

#include "lib/material/vertexcolors.glsl"
#if __VERSION__ >= 450
#define SHADOW_REGION_FROM_VIEW
#endif
#include "shadows_vertex.glsl"
#include "compatibility/normals.glsl"
#include "lib/view/depth.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#if @orderIndependent || @waterSide
#include "lib/core/waterside.glsl"
#endif
#endif

#if @particleOcclusion
osg_Varying(vec3, orthoDepthMapCoord)

osg_ParamsBegin(ObjectsVertexParams, 2, 23)
osg_Param(mat4, depthSpaceMatrix)
osg_ParamsEnd
#endif

osg_VaryingCentroid(vec4, passColor)

#if __VERSION__ >= 450
// The depth prepass needs the position alone.
invariant gl_Position;
#if @surfaceWeather
// A drop's glow beside a lamp at 1.
const float DROP_GLOW = 0.75;
#endif
#if @particle && @simpleLighting
// Drops scatter the bolt forward: gain, then lobe power.
const float DROP_FORWARD = 2.0;
const float DROP_FORWARD_LOBE = 6.0;
#endif
#if @localShadows && @particle && !HAS_PIXEL_LIGHTING && !@simpleLighting && @particlePointLighting
#if @gpuInstanced
// Set per pipeline: effects take local shadows per corner.
layout(constant_id = 5) const bool particleCorners = false;
#else
const bool particleCorners = true;
#endif
// A corner's light after its local shadow loss.
vec3 particleShadowed(vec3 lighting, vec3 diffuseColor, vec3 loss, vec4 extra, vec3 glow)
{
    lighting = max(lighting - diffuseColor * loss, vec3(0.0));
    // Extended reach preserves emission and some bounce.
    vec3 emission = clamp(glow, vec3(0.0), lighting);
    return max(lighting - diffuseColor * extra.xyz, lighting * (1.0 - 0.7 * extra.w) + emission * (0.7 * extra.w));
}
#endif
#endif

void main(void)
{
#ifdef OPENMW_PULL_VERTEX
    pullVertex();
#endif
    vec4 vertex = instanceWorld() * osg_Vertex;
    passNormal = instanceNormal() * osg_Normal.xyz;

#if @particleOcclusion
    mat4 model = osg_ViewMatrixInverse * osg_ModelViewMatrix;
    orthoDepthMapCoord = ((depthSpaceMatrix * model) * vec4(vertex.xyz, 1.0)).xyz;
#endif

    gl_Position = modelToClip(vertex);

    vec4 viewPos = modelToView(vertex);
#if __VERSION__ < 450 || !defined(OPENMW_NO_CLIP) || @orderIndependent || @waterSide
    osg_ClipVertex(viewPos);
#endif
#if __VERSION__ >= 450
#if @orderIndependent
    // A layer round rasterizes only its side of the water.
    gl_ClipDistance[1] = waterSideClip(viewPos.xyz, 0.0);
#elif @waterSide
    gl_ClipDistance[1] = waterSideClip(viewPos.xyz, WATER_SIDE_MARGIN);
#endif
#if @depthOnly && !@depthAlpha
    // The prepass derives the slot surface from it.
    passViewPos = viewPos.xyz;
    return;
#endif
#endif
    passColor = osg_Color;
    passViewPos = viewPos.xyz;
#if __VERSION__ >= 450 && @faceNormalCorrection && HAS_PIXEL_LIGHTING && !@particle && @gpuInstanced
    passFaceted = instanceFaceted();
#endif
    normalToViewMatrix = osg_NormalMatrix;

#if @normalMap || @diffuseParallax
    vec4 tangent = instanceTangent(osg_MultiTexCoord7);
    normalToViewMatrix *= generateTangentSpace(tangent, passNormal);
#endif

#if @envMap || HAS_VERTEX_LIGHTING || @shadows_enabled
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#endif

#if @envMap
    vec3 viewVec = normalize(viewPos.xyz);
    vec3 r = reflect( viewVec, viewNormal );
    float m = 2.0 * sqrt( r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0) );
    envMapUV = vec2(r.x/m + 0.5, r.y/m + 0.5);
#endif

#if @diffuseMap
    diffuseMapUV = mapUV(@diffuseMapIndex, @diffuseMapUV, osg_MultiTexCoord@diffuseMapUV);
#endif

#ifdef UBER_SHARED_UV
    uberCoord = osg_MultiTexCoord0.xy;
#else
#if @darkMap
    darkMapUV = mapUV(@darkMapIndex, @darkMapUV, osg_MultiTexCoord@darkMapUV);
#endif

#if @detailMap
    detailMapUV = mapUV(@detailMapIndex, @detailMapUV, osg_MultiTexCoord@detailMapUV);
#endif

#if @decalMap
    decalMapUV = mapUV(@decalMapIndex, @decalMapUV, osg_MultiTexCoord@decalMapUV);
#endif

#if @emissiveMap
    emissiveMapUV = mapUV(@emissiveMapIndex, @emissiveMapUV, osg_MultiTexCoord@emissiveMapUV);
#endif

#if @normalMap
    normalMapUV = mapUV(@normalMapIndex, @normalMapUV, osg_MultiTexCoord@normalMapUV);
#endif

#if @bumpMap
    bumpMapUV = mapUV(@bumpMapIndex, @bumpMapUV, osg_MultiTexCoord@bumpMapUV);
#endif

#if @specularMap
    specularMapUV = mapUV(@specularMapIndex, @specularMapUV, osg_MultiTexCoord@specularMapUV);
#endif

#if @glossMap
    glossMapUV = mapUV(@glossMapIndex, @glossMapUV, osg_MultiTexCoord@glossMapUV);
#endif
#endif


#if @fallbackNormalMap
    fallbackNormalMapUV = mapUV(@fallbackNormalMapIndex, @fallbackNormalMapUV, osg_MultiTexCoord@fallbackNormalMapUV);
#endif
#if @fallbackSpecularMap
    fallbackSpecularMapUV = mapUV(@fallbackSpecularMapIndex, @fallbackSpecularMapUV, osg_MultiTexCoord@fallbackSpecularMapUV);
#endif

#if HAS_VERTEX_LIGHTING
    Material material = getMaterial();
    vec3 emissionColor = getEmissionColor(material, passColor).rgb;
#if __VERSION__ >= 450
#if @surfaceWeather && !@particle
    if (skipLighting(material, vec4(1.0)))
#else
    if (skipLighting(material, passColor))
#endif
#else
    if (skipLighting(material, passColor))
#endif
    {
        shadedLighting = passLighting = emissionColor * material.emissiveMult;
        shadedSpecular = passSpecular = vec3(0.0);
#if __VERSION__ >= 450
#if @surfaceWeather && !@particle
        shadedSnow = passSnow = shadedLighting;
#if @ambientOcclusion
        snowAmbient = vec3(0.0);
#endif
#endif
#if @ambientOcclusion
        passAmbient = vec3(0.0);
#endif
#endif
    }
    else
    {
        // Handles edge case of off-screen vertices with clustered shading not being lit due to not mapping to any cluster
        vec2 screenCoord = clamp(clipToScreen(gl_Position), vec2(0.0), screenRes - vec2(1.0));
        float shininess = max(1e-4, material.shininess);
        vec3 viewDir = normalize(passViewPos);

        vec3 sunDiffuse, sunAmbient, sunSpecular, pointDiffuse, pointAmbient, pointSpecular;
        pointLighting(screenCoord, viewDir, passViewPos, viewNormal, shininess, pointDiffuse, pointAmbient, pointSpecular);
        directionalLighting(viewDir, viewNormal, shininess, sunDiffuse, sunAmbient, sunSpecular);
#if __VERSION__ >= 450
#if (@skyLight || @skyVisibility) && !@particle
        sunAmbient *= weatherAmbient(passViewPos, viewNormal, true);
#endif
#if @gpuMaterial
        // Spell effects take their own sun ambient, unshaded.
        vec4 ownAmbient = materialSunAmbient();
        sunAmbient = mix(sunAmbient, ownAmbient.rgb, ownAmbient.w);
#endif
#if @particle && @simpleLighting
        // A quarter from any side, more looking toward the bolt.
        float forward = pow(max(dot(viewDir, normalize(sun.position.xyz)), 0.0), DROP_FORWARD_LOBE);
        sunDiffuse += vec3((0.25 + DROP_FORWARD * forward) * weather.flash.x);
#endif
#if @surfaceWeather && @particle && @simpleLighting && @particlePointLighting
        // Drops and flakes catch the lamps they fall through.
        pointDiffuse += pointGlow(screenCoord, passViewPos, DROP_GLOW * weather.levels.w);
#endif
        // Negative lights take ambient light only, keeping its hue.
        float left = ambientLeft(pointAmbient + sunAmbient);
        pointAmbient *= left;
        sunAmbient *= left;
#endif
        vec3 diffuseColor = getDiffuseColor(material, passColor).rgb;
        vec3 ambientColor = getAmbientColor(material, passColor).rgb;
        vec3 specularColor = getSpecularColor(material, passColor).rgb;
        shadedLighting = diffuseColor * pointDiffuse + ambientColor * (pointAmbient + sunAmbient) + emissionColor * material.emissiveMult;
        shadedSpecular = specularColor * pointSpecular * material.specStrength;
        passLighting = shadedLighting + diffuseColor * sunDiffuse;
        passSpecular = shadedSpecular + specularColor * sunSpecular * material.specStrength;
#if __VERSION__ >= 450 && @localShadows && @particle && !@simpleLighting && @particlePointLighting && !(@additiveBlending && (@orderIndependent == 2 || @layerFront == 2) && !@layerDepth && !@shadowTermView)
        // Effects take local shadows per corner, objects per pixel.
        if (particleCorners && instanceEffect())
        {
            vec3 diffuseLoss, specularLoss;
            vec4 diffuseExtra;
            particleShadowLoss(screenCoord, passViewPos, viewNormal, shininess, diffuseLoss, specularLoss, diffuseExtra);
            vec3 glow = emissionColor * material.emissiveMult;
            shadedLighting = particleShadowed(shadedLighting, diffuseColor, diffuseLoss, diffuseExtra, glow);
            passLighting = particleShadowed(passLighting, diffuseColor, diffuseLoss, diffuseExtra, glow);
            shadedSpecular = max(shadedSpecular - specularLoss, vec3(0.0));
            passSpecular = max(passSpecular - specularLoss, vec3(0.0));
        }
#endif
#if __VERSION__ >= 450
#if @surfaceWeather && !@particle
        vec3 snowDiffuse = getDiffuseColor(material, vec4(1.0)).rgb;
        vec3 snowFill = getAmbientColor(material, vec4(1.0)).rgb * (pointAmbient + sunAmbient);
        shadedSnow = snowDiffuse * pointDiffuse + snowFill + emissionColor * material.emissiveMult;
        passSnow = shadedSnow + snowDiffuse * sunDiffuse;
        clampLighting(shadedSnow);
        clampLighting(passSnow);
#if @ambientOcclusion
        snowAmbient = snowFill;
#if @gpuMaterial
        snowAmbient *= 1.0 - ownAmbient.w;
#endif
#endif
#endif
#if @ambientOcclusion
        passAmbient = ambientColor * (pointAmbient + sunAmbient);
#if @gpuMaterial
        passAmbient *= 1.0 - ownAmbient.w;
#endif
#endif
#endif
    }
    clampLighting(shadedLighting);
    clampLighting(passLighting);
#endif

#if (@shadows_enabled)
    setupShadowCoords(viewPos, viewNormal);
#endif
}

#else

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#if @diffuseMap
varying vec2 diffuseMapUV;
uniform mat4 texMat@diffuseMapUV;
#endif

#if @darkMap
varying vec2 darkMapUV;
uniform mat4 texMat@darkMapUV;
#endif

#if @detailMap
varying vec2 detailMapUV;
uniform mat4 texMat@detailMapUV;
#endif

#if @decalMap
varying vec2 decalMapUV;
uniform mat4 texMat@decalMapUV;
#endif

#if @emissiveMap
varying vec2 emissiveMapUV;
uniform mat4 texMat@emissiveMapUV;
#endif

#if @normalMap
varying vec2 normalMapUV;
uniform mat4 texMat@normalMapUV;
#endif

#if @envMap
varying vec2 envMapUV;
uniform mat4 texMat@envMapUV;
#endif

#if @bumpMap
varying vec2 bumpMapUV;
uniform mat4 texMat@bumpMapUV;
#endif

#if @specularMap
varying vec2 specularMapUV;
uniform mat4 texMat@specularMapUV;
#endif

#if @glossMap
varying vec2 glossMapUV;
uniform mat4 texMat@glossMapUV;
#endif

#define HAS_TEXTURE_MATRIX(uv) ((@diffuseMap && @diffuseMapUV == uv) || (@normalMap && @normalMapUV == uv) || (@specularMap && @specularMapUV == uv) || (@emissiveMap && @emissiveMapUV == uv) || (@darkMap && @darkMapUV == uv) || (@detailMap && @detailMapUV == uv) || (@envMap && @envMapUV == uv) || (@decalMap && @decalMapUV == uv) || (@bumpMap && @bumpMapUV == uv) || (@glossMap && @glossMapUV == uv))
#if @fallbackNormalMap
varying vec2 fallbackNormalMapUV;
#if !HAS_TEXTURE_MATRIX(@fallbackNormalMapUV)
uniform mat4 texMat@fallbackNormalMapUV;
#endif
#endif
#if @fallbackSpecularMap
varying vec2 fallbackSpecularMapUV;
#if !HAS_TEXTURE_MATRIX(@fallbackSpecularMapUV) && (!@fallbackNormalMap || @fallbackNormalMapUV != @fallbackSpecularMapUV)
uniform mat4 texMat@fallbackSpecularMapUV;
#endif
#endif
#if @fallbackTangent
attribute vec4 fallbackTangent;
#endif

#include "lib/light/objectlighting.glsl"

#if HAS_VERTEX_LIGHTING
centroid varying vec3 shadedLighting;
centroid varying vec3 shadedSpecular;
centroid varying vec3 passLighting;
centroid varying vec3 passSpecular;
#include "lib/light/clamp.glsl"
#endif
varying vec3 passViewPos;
varying vec3 passNormal;
#if @normalMap || @fallbackNormalMap || @diffuseParallax
varying vec4 passTangent;
#endif

#include "lib/core/vertex.h.glsl"
#include "lib/core/skinning.glsl"

#include "lib/material/vertexcolors.glsl"
#include "shadows_vertex.glsl"
#include "compatibility/normals.glsl"
#include "lib/view/depth.glsl"

#if @particleOcclusion
varying vec3 orthoDepthMapCoord;

uniform mat4 depthSpaceMatrix;
uniform mat4 osg_ViewMatrixInverse;
#endif

uniform vec2 screenRes;

centroid varying vec4 passColor;

void main(void)
{
    Material material = getMaterial();
    mat4 rigMatrix = openmwRigMatrix();
    vec4 modelPosition = rigMatrix * gl_Vertex;

#if @particleOcclusion
    mat4 model = osg_ViewMatrixInverse * gl_ModelViewMatrix;
    orthoDepthMapCoord = ((depthSpaceMatrix * model) * modelPosition).xyz;
#endif

    gl_Position = modelToClip(modelPosition);

    vec4 viewPos = modelToView(modelPosition);
    gl_ClipVertex = viewPos;
    passColor = gl_Color;
    passViewPos = viewPos.xyz;
    passNormal = mat3(rigMatrix) * gl_Normal.xyz;
    normalToViewMatrix = gl_NormalMatrix;

#if @normalMap || @fallbackNormalMap || @diffuseParallax
    passTangent = gl_MultiTexCoord7.xyzw;
#if @fallbackTangent
    if (useFallbackNormalMap())
        passTangent = fallbackTangent;
#endif
    passTangent.xyz = mat3(rigMatrix) * passTangent.xyz;
    normalToViewMatrix *= generateTangentSpace(passTangent, passNormal);
#endif

#if @envMap || HAS_VERTEX_LIGHTING || @shadows_enabled
    vec3 viewNormal = normalize(gl_NormalMatrix * passNormal);
#endif

#if @envMap
    vec3 viewVec = normalize(viewPos.xyz);
    vec3 r = reflect( viewVec, viewNormal );
    float m = 2.0 * sqrt( r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0) );
    envMapUV = vec2(r.x/m + 0.5, r.y/m + 0.5);
#endif

#if @diffuseMap
    diffuseMapUV = (texMat@diffuseMapUV * gl_MultiTexCoord@diffuseMapUV).xy;
#endif

#if @darkMap
    darkMapUV = (texMat@darkMapUV * gl_MultiTexCoord@darkMapUV).xy;
#endif

#if @detailMap
    detailMapUV = (texMat@detailMapUV * gl_MultiTexCoord@detailMapUV).xy;
#endif

#if @decalMap
    decalMapUV = (texMat@decalMapUV * gl_MultiTexCoord@decalMapUV).xy;
#endif

#if @emissiveMap
    emissiveMapUV = (texMat@emissiveMapUV * gl_MultiTexCoord@emissiveMapUV).xy;
#endif

#if @normalMap
    normalMapUV = (texMat@normalMapUV * gl_MultiTexCoord@normalMapUV).xy;
#endif

#if @bumpMap
    bumpMapUV = (texMat@bumpMapUV * gl_MultiTexCoord@bumpMapUV).xy;
#endif

#if @specularMap
    specularMapUV = (texMat@specularMapUV * gl_MultiTexCoord@specularMapUV).xy;
#endif

#if @fallbackNormalMap
    fallbackNormalMapUV = (texMat@fallbackNormalMapUV * gl_MultiTexCoord@fallbackNormalMapUV).xy;
#endif
#if @fallbackSpecularMap
    fallbackSpecularMapUV = (texMat@fallbackSpecularMapUV * gl_MultiTexCoord@fallbackSpecularMapUV).xy;
#endif

#if @glossMap
    glossMapUV = (texMat@glossMapUV * gl_MultiTexCoord@glossMapUV).xy;
#endif

#if HAS_VERTEX_LIGHTING
    // One program serves both scenes, including persistent actors and first-person geometry.
    // Do not run the vertex light loops when the ordinary per-pixel path is selected.
    if (!useObjectPerPixelLighting())
    {
        vec3 emissionColor = getEmissionColor(material, passColor).rgb;
        if (skipLighting(material, passColor))
        {
            shadedLighting = passLighting = emissionColor * material.emissiveMult;
            shadedSpecular = passSpecular = vec3(0.0);
        }
        else
        {
            // Handles off-screen vertices with clustered shading not mapping to any cluster.
            vec2 screenCoord = clamp(clipToScreen(gl_Position), vec2(0.0), screenRes - vec2(1.0));
            float shininess = max(1e-4, material.shininess);
            vec3 viewDir = normalize(passViewPos);
            vec3 diffuseColor = getDiffuseColor(material, passColor).rgb;
            vec3 ambientColor = getAmbientColor(material, passColor).rgb;
            vec3 specularColor = getSpecularColor(material, passColor).rgb;

            vec3 sunDiffuse, sunAmbient, sunSpecular, pointDiffuse, pointAmbient, pointSpecular;
            directionalLighting(viewDir, viewNormal, shininess, sunDiffuse, sunAmbient, sunSpecular);
            pointLighting(screenCoord, viewDir, passViewPos, viewNormal, shininess, pointDiffuse, pointAmbient, pointSpecular);
            shadedLighting = diffuseColor * pointDiffuse + ambientColor * (pointAmbient + sunAmbient) + emissionColor * material.emissiveMult;
            shadedSpecular = specularColor * pointSpecular * material.specStrength;
            passLighting = shadedLighting + diffuseColor * sunDiffuse;
            passSpecular = shadedSpecular + specularColor * sunSpecular * material.specStrength;
        }
        clampLighting(shadedLighting);
        clampLighting(passLighting);
    }
#endif

#if (@shadows_enabled)
    setupShadowCoords(viewPos, viewNormal);
#endif
}

#endif
