@link "lib/core/vertex.glsl" if !@useOVR_multiview
@link "lib/core/vertex_multiview.glsl" if @useOVR_multiview
@link "lib/core/lighting_vertex.glsl" if @lightingMethodClustered
@link "lib/core/lighting_vertex_legacy.glsl" if @legacyLightList

#include "lib/core/material_vertex.h.glsl"

vec4 modelToClip(vec4 pos);
vec4 modelToView(vec4 pos);
vec4 viewToClip(vec4 pos);
vec2 clipToScreen(vec4 pos);
void directionalLighting(vec3 viewDir, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight);
void pointLighting(vec2 screenCoord, vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight);
#if __VERSION__ >= 450
float ambientLeft(vec3 ambient);
#if @surfaceWeather
vec3 pointGlow(vec2 screenCoord, vec3 viewPos, float gain);
#endif
#if @localShadows && @particle && !@forcePPL && !@simpleLighting && @particlePointLighting
void particleShadowLoss(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, out vec3 diffuseLoss,
    out vec3 specularLoss, out vec4 diffuseExtra);
#endif
#endif
