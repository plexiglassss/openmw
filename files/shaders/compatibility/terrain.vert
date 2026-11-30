#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"
#if __VERSION__ >= 450
#include "lib/core/scene.glsl"
#include "lib/core/terrainmorph.glsl"
#endif

osg_Varying(vec2, uv)
#if __VERSION__ >= 450 && @gpuInstanced && @gpuMaterial && @forcePPL && @surfaceWeather && @blendMap && !@normalMap && !@specularMap && !@parallax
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
#include "lib/light/clamp.glsl"
#endif

osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)

#include "lib/material/vertexcolors.glsl"
#if __VERSION__ >= 450
#define SHADOW_REGION_FROM_VIEW
#endif
#include "shadows_vertex.glsl"
#include "compatibility/normals.glsl"

#include "lib/view/depth.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#endif

osg_VaryingCentroid(vec4, passColor)

#if __VERSION__ >= 450
// The depth prepass needs the position alone.
invariant gl_Position;
#endif

void main(void)
{
#if __VERSION__ >= 450
    mat4 world = instanceWorld();
    float blend = terrainMorph(world);
    vec4 vertex = world * terrainMorphVertex(blend);
    vec2 coarse = osg_MultiTexCoord7.zw;
    vec3 coarseNormal = vec3(coarse, sqrt(max(0.0, 1.0 - dot(coarse, coarse))));
    passNormal = instanceNormal() * normalize(mix(osg_Normal.xyz, coarseNormal, blend));
#else
    vec4 vertex = instanceWorld() * osg_Vertex;
    passNormal = instanceNormal() * osg_Normal.xyz;
#endif
    Material material = getMaterial();
    gl_Position = modelToClip(vertex);

    vec4 viewPos = modelToView(vertex);
    osg_ClipVertex(viewPos);
#if __VERSION__ >= 450 && @depthOnly && !@depthAlpha
    // The prepass derives the slot surface from it.
    passViewPos = viewPos.xyz;
    return;
#endif
    euclideanDepth = length(viewPos.xyz);
    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);

    passColor = osg_Color;
    passViewPos = viewPos.xyz;
    normalToViewMatrix = osg_NormalMatrix;

#if @normalMap
    mat3 tbnMatrix = generateTangentSpace(vec4(1.0, 0.0, 0.0, 1.0), passNormal);
    tbnMatrix[0] = -normalize(cross(tbnMatrix[2], tbnMatrix[1])); // our original tangent was not at a 90 degree angle to the normal, so we need to rederive it
    normalToViewMatrix *= tbnMatrix;
#endif

#if !@forcePPL || @shadows_enabled
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#endif

#if !@forcePPL
    float shininess = max(1e-4, material.shininess);
    vec3 viewDir = passViewPos / euclideanDepth;
    vec3 diffuseColor = getDiffuseColor(material, passColor).rgb;
    vec3 ambientColor = getAmbientColor(material, passColor).rgb;
    vec3 emissionColor = getEmissionColor(material, passColor).rgb;
    vec3 specularColor = getSpecularColor(material, passColor).rgb;

    vec3 sunDiffuse, sunAmbient, sunSpecular, pointDiffuse, pointAmbient, pointSpecular;
    directionalLighting(viewDir, viewNormal, shininess, sunDiffuse, sunAmbient, sunSpecular);
#if __VERSION__ >= 450 && (@skyLight || @skyVisibility)
    sunAmbient *= weatherAmbient(passViewPos, viewNormal, false);
#endif
    pointLighting(clipToScreen(gl_Position), viewDir, passViewPos, viewNormal, shininess, pointDiffuse, pointAmbient, pointSpecular);
#if __VERSION__ >= 450
    // Negative lights take ambient light only, keeping its hue.
    float left = ambientLeft(pointAmbient + sunAmbient);
    pointAmbient *= left;
    sunAmbient *= left;
#endif
    shadedLighting = diffuseColor * pointDiffuse + ambientColor * (pointAmbient + sunAmbient) + emissionColor;
    shadedSpecular = specularColor * pointSpecular;
    passLighting = shadedLighting + diffuseColor * sunDiffuse;
    passSpecular = shadedSpecular + specularColor * sunSpecular;
#if __VERSION__ >= 450
#if @surfaceWeather
    vec3 snowDiffuse = getDiffuseColor(material, vec4(1.0)).rgb;
    vec3 snowFill = getAmbientColor(material, vec4(1.0)).rgb * (pointAmbient + sunAmbient);
    shadedSnow = snowDiffuse * pointDiffuse + snowFill + emissionColor;
    passSnow = shadedSnow + snowDiffuse * sunDiffuse;
    clampLighting(shadedSnow);
    clampLighting(passSnow);
#if @ambientOcclusion
    snowAmbient = snowFill;
#endif
#endif
#if @ambientOcclusion
    passAmbient = ambientColor * (pointAmbient + sunAmbient);
#endif
#endif
    clampLighting(shadedLighting);
    clampLighting(passLighting);
#endif

    uv = osg_MultiTexCoord0.xy;
#if __VERSION__ >= 450 && @gpuInstanced && @gpuMaterial && @forcePPL && @surfaceWeather && @blendMap && !@normalMap && !@specularMap && !@parallax
    terrainPair = instanceTerrainPair();
#endif

#if (@shadows_enabled)
    setupShadowCoords(viewPos, viewNormal);
#endif
}
