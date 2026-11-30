#ifndef OPENMW_FRAGMENT_H_GLSL
#define OPENMW_FRAGMENT_H_GLSL

@link "lib/core/fragment.glsl" if !@useOVR_multiview
@link "lib/core/fragment_multiview.glsl" if @useOVR_multiview
@link "lib/core/lighting_fragment.glsl" if @lightingMethodClustered
@link "lib/core/lighting_fragment_legacy.glsl" if @legacyLightList

#include "lib/core/material_fragment.h.glsl"

vec4 sampleReflectionMap(vec2 uv);
vec4 samplerLastShader(vec2 uv);

#if @skyBlending
vec3 sampleSkyColor(vec2 uv);
#endif

vec4 sampleOpaqueDepthTex(vec2 uv);
vec4 sampleOpaqueColorTex(vec2 uv);

void doLighting(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, float shadowing, bool contributes, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight);

#if __VERSION__ >= 450
float ambientLeft(vec3 ambient);
vec3 indirectLighting(float occlusion, vec3 viewPos, vec3 ambientLight, bool blended);
vec3 indirectLighting(float occlusion, vec3 viewPos, vec3 ambientLight, bool blended, bool contributes);
void setLeafTransmit(float share);
#if @ambientOcclusion
float ambientOcclusionAt(vec2 screenCoord, vec3 viewPos, vec3 viewNormal);
float specularOcclusion(float occlusion, vec3 viewPos, vec3 viewNormal, float roughness);
#if @sunContact
float sunContactAt(vec2 screenCoord);
#endif
#if @sunContact && @pointContact && !@particle
float lampContactAt(vec2 screenCoord);
vec3 lampDiffuse();
#endif
#endif
#if @localShadows
bool localShadowsActive();
void localLightingLoss(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, bool contributes, out vec3 diffuseLoss, out vec3 specularLoss, out vec4 diffuseExtra);
#endif
#endif

vec3 doSpecularLighting(vec2 screenCoord, vec3 viewPos, vec3 viewNormal);

#endif  // OPENMW_FRAGMENT_H_GLSL
