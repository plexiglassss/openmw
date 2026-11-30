#ifndef LIB_LIGHT_SLOTSURFACE
#define LIB_LIGHT_SLOTSURFACE

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

// The surface word: facet in 28 bits, then flags.
const uint sSurfaceActor = 1u << 28u;
const uint sSurfaceFoliage = 1u << 29u;
const uint sSurfaceFacet = 1u << 30u;
const float sFacetLevels = 16383.0;

/// A unit facet in 2x14 bits, octahedral.
uint packFacet(vec3 facet)
{
    vec3 n = facet / (abs(facet.x) + abs(facet.y) + abs(facet.z));
    vec2 p = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    uvec2 q = uvec2(clamp(p * 0.5 + 0.5, 0.0, 1.0) * sFacetLevels + 0.5);
    return q.x | (q.y << 14u);
}

vec3 surfaceFacet(uint word)
{
    vec2 f = vec2(word & 0x3fffu, (word >> 14u) & 0x3fffu) / sFacetLevels * 2.0 - 1.0;
    vec3 n = vec3(f, 1.0 - abs(f.x) - abs(f.y));
    float fold = max(-n.z, 0.0);
    n.x += n.x >= 0.0 ? -fold : fold;
    n.y += n.y >= 0.0 ? -fold : fold;
    return normalize(n);
}

#ifdef SLOT_SURFACE_OUTPUT
// The prepass's third attachment.
layout(location = 2) out uvec2 slotSurfaceWord;

// Derivatives need uniform control flow: call before discards.
void writeSlotSurface(vec3 viewPos, bool actor, bool foliage)
{
    // The facet the material's local shadows take.
    vec3 facet = cross(dFdx(viewPos), dFdy(viewPos));
    float size = length(facet);
    uint word = (actor ? sSurfaceActor : 0u) | (foliage ? sSurfaceFoliage : 0u);
    if (size > 0.0)
        word |= sSurfaceFacet | packFacet(facet / (dot(facet, viewPos) > 0.0 ? -size : size));
    slotSurfaceWord = uvec2(floatBitsToUint(gl_FragCoord.z), word);
}
#endif

#endif

#endif
