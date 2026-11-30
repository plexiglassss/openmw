#ifndef LIB_LIGHT_AMBIENT_OCCLUSION
#define LIB_LIGHT_AMBIENT_OCCLUSION

// The Vulkan entries own this feature.
#if __VERSION__ >= 450 && @ambientOcclusion

#include "lib/core/passinputs.glsl"
#include "lib/core/scene.glsl"

// Half resolution, filtered on the way up.
layout(set = 2, binding = OSG_PASS_AMBIENT) uniform sampler2D ambientOcclusionMap;

#if @actorOcclusion
#include "lib/light/capsules.glsl"

#if @gpuInstanced && !defined(GPU_INSTANCE_FLAGS)
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif

// An actor reads no capsule.
bool actorFragment()
{
#if @gpuInstanced
    // Flag 128 marks an actor instance.
    return (gpuInstanceFlags & 128) != 0;
#else
    return false;
#endif
}

// Capsules this cluster keeps.
uvec2 capsuleMaskAt(int tile)
{
    uint at = uint(tile) * 2u;
    // Header y counts the clusters a cull wrote.
    if (tile < 0 || uint(tile) >= ambientHeader.y || at + 1u >= uint(ambientCapsuleMask.length()))
        return uvec2(~0u);
    return uvec2(ambientCapsuleMask[at], ambientCapsuleMask[at + 1u]);
}

// The low n bits of a word.
uint lowBits(uint n)
{
    return n >= 32u ? ~0u : (1u << n) - 1u;
}

// Capsules near this fragment, nothing else.
float actorVisibility(vec3 viewPos, vec3 viewNormal)
{
    if (ambientHeader.x == 0u || actorFragment())
        return 1.0;
    // Vulkan measures gl_FragCoord from the top.
    vec2 screenCoord = vec2(gl_FragCoord.x, screenRes.y - gl_FragCoord.y);
    uvec2 live = ~capsuleMaskAt(getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z));
    // Bits past the live count name stale records.
    uint count = min(ambientHeader.x, sAmbientCapsules);
    live &= uvec2(lowBits(count), lowBits(max(count, 32u) - 32u));
    float visibility = 1.0;
    for (uint word = 0u; word < 2u; ++word)
    {
        uint bits = live[word];
        while (bits != 0u)
        {
            uint i = uint(findLSB(bits)) + word * 32u;
            bits &= bits - 1u;
            vec4 from = ambientCapsules[i].from;
            vec4 to = ambientCapsules[i].to;
            float held = capsuleVisibility(viewPos, viewNormal, from.xyz, to.xyz, from.w);
            visibility = min(visibility, mix(1.0, held, to.w));
        }
    }
    return visibility;
}
#endif

float ambientOcclusionAt(vec2 screenCoord, vec3 viewPos, vec3 viewNormal)
{
    vec2 occlusion = textureLod(ambientOcclusionMap, screenCoord / screenRes, 0.0).rg;
#if @actorOcclusion
    // The placeholder marks a pass reading none.
    if (occlusion.g < 0.5)
        return min(occlusion.r, actorVisibility(viewPos, viewNormal));
#endif
    return occlusion.r;
}

#if @sunContact
// Sunlight the occlusion pass's short rays let through.
float sunContactAt(vec2 screenCoord)
{
    return textureLod(ambientOcclusionMap, screenCoord / screenRes, 0.0).b;
}
#endif

#if @sunContact && @pointContact
// Lamp light the occlusion pass's short rays let through.
float lampContactAt(vec2 screenCoord)
{
    return textureLod(ambientOcclusionMap, screenCoord / screenRes, 0.0).a;
}
#endif

#endif
#endif
