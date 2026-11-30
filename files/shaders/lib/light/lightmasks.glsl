#ifndef LIB_LIGHT_LIGHT_MASKS
#define LIB_LIGHT_LIGHT_MASKS

// The light mask layout every reader shares.

const uint sFixtureLights = 8u;
// Index, position, span, axis, cosine, weight.
const uint sFixtureWords = 11u;
#if @localWorldShadows
// World shadow records follow the cones.
const uint sWorldRecords = 63u;
// Origin, depth terms, layer, open faces, weight, source.
const uint sWorldWords = 9u;
#endif

// Fixture cones, then a mask per light.
layout(std430, set = 0, binding = 35) restrict readonly buffer LightMaskBuffer
{
    uint gpuLightMasks[];
};

uint lightFixtureIndex(uint fixture)
{
    return gpuLightMasks[1u + fixture * sFixtureWords];
}

// Share of its light a fixture hides.
float lightFixture(uint fixture, vec3 viewPos)
{
    uint base = 2u + fixture * sFixtureWords;
    vec3 away = viewPos
        - vec3(uintBitsToFloat(gpuLightMasks[base]), uintBitsToFloat(gpuLightMasks[base + 1u]),
            uintBitsToFloat(gpuLightMasks[base + 2u]));
    float range = uintBitsToFloat(gpuLightMasks[base + 4u]);
    float square = dot(away, away);
    // Most fragments lie past the fixture's range.
    if (square >= range * range)
        return 0.0;
    float inner = uintBitsToFloat(gpuLightMasks[base + 3u]);
    vec3 axis = vec3(uintBitsToFloat(gpuLightMasks[base + 5u]), uintBitsToFloat(gpuLightMasks[base + 6u]),
        uintBitsToFloat(gpuLightMasks[base + 7u]));
    float cosine = uintBitsToFloat(gpuLightMasks[base + 8u]);
    float dist = max(sqrt(square), 1e-4);
    float hidden = smoothstep(cosine - 0.05, cosine + 0.05, dot(away, axis) / dist);
    // The fixture's lit side keeps its light.
    hidden *= smoothstep(inner * 1.1, inner * 1.4, dist);
    // Far fixtures fade before they drop out.
    hidden *= 1.0 - smoothstep(1024.0, 1536.0, length(viewPos));
    return hidden * uintBitsToFloat(gpuLightMasks[base + 9u]) * (1.0 - smoothstep(range * 0.5, range, dist));
}

#endif
