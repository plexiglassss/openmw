#ifndef LIB_LIGHT_WORLD_SHADOWS
#define LIB_LIGHT_WORLD_SHADOWS

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
#if @localWorldShadows

#include "lib/light/worldfilter.glsl"

// Texels the receiver offsets along the normal.
const float sWorldOffset = 1.0;
// Set per pipeline for blended objects.
layout(constant_id = 1) const bool worldSheet = false;
#ifdef LOCAL_SHADOW_VERTEX
// Particle corners are sheets; the constant reaches fragments only.
#define LOCAL_SHEET true
#define LOCAL_PIXEL localVertexScreen
#else
#define LOCAL_SHEET worldSheet
#define LOCAL_PIXEL gl_FragCoord.xy
#endif
// A sheet ignores casters this close, its twin layers.
const float sWorldSheet = 4.0;

// Slots the low mask bits hold.
const uint sSlotBits = (1u << uint(sLocalSlots)) - 1u;

uint localWorldWord(uint index)
{
    return gpuLightMasks[1u + sFixtureLights * sFixtureWords + sWorldRecords * sWorldWords + index];
}

// The record a light holds, plus one.
uint localWorldRecord(uint word)
{
    return (word >> uint(sLocalSlots)) & 0x3fu;
}

// The screen pass's lit shares, keyed by record, from the opaque depth.
layout(set = 0, binding = 56) uniform usampler2D worldSoftMask;

/// The screen pass's lit share of a record here, below zero without one.
float worldSoftShare(uint record, vec3 viewPos)
{
#ifdef LOCAL_SHADOW_VERTEX
    return -1.0;
#else
    ivec2 size = textureSize(worldSoftMask, 0);
    // Other views bind a one-texel placeholder.
    if (size.x <= 1)
        return -1.0;
    vec2 at = gl_FragCoord.xy * vec2(size) / screenRes - 0.5;
    ivec2 base = ivec2(floor(at));
    vec2 part = at - vec2(base);
    float sum = 0.0;
    float total = 0.0;
    for (int corner = 0; corner < 4; ++corner)
    {
        ivec2 offset = ivec2(corner & 1, corner >> 1);
        ivec2 at = clamp(base + offset, ivec2(0), size - 1);
        uvec4 texel = texelFetch(worldSoftMask, at, 0);
        uint pairs[4] = uint[4](texel.x & 0xffffu, texel.x >> 16u, texel.y & 0xffffu, texel.y >> 16u);
        float share = -1.0;
        for (int slot = 0; slot < 4; ++slot)
        {
            if ((pairs[slot] >> 10u) == record)
                share = float(pairs[slot] & 0x3ffu) / 1023.0;
        }
        if (share < 0.0)
            continue;
        // The screen pass read the depth at its block's centre.
        vec2 centre = floor((vec2(at) + 0.5) * screenRes / vec2(size)) + 0.5;
        float expected = viewPos.z + dot(localDepthSlope, centre - gl_FragCoord.xy);
        // Another surface's texel, such as the floor behind glass.
        if (abs(uintBitsToFloat(texel.z) - expected) > 0.05 * abs(viewPos.z))
            continue;
        vec2 along = mix(1.0 - part, part, vec2(offset));
        sum += along.x * along.y * share;
        total += along.x * along.y;
    }
    return total > 1e-4 ? sum / total : -1.0;
#endif
}

// Share of its light the world leaves.
float localWorldRatio(uint record, PointLight light, vec3 viewPos, vec3 viewNormal)
{
    if (record == 0u)
        return 1.0;
    vec3 toLight = light.position.xyz - viewPos;
    float square = dot(toLight, toLight);
    // Most fragments lie past the radius.
    if (square >= light.radius * light.radius)
        return 1.0;
    float dist = max(sqrt(square), 1e-4);
    vec3 lightDir = toLight / dist;
    vec3 viewDir = normalize(viewPos);
    // Shading normals decide diffuse and light through a leaf.
    if (lambert(viewNormal, lightDir, viewDir) + leafTransmit * leafThrough(viewNormal, lightDir, viewDir) <= 0.0)
        return 1.0;
    vec3 eyeFacet = localFacetKnown ? localFacet : viewNormal;
    vec3 facet = leafSide(eyeFacet, toLight);
    // The screen pass filters only the eye's side.
    bool turned = dot(facet, eyeFacet) < 0.0;
    float attenuation = calcAttenuation(light, dist);
    float luminance = dot(light.diffuse.xyz, vec3(0.2126, 0.7152, 0.0722));
    // Below one level nothing remains.
    if (attenuation * luminance < 1.0 / 255.0)
        return 1.0;
    uint base = 1u + sFixtureLights * sFixtureWords + (record - 1u) * sWorldWords;
    uint open = gpuLightMasks[base + 6u];
    vec3 origin = vec3(uintBitsToFloat(gpuLightMasks[base]), uintBitsToFloat(gpuLightMasks[base + 1u]),
        uintBitsToFloat(gpuLightMasks[base + 2u]));
    vec3 normal = mat3(osg_ViewMatrixInverse) * facet;
    uint layerWord = gpuLightMasks[base + 5u];
    bool fine = layerWord >= sWorldFineLayer;
    float texel = 2.0 * dist * sWorldTan / (fine ? sWorldFineFace : sWorldFace);
    float lift = texel * sWorldOffset + (LOCAL_SHEET ? sWorldSheet : 0.0);
    vec3 away = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz - origin + normal * lift;
    float major;
    vec2 minor;
    uint face = worldFaceOf(away, major, minor);
    // An empty face holds no depth.
    if ((open & (1u << face)) != 0u)
        return 1.0;
    float weight = uintBitsToFloat(gpuLightMasks[base + 7u]);
    float source = uintBitsToFloat(gpuLightMasks[base + 8u]);
    // The light's height over the receiver's own plane.
    float rise = dot(facet, toLight);
    if (source > sWorldBroad && !LOCAL_SHEET && !turned)
    {
        // Opaque surfaces read the screen pass's filtered share.
        float masked = worldSoftShare(record, viewPos);
        if (masked >= 0.0)
            return mix(1.0, masked, weight);
    }
    // Filter inputs follow the screen share to free registers.
    vec2 coord = worldFaceCoord(minor, major, sWorldTan);
    float scale = uintBitsToFloat(gpuLightMasks[base + 3u]);
    float bias = uintBitsToFloat(gpuLightMasks[base + 4u]);
    float layer = float((layerWord & ~sWorldFineLayer) + face);
    float size = fine ? sWorldFineFace : sWorldFace;
    float lit;
    // Opaque pipelines compile without the broad filter.
    if (source > sWorldBroad && LOCAL_SHEET)
    {
        vec3 plane = worldPlane(face, normal, away, bias, size);
        float spread;
        lit = worldBroad(
            fine, size, layer, coord, scale, bias, major, source, plane, LOCAL_PIXEL, false, spread);
    }
    else
    {
        float band = max(source, texel);
        // Actor maps own their casters' self-shadowing.
        bool selfPlane = true;
#ifdef LOCAL_SLOT_ACTOR
        selfPlane = !(LOCAL_SLOT_ACTOR);
#endif
        // Just behind its plane, the cube only aliases.
        lit = selfPlane && rise <= 0.0 && rise > -band ? 1.0
                                                     : worldSoft(fine, size, layer, coord, scale, bias, major, source);
        if (selfPlane && rise > -band)
        {
            // Its housing, inside the near plane, keeps its light.
            float far = smoothstep(1.0, 2.0, major * scale / bias);
            // The plane hides the source's lower part.
            float horizon = mix(1.0, smoothstep(-band, band, rise), far);
            lit = min(lit, horizon);
        }
    }
    return mix(1.0, lit, weight);
}

// A record's lit share at a world point.
float worldPointLit(uint record, vec3 worldPos, vec3 facet)
{
    uint base = 1u + sFixtureLights * sFixtureWords + (record - 1u) * sWorldWords;
    vec3 away = worldPos
        - vec3(uintBitsToFloat(gpuLightMasks[base]), uintBitsToFloat(gpuLightMasks[base + 1u]),
            uintBitsToFloat(gpuLightMasks[base + 2u]));
    uint layerWord = gpuLightMasks[base + 5u];
    bool fine = layerWord >= sWorldFineLayer;
    float size = fine ? sWorldFineFace : sWorldFace;
    away += facet * (2.0 * length(away) * sWorldTan / size * sWorldOffset);
    float major;
    vec2 minor;
    uint face = worldFaceOf(away, major, minor);
    float scale = uintBitsToFloat(gpuLightMasks[base + 3u]);
    float bias = uintBitsToFloat(gpuLightMasks[base + 4u]);
    // Empty faces read lit.
    if ((gpuLightMasks[base + 6u] & (1u << face)) != 0u)
        return 1.0;
    vec2 coord = worldFaceCoord(minor, major, sWorldTan);
    // Past the far plane, only nearer cube blockers hide.
    major = min(major, 0.95 * bias / (scale - 1.0));
    float layer = float((layerWord & ~sWorldFineLayer) + face);
    float lit = worldSoft(fine, size, layer, coord, scale, bias, major, uintBitsToFloat(gpuLightMasks[base + 8u]));
    return mix(1.0, lit, uintBitsToFloat(gpuLightMasks[base + 7u]));
}

#if @lightingMethodClustered
// Loads the light only for a mapped record.
float localWorldRatio(uint record, uint lightIndex, vec3 viewPos, vec3 viewNormal)
{
    if (record == 0u)
        return 1.0;
    return localWorldRatio(record, pointLight[lightIndex], viewPos, viewNormal);
}
#endif

#endif

#endif

#endif
