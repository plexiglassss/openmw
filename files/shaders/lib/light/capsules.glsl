#ifndef LIB_LIGHT_CAPSULES
#define LIB_LIGHT_CAPSULES

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

const uint sAmbientCapsules = @actorCapsules;

/// Radii a capsule still darkens across.
const float sCapsuleReach = 4.0;

/// One segment of an actor, in view.
struct AmbientCapsule
{
    /// Start, then the radius.
    vec4 from;
    /// End, then the weight.
    vec4 to;
};

// Draw stages may not write storage buffers.
#if @lightCullWrite
#define OPENMW_CAPSULE_ACCESS
#else
#define OPENMW_CAPSULE_ACCESS readonly
#endif

layout(std430, set = 0, binding = 36) restrict OPENMW_CAPSULE_ACCESS buffer ambientCapsuleSSBO
{
    /// Live capsules in x.
    uvec4 ambientHeader;
    AmbientCapsule ambientCapsules[sAmbientCapsules];
    /// Two words of skip bits per cluster.
    uint ambientCapsuleMask[];
};

// Capsule occlusion over the hemisphere.
// https://iquilezles.org/articles/sphereao
float capsuleVisibility(vec3 point, vec3 normal, vec3 from, vec3 to, float radius)
{
    vec3 along = to - from;
    vec3 toPoint = point - from;
    float at = clamp(dot(toPoint, along) / max(dot(along, along), 1e-6), 0.0, 1.0);
    vec3 away = toPoint - at * along;
    float span = length(away);
    float reach = radius * sCapsuleReach;
    if (span < 1e-3 || span > reach)
        return 1.0;
    float open = 1.0 - max(0.0, dot(-away, normal)) * radius * radius / (span * span * span);
    open = clamp(open, 0.0, 1.0);
    // The cutoff keeps the mask exact.
    float held = 1.0 - smoothstep(reach * 0.7, reach, span);
    return 1.0 - held * (1.0 - sqrt(open * open * open));
}

#endif

#endif
