#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#if @lightingMethodClustered
    #include "lib/light/bindings.glsl"
#else
    #include "lib/light/bindings-legacy.glsl"
#endif

#include "lib/light/util.glsl"
#include "lib/core/scene.glsl"


void directionalLighting(vec3 viewDir, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    diffuseLight = vec3(0.0);
    ambientLight = vec3(0.0);
    specularLight = vec3(0.0);

    calcDirectionalLighting(sun, viewDir, viewNormal, shininess, diffuseLight, ambientLight, specularLight);
}

void pointLighting(vec2 screenCoord, vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    diffuseLight = vec3(0.0);
    ambientLight = vec3(0.0);
    specularLight = vec3(0.0);

#if @simpleLighting || (@particle && !@particlePointLighting)
    return;
#endif

#if @lightingMethodClustered
#if __VERSION__ >= 450
    LightGrid grid = pointGridAt(screenRes, gridSize, near, screenCoord, viewPos);
#else
    LightGrid grid = lightGrid[getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z)];
#endif
    for (uint i = 0u; i < grid.count; ++i) {
        PointLight light = pointLight[clusterLight(grid, i)];
#else
    for (int i = 0; i < PointLightCount; ++i) {
        PointLight light = loadPointLight(i);
#endif

        calcPointLighting(light, viewDir, viewPos, viewNormal, shininess, diffuseLight, ambientLight, specularLight);
    }
#if __VERSION__ >= 450 && @lightingMethodClustered
    calcNegativeLighting(viewDir, viewPos, viewNormal, shininess, ambientLight, specularLight);
#endif
}

#if __VERSION__ >= 450 && @surfaceWeather
// One lamp's light on a drop or flake.
vec3 lampGlow(PointLight light, vec3 viewPos)
{
    float distance = length(light.position.xyz - viewPos);
    if (distance >= light.radius)
        return vec3(0.0);
    return light.diffuse.xyz * (calcAttenuation(light, distance) * clusterFade(viewPos, light.radius));
}

// Light a falling drop or flake takes from nearby lamps.
vec3 pointGlow(vec2 screenCoord, vec3 viewPos, float gain)
{
    vec3 glow = vec3(0.0);
#if @lightingMethodClustered
    LightGrid grid = pointGridAt(screenRes, gridSize, near, screenCoord, viewPos);
    for (uint i = 0u; i < grid.count; ++i)
        glow += lampGlow(pointLight[clusterLight(grid, i)], viewPos);
    // Negative lights go to lightShade: ambient only, as on surfaces.
    for (uint i = 0u; i < negativeLightCount; ++i)
        lightShade -= dot(lampGlow(pointLight[negativeLights[i]], viewPos), LIGHT_LUMINANCE) * gain;
#endif
    return glow * gain;
}
#endif

#if __VERSION__ >= 450 && @localShadows && @particle && !@forcePPL && !@simpleLighting && @particlePointLighting
#define LOCAL_SHADOW_VERTEX
#include "lib/light/localshadows.glsl"

// What local shadows take from a particle corner's lights.
void particleShadowLoss(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, out vec3 diffuseLoss,
    out vec3 specularLoss, out vec4 diffuseExtra)
{
    diffuseLoss = vec3(0.0);
    specularLoss = vec3(0.0);
    diffuseExtra = vec4(0.0);
    if (!localShadowsActive())
        return;
#if @shadows_enabled
    localVertexScreen = screenCoord;
    if (localShadowCount != 0)
        localPrepareSlots(viewPos, viewNormal);
#endif
    diffuseExtra = localShadowExtra(viewPos, viewNormal);
#if @lightingMethodClustered
    vec3 viewDir = normalize(viewPos);
    LightGrid grid = pointGridAt(screenRes, gridSize, near, screenCoord, viewPos);
    uint fixtures = gpuLightMasks[0];
    for (uint i = 0u; i < grid.count + fixtures; ++i)
    {
        bool fixture = i >= grid.count;
        float hidden = fixture ? lightFixture(i - grid.count, viewPos) : 1.0;
        if (hidden <= 0.0)
            continue;
        uint lightIndex = fixture ? lightFixtureIndex(i - grid.count) : clusterLight(grid, i);
        PointLight light = pointLight[lightIndex];
#if @localWorldShadows
        uint word = localWorldWord(lightIndex);
        float ratio = (word & sSlotBits) != 0u ? localMaskRatio(float(word)) : 1.0;
        float world = ratio != 0.0 ? localWorldRatio(localWorldRecord(word), light, viewPos, viewNormal) : 1.0;
        float loss = fixture ? hidden * ratio * world : 1.0 - min(world, ratio);
#else
        float mask = localLightMask(lightIndex);
        if (mask == 0.0 && !fixture)
            continue;
        float ratio = localMaskRatio(mask);
        float loss = fixture ? hidden * ratio : 1.0 - ratio;
#endif
        if (loss <= 0.0)
            continue;
        vec3 diffuse = vec3(0.0);
        vec3 ambient = vec3(0.0);
        vec3 specular = vec3(0.0);
        calcPointLighting(light, viewDir, viewPos, viewNormal, shininess, diffuse, ambient, specular);
        diffuseLoss += diffuse * loss;
        specularLoss += specular * loss;
    }
#endif
}
#endif
