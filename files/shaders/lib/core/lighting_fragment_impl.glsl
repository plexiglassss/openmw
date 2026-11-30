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

#if __VERSION__ >= 450
#if @ambientOcclusion
#include "lib/light/ambientocclusion.glsl"
#endif
#if @localShadows
#include "lib/light/localshadows.glsl"
#endif
#if @specularAntialiasing
#include "lib/light/specularaa.glsl"
#endif
#endif

#if __VERSION__ >= 450 && @localShadows && @localShadowStrength
// The light shadows leave loses this times their share.
const float LOCAL_SHADOW_STRENGTH = @localShadowStrengthValue;
// Point diffuse before shadows; zero without per-pixel lighting.
vec3 localPointDiffuse = vec3(0.0);

// Point light shadows left, dimmed by the shadowed share.
vec3 localStrengthLoss(vec3 loss)
{
    float total = localPointDiffuse.r + localPointDiffuse.g + localPointDiffuse.b;
    if (total <= 0.0)
        return vec3(0.0);
    float share = min((loss.r + loss.g + loss.b) / total, 1.0);
    return max(localPointDiffuse - loss, vec3(0.0)) * (LOCAL_SHADOW_STRENGTH * share);
}
#endif

#if __VERSION__ >= 450 && @ambientOcclusion && @sunContact && @pointContact && !@particle
// Point diffuse the lamp contact rays may shade.
vec3 contactLampDiffuse = vec3(0.0);

vec3 lampDiffuse()
{
    return contactLampDiffuse;
}
#endif

#if __VERSION__ >= 450
#if @indirectLight && !@particle
// Quarter resolution from the bounce pass: light, depth, normal.
layout(set = 0, binding = 53) uniform usampler2D bounceMap;
#if @gpuInstanced
#include "lib/light/actorbounce.glsl"
#ifndef GPU_INSTANCE_FLAGS
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif
#endif
#include "lib/light/octnormal.glsl"
#if @indirectOcclusion
// Ambient share the last bounce read found shut.
float indirectShut = 0.0;
#endif
#endif

/// Point light this fragment passes to its far side.
void setLeafTransmit(float share)
{
    leafTransmit = share;
}

#if @indirectLight && !@particle
/// One texel's light and glow; returns its plane match.
float bounceTexel(ivec2 at, uint receiver, ivec2 size, vec2 slope, vec3 facet, out vec4 light, out vec3 glow,
    out float score)
{
    uvec4 held;
    uvec4 emitted;
#if @gpuInstanced
    if (receiver != 0u)
    {
        held = actorBounce[actorBounceTexel(receiver, at, false)];
        emitted = actorBounce[actorBounceTexel(receiver, at, true)];
    }
    else
#endif
    {
        held = texelFetch(bounceMap, at, 0);
        emitted = texelFetch(bounceMap, at + ivec2(0, size.y), 0);
    }
    glow = vec3(unpackHalf2x16(emitted.x), unpackHalf2x16(emitted.y).x);
    // Light, then the ambient share the voxel rays found shut.
    light = vec4(unpackHalf2x16(held.x), unpackHalf2x16(held.y));
    // The bounce pass read the depth at its block's centre.
    vec2 centre = floor((vec2(at) + 0.5) * screenRes / vec2(size)) + 0.5;
    float expected = gl_FragCoord.z + dot(slope, centre - gl_FragCoord.xy);
    float gap = abs(uintBitsToFloat(held.z) - expected) / max(gl_FragCoord.z, 1e-7);
    float facing = dot(unpackNormal(held.w), facet);
    // Depth first, then the facing, picks a lone texel.
    score = gap + (1.0 - facing) * 0.01;
    return (1.0 - smoothstep(0.01, 0.04, gap)) * smoothstep(0.7, 0.9, facing);
}
#endif

/// Bounce under the occlusion that dims ambient light.
vec3 indirectLighting(float occlusion, vec3 viewPos, vec3 ambientLight, bool blended, bool contributes)
{
#if @indirectLight && !@particle
    ivec2 size = textureSize(bounceMap, 0);
    if (size.y < 2)
        return vec3(0.0);
    size.y /= 2;
    uint receiver = 0u;
    ivec4 box = ivec4(0, 0, size);
#if @gpuInstanced
    receiver = uint(gpuInstanceFlags) >> 8u;
    if (receiver != 0u && actorBounce[receiver * 2u + 1u].y == 0u)
        receiver = 0u;
    if (receiver != 0u)
        box = ivec4(actorBounce[receiver * 2u]);
#endif
    vec2 texel = gl_FragCoord.xy / screenRes * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(texel));
    vec2 part = texel - vec2(base);
    // The fragment's plane tells its own texels from others.
    vec2 slope = vec2(dFdx(gl_FragCoord.z), dFdy(gl_FragCoord.z));
    vec3 facet = normalize(cross(dFdx(viewPos), dFdy(viewPos)));
    facet = dot(facet, viewPos) > 0.0 ? -facet : facet;
    if (!contributes)
        return vec3(0.0);
    vec4 sum = vec4(0.0);
    vec3 glowSum = vec3(0.0);
    float total = 0.0;
    ivec2 closestAt = ivec2(0);
    float closestGap = 1e30;
    for (int corner = 0; corner < 4; ++corner)
    {
        ivec2 offset = ivec2(corner & 1, corner >> 1);
        ivec2 at = clamp(base + offset, box.xy, box.xy + box.zw - 1);
        vec4 light;
        vec3 glow;
        float score;
        float match = bounceTexel(at, receiver, size, slope, facet, light, glow, score);
        vec2 along = mix(1.0 - part, part, vec2(offset));
        float weight = along.x * along.y * match;
        sum += light * weight;
        glowSum += glow * weight;
        total += weight;
        if (score < closestGap)
        {
            closestGap = score;
            closestAt = at;
        }
    }
    // None of the four on this surface: try the ring.
    if (total <= 1e-3 && !(blended && receiver == 0u))
    {
        for (int ring = 0; ring < 16; ++ring)
        {
            ivec2 offset = ivec2(ring & 3, ring >> 2) - 1;
            if (all(greaterThanEqual(offset, ivec2(0))) && all(lessThanEqual(offset, ivec2(1))))
                continue;
            ivec2 at = clamp(base + offset, box.xy, box.xy + box.zw - 1);
            vec4 light;
            vec3 glow;
            float score;
            vec2 tent = max(2.0 - abs(vec2(offset) - part), 0.0);
            float weight = tent.x * tent.y * bounceTexel(at, receiver, size, slope, facet, light, glow, score);
            sum += light * weight;
            glowSum += glow * weight;
            total += weight;
        }
    }
    vec4 found = vec4(0.0);
    vec3 glow = vec3(0.0);
    if (total > 1e-3)
    {
        found = sum / total;
        glow = glowSum / total;
    }
    else if (closestGap < 0.1)
    {
        // No texel on this surface: the nearest, if near.
        float score;
        bounceTexel(closestAt, receiver, size, slope, facet, found, glow, score);
    }
    // The map lacks blended surfaces; only coplanar texels count.
    found = blended && receiver == 0u ? sum : found;
    glow = (blended && receiver == 0u ? glowSum : glow) * occlusion;
    vec3 bounce = found.rgb * occlusion;
#if @indirectOcclusion
    // Shut ambient leaves as negative light.
    indirectShut = clamp(found.a, 0.0, 1.0);
    vec3 shut = ambientLight * indirectShut;
    vec3 open = ambientLight - shut;
    return bounce - min(bounce, open * 0.5) - shut + glow;
#else
    // Ambient stood in for bounce: it replaces half at most.
    return bounce - min(bounce, ambientLight * 0.5) + glow;
#endif
#else
    return vec3(0.0);
#endif
}
vec3 indirectLighting(float occlusion, vec3 viewPos, vec3 ambientLight, bool blended)
{
    return indirectLighting(occlusion, viewPos, ambientLight, blended, true);
}

#if @ambientOcclusion
/// Sky and mirror light the ambient's occluders hide.
float specularOcclusion(float occlusion, vec3 viewPos, vec3 viewNormal, float roughness)
{
#if @indirectLight && !@particle && @indirectOcclusion
    occlusion *= 1.0 - indirectShut;
#endif
    float facing = clamp(dot(viewNormal, -normalize(viewPos)), 0.0, 1.0);
    // Lagarde and de Rousiers 2014; roughness is GGX alpha.
    return clamp(pow(facing + occlusion, exp2(-16.0 * roughness - 1.0)) - 1.0 + occlusion, 0.0, 1.0);
}
#endif
#endif

void doLighting(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, float shadowing, bool contributes, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight) {
    vec3 viewDir = normalize(viewPos);
    shininess = max(shininess, 1e-4);
#if __VERSION__ >= 450 && @specularAntialiasing
    float specularScale = 1.0;
    shininess = widenShininess(viewNormal, shininess, specularScale);
#endif

    diffuseLight = vec3(0.0);
    ambientLight = vec3(0.0);
    specularLight = vec3(0.0);
    if (!contributes)
        return;

    calcDirectionalLighting(sun, viewDir, viewNormal, shininess, diffuseLight, ambientLight, specularLight);

    diffuseLight *= shadowing;
    specularLight *= shadowing;
#if __VERSION__ >= 450
#if @localShadows && @localShadowStrength
    localPointDiffuse = -diffuseLight;
#endif
#if @ambientOcclusion && @sunContact && @pointContact && !@particle
    contactLampDiffuse = -diffuseLight;
#endif
#endif

#if @lightingMethodClustered
#if __VERSION__ >= 450
    // Vulkan measures gl_FragCoord from the top.
    screenCoord.y = screenRes.y - screenCoord.y;
#endif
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
#if __VERSION__ >= 450
#if @lightingMethodClustered
    calcNegativeLighting(viewDir, viewPos, viewNormal, shininess, ambientLight, specularLight);
#endif
#if @localShadows && @localShadowStrength
    localPointDiffuse += diffuseLight;
#endif
#if @ambientOcclusion && @sunContact && @pointContact && !@particle
    contactLampDiffuse += diffuseLight;
#endif
#if @specularAntialiasing
    specularLight *= specularScale;
#endif
#endif
}

#if __VERSION__ >= 450 && @localShadows
#if @localWorldShadows && @orderIndependent == 1
// Off for layered stores outside every mapped light.
layout(constant_id = 10) const bool localWorldLive = true;
#define LOCAL_WORLD_TESTED(ratio) (localWorldLive && ratio != 0.0)
#else
#define LOCAL_WORLD_TESTED(ratio) ratio != 0.0
#endif
// What the slots take from each light.
void localLightingLoss(vec2 screenCoord, vec3 viewPos, vec3 viewNormal, float shininess, bool contributes, out vec3 diffuseLoss,
    out vec3 specularLoss, out vec4 diffuseExtra)
{
    diffuseLoss = vec3(0.0);
    specularLoss = vec3(0.0);
    diffuseExtra = vec4(0.0);
#if @shadows_enabled
    localSurface(viewPos);
#endif
#if @lightingMethodClustered
    shininess = max(shininess, 1e-4);
#if @specularAntialiasing
    float specularScale = 1.0;
    shininess = widenShininess(viewNormal, shininess, specularScale);
#endif
#endif
    // Derivatives run before skipping colourless lighting.
    if (!contributes)
        return;
#if @shadows_enabled
    // The driver inlines each call; prepare the slots once.
    if (localSlotCount() != 0)
        localPrepareSlots(viewPos, viewNormal);
#endif

#if @lightingMethodClustered
    vec3 viewDir = normalize(viewPos);
    screenCoord.y = screenRes.y - screenCoord.y;
    LightGrid grid = pointGridAt(screenRes, gridSize, near, screenCoord, viewPos);
    // Cluster lights, then fixtures: one loop inlines each test once.
    uint fixtures = gpuLightMasks[0];
    for (uint i = 0u; i < grid.count + fixtures; ++i) {
        bool fixture = i >= grid.count;
        // A fixture hides what shadows left lit.
        float hidden = fixture ? lightFixture(i - grid.count, viewPos) : 1.0;
        if (hidden <= 0.0)
            continue;
        uint lightIndex = fixture ? lightFixtureIndex(i - grid.count) : clusterLight(grid, i);
#if @localWorldShadows
        uint word = localWorldWord(lightIndex);
        float ratio = (word & sSlotBits) != 0u ? localMaskRatio(float(word)) : 1.0;
        float world
            = LOCAL_WORLD_TESTED(ratio) ? localWorldRatio(localWorldRecord(word), lightIndex, viewPos, viewNormal) : 1.0;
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
        // Loaded here, the light stays out of the world test.
        PointLight light = pointLight[lightIndex];
        vec3 diffuse = vec3(0.0);
        vec3 ambient = vec3(0.0);
        vec3 specular = vec3(0.0);
        calcPointLighting(light, viewDir, viewPos, viewNormal, shininess, diffuse, ambient, specular);
        diffuseLoss += diffuse * loss;
        specularLoss += specular * loss;
    }
#if @localShadowStrength
    diffuseLoss += localStrengthLoss(diffuseLoss);
#endif
#if @specularAntialiasing
    specularLoss *= specularScale;
#endif
#endif
    // Read last, so the loop holds fewer registers.
    diffuseExtra = localShadowExtra(viewPos, viewNormal);
}
#endif

#if @lightingMethodClustered
vec3 doSpecularLighting(vec2 screenCoord, vec3 viewPos, vec3 viewNormal) {
    vec3 specular = vec3(0.0);
    vec3 viewDir = normalize(viewPos);
    float shininess = 50.0;

#if __VERSION__ >= 450
    // Vulkan measures gl_FragCoord from the top.
    screenCoord.y = screenRes.y - screenCoord.y;
#endif
#if __VERSION__ >= 450
    LightGrid grid = pointGridAt(screenRes, gridSize, near, screenCoord, viewPos);
#else
    LightGrid grid = lightGrid[getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z)];
#endif
    for (uint i = 0u; i < grid.count; ++i) {
        uint lightIndex = clusterLight(grid, i);
        PointLight light = pointLight[lightIndex];

        vec3 lightPos = light.position.xyz - viewPos;
        float lightDistance = length(lightPos);
        vec3 lightDir = lightPos / lightDistance;
        float attenuation = calcAttenuation(light, lightDistance) * clusterFade(viewPos, light.radius);
#if __VERSION__ >= 450 && @localShadows
        attenuation *= localLightRatio(
            localLightMask(lightIndex), viewPos, viewNormal, light.position.xyz);
#endif
        specular += light.specular.xyz * specularIntensity(viewNormal, viewDir, shininess, lightDir) * attenuation;
    }

    return specular;
}
#else
vec3 doSpecularLighting(vec2 screenCoord, vec3 viewPos, vec3 viewNormal) { return vec3(0.0); }
#endif
