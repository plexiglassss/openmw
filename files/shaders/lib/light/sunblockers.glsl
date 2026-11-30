#ifndef LIB_LIGHT_SUN_BLOCKERS
#define LIB_LIGHT_SUN_BLOCKERS

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
#include "lib/light/shadowparams.glsl"

// The nearest world surface behind each cascade's casters.
layout(set = 0, binding = 49) uniform sampler2D sunCascadeBlockers[3];

// Sun shadow share a world blocker in front removes.
float sunBlockedShare(sampler2D blockers, vec2 uv, float reference, float perZ)
{
    // Edge texels hold no caster; take the nearest neighbour.
    vec4 near = textureGather(blockers, uv, 0);
    // The blocker pass marks texels without a caster zero.
    near += vec4(equal(near, vec4(0.0)));
    float blocker = min(min(near.x, near.y), min(near.z, near.w));
    if (blocker >= 1.0)
        return 0.0;
    float behind = (reference - blocker) / max(perZ, 1e-9);
    return smoothstep(sunBlockerMargin, sunBlockerMargin * 2.0, behind);
}

#endif

#endif
