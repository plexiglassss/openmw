#ifndef LIB_LIGHT_UTIL
#define LIB_LIGHT_UTIL

#include "lib/core/profile.glsl"
#include "lib/light/struct.glsl"
#if __VERSION__ >= 450
#include "lib/light/sun.glsl"
#endif

osg_ParamsBegin(ClusterParams, 2, 21)
osg_Param(float, clusterFar)
osg_ParamsEnd

float fade(float x)
{
    x = clamp(x, 0.0, 1.0);
    x = 1.0 - x * x;
    x = 1.0 - x * x;
    return x;
}

float lambert(vec3 viewNormal, vec3 lightDir, vec3 viewDir)
{
#if __VERSION__ >= 450
#if @classicLighting
#undef GROUNDCOVER
#endif
#if @particle && !@normalMap && !@simpleLighting && !@classicParticles
    return 1.0;
#endif
#endif
    float lambert = dot(viewNormal, lightDir);
#ifndef GROUNDCOVER
    lambert = max(lambert, 0.0);
#else
    float eyeCosine = dot(viewNormal, viewDir);
    if (lambert < 0.0)
    {
        lambert = -lambert;
        eyeCosine = -eyeCosine;
    }
    lambert *= clamp(-8.0 * (1.0 - 0.3) * eyeCosine + 1.0, 0.3, 1.0);
#endif
    return lambert;
}

float specularIntensity(vec3 viewNormal, vec3 viewDir, float shininess, vec3 lightDir)
{
    if (dot(viewNormal, lightDir) > 0.0)
    {
        vec3 halfVec = normalize(lightDir - viewDir);
        float NdotH = max(dot(viewNormal, halfVec), 0.0);
        return pow(NdotH, shininess);
    }

    return 0.0;
}

#if __VERSION__ >= 450
// SceneUtil::sDefaultLightRadiusMultiplier, the shipped multiplier.
const float LIGHT_FIT = 1.75;

/// The radius that sets brightness, whatever the multiplier.
float fittedRadius(PointLight light)
{
    // The fourth specular word holds the unmultiplied radius.
    return light.specular.w * LIGHT_FIT;
}

#if @physicalFalloff
// The configured attenuation holds here, before the gain.
const float PHYSICAL_REFERENCE = 1.0 / 3.0;
// Fills the classic pool at the shipped multiplier.
const float PHYSICAL_GAIN = 2.672;
// Share of the own radius every multiplier lights alike.
const float PHYSICAL_SHARED = 0.75;

/// Capped inverse square, faded by the smooth window.
float physicalAttenuation(PointLight light, float dist)
{
    float fitted = fittedRadius(light);
    float reference = fitted * PHYSICAL_REFERENCE;
    float vanilla = 1.0 / (light.constant + light.linear * reference + light.quadratic * reference * reference);
    float intensity = PHYSICAL_GAIN * vanilla * reference * reference;
    // Past the shared part the window stretches to the radius.
    float inner = light.specular.w * PHYSICAL_SHARED;
    float reach = light.radius - inner;
    float past = clamp((dist - inner) / reach, 0.0, 1.0);
    float bend = (reach / (fitted - inner) - 1.0) * past;
    float edge = dist <= inner ? dist / fitted : 1.0 - (1.0 - inner / fitted) * (1.0 - past) / (1.0 + bend);
    float open = 1.0 - edge * edge * edge * edge;
    float referenceOpen = 1.0 - PHYSICAL_REFERENCE * PHYSICAL_REFERENCE * PHYSICAL_REFERENCE * PHYSICAL_REFERENCE;
    // The window holds its reference value at the reference.
    float kept = (open * open) / (referenceOpen * referenceOpen);
    // The configured cap keeps a lamp's core finite.
    return min(intensity / max(dist * dist, 1e-6) * kept, weather.material.x);
}
#endif
#endif

#if __VERSION__ >= 450
// Rec. 709 weights of a colour's luminance.
const vec3 LIGHT_LUMINANCE = vec3(0.2126, 0.7152, 0.0722);
// Luminance the negative lights take from ambient light.
float lightShade = 0.0;
// Share of point light a leaf passes through.
float leafTransmit = 0.0;

/// Light from behind a leaf that reaches the eye.
float leafThrough(vec3 viewNormal, vec3 lightDir, vec3 viewDir)
{
    // Light passes through to the eye's side only.
    if (dot(viewNormal, viewDir) >= 0.0)
        return 0.0;
    // The sun's lobe: brightest when looking toward the light.
    float lobe = max(dot(viewDir, lightDir), 0.0);
    lobe *= lobe;
    return max(-dot(viewNormal, lightDir), 0.0) * lobe * lobe;
}

/// A leaf receives shadows on its side facing the light.
vec3 leafSide(vec3 normal, vec3 toLight)
{
    return leafTransmit > 0.0 && dot(normal, toLight) < 0.0 ? -normal : normal;
}

/// Share of this ambient light the negative lights leave.
float ambientLeft(vec3 ambient)
{
    return clamp(1.0 - lightShade / max(dot(ambient, LIGHT_LUMINANCE), 1e-6), 0.0, 1.0);
}
#endif

float calcAttenuation(PointLight light, float dist) {
#if __VERSION__ >= 450 && @physicalFalloff
    return physicalAttenuation(light, dist);
#endif
    float attenuation = 1.0 / (light.constant + light.linear * dist + light.quadratic * dist * dist);
    #if !@classicFalloff || @lightingMethodClustered
        // Fade illumination out to 0 when reaching the lights radius
        attenuation *= 1.0 - fade((dist / light.radius - 0.75) / 0.25);
    #endif
    return attenuation;
}

int getClusterTileIndex(vec2 screenRes, vec3 gridSize, float near, vec2 screenCoord, float viewSpaceZ) {
    int zTile = int((log(abs(viewSpaceZ) / near) * int(gridSize.z)) / log(clusterFar / near));
    vec2 tileSize = screenRes / vec2(gridSize.xy);
    ivec3 tile = ivec3(screenCoord / tileSize, zTile);
    int tileIndex = tile.x + (tile.y * int(gridSize.x)) + (tile.z * int(gridSize.x) * int(gridSize.y));

    return tileIndex;
}

#if __VERSION__ >= 450 && @lightingMethodClustered
// Tiles outside the grid hold no lights.
LightGrid clusterGridAt(vec2 screenRes, vec3 gridSize, float near, vec2 screenCoord, float viewSpaceZ) {
    int tile = getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewSpaceZ);
    if (tile < 0 || tile >= lightGrid.length())
        return LightGrid(0u, 0u);
    return lightGrid[tile];
}

// Lists this short keep no box: SceneUtil::sClusterBoundLights.
const uint sBoundLights = 32u;

// Points inside the cluster's drawn box walk only the front.
LightGrid pointGridAt(vec2 screenRes, vec3 gridSize, float near, vec2 screenCoord, vec3 viewPos) {
    LightGrid grid = clusterGridAt(screenRes, gridSize, near, screenCoord, viewPos.z);
    int tile = getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z);
    // Record zero's flag: the depth pass ran this frame.
    if (clusterBounds[0].ran == 1u && grid.count > sBoundLights && tile < clusterBounds.length()) {
        ClusterBound bound = clusterBounds[tile];
        if (all(greaterThanEqual(viewPos, bound.minPoint)) && all(lessThanEqual(viewPos, bound.maxPoint)))
            grid.count = bound.count;
    }
    return grid;
}
#endif

void calcDirectionalLighting(DirectionalLight light, vec3 viewDir, vec3 viewNormal, float shininess, inout vec3 diffuseLight, inout vec3 ambientLight, inout vec3 specularLight) {
    vec3 dir = normalize(light.position.xyz);
    ambientLight += light.ambient.xyz;
    diffuseLight += light.diffuse.xyz * lambert(viewNormal, dir, viewDir);
    specularLight += light.specular.xyz * specularIntensity(viewNormal, viewDir, shininess, dir);
}

// Ensure lights with bounds crossing the far cluster plane fade out.
// Without this there will be a hard cutoff where objects outside the cluster far plane are not lit.
float clusterFade(vec3 viewPos, float radius) {
#if @lightingMethodClustered
    return 1.0 - fade(clamp((-viewPos.z - (clusterFar - radius)) / radius, 0.0, 1.0));
#else
    return 1.0;
#endif
}

void calcPointLighting(PointLight light, vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, inout vec3 diffuseLight, inout vec3 ambientLight, inout vec3 specularLight) {
    vec3 lightPos = light.position.xyz - viewPos;
    float lightDistance = length(lightPos);

    // cull point lighting by radius, light is guaranteed to not fall outside this bound with our cutoff
#if !@classicFalloff
    if (lightDistance > light.radius)
        return;
#endif

    vec3 lightDir = lightPos / lightDistance;

    float attenuation = calcAttenuation(light, lightDistance) * clusterFade(viewPos, light.radius);

    float facing = lambert(viewNormal, lightDir, viewDir);
#if __VERSION__ >= 450
    facing += leafTransmit * leafThrough(viewNormal, lightDir, viewDir);
#endif
    diffuseLight += light.diffuse.xyz * facing * attenuation;
    ambientLight += light.ambient.xyz * attenuation;
    specularLight += light.specular.xyz * specularIntensity(viewNormal, viewDir, shininess, lightDir) * attenuation;
}

#if __VERSION__ >= 450 && @lightingMethodClustered
/// Negative lights' diffuse luminance goes to lightShade.
void calcNegativeLighting(vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, inout vec3 ambientLight,
    inout vec3 specularLight)
{
    for (uint i = 0u; i < negativeLightCount; ++i)
    {
        vec3 diffuse = vec3(0.0);
        calcPointLighting(pointLight[negativeLights[i]], viewDir, viewPos, viewNormal, shininess, diffuse,
            ambientLight, specularLight);
        lightShade -= dot(diffuse, LIGHT_LUMINANCE);
    }
}
#endif

#endif
