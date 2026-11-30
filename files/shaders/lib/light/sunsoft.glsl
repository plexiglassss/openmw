#ifndef LIB_LIGHT_SUN_SOFT
#define LIB_LIGHT_SUN_SOFT

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
#include "lib/light/sunblockers.glsl"
// The setting off leaves nothing to compile.
#if @sunShadowSoftness
#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"

// Stored cascade depth, without the compare.
layout(set = 0, binding = 37) uniform sampler2D sunCascadeDepth[3];

// Penumbra width per unit of caster height, per sun disc.
const float sSunSpread = 0.008727;
// Caster height past which the penumbra stops widening.
const float sSunTallest = 2100.0;
// The weather's widest penumbra, in eighths of the reach.
const float sSunSoftest = 8.0;
// Texels the blocker search always covers.
const float sSunNearest = 2.0;
// Texels per axis the narrowest disc spans.
const float sSunFloor = 1.5;
// Map share the cascade border keeps on each side.
const float sSunBorder = 0.05;
// Taps the blocker search spends.
const int sSunSearch = 8;
// Steepest receiver slope the taps follow, rise over run.
const float sSunSteepest = 6.0;

// A golden-angle spiral over the unit disc.
const vec2 sSunDisk[16] = vec2[16](
    vec2(0.1768, 0.0000), vec2(-0.2258, 0.2068), vec2(0.0346, -0.3938), vec2(0.2846, 0.3712),
    vec2(-0.5222, -0.0924), vec2(0.4947, -0.3147), vec2(-0.1655, 0.6155), vec2(-0.3156, -0.6076),
    vec2(0.6846, 0.2500), vec2(-0.7123, 0.2940), vec2(0.3434, -0.7337), vec2(0.2537, 0.8089),
    vec2(-0.7647, -0.4432), vec2(0.8971, -0.1972), vec2(-0.5475, 0.7788), vec2(-0.1265, -0.9761));

// Interleaved gradient noise of the pixel.
float sunTurn(vec2 pixel)
{
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

// Lit share the sun's disc leaves.
float sunSoftRatio(
    sampler2DShadow map, sampler2D stored, sampler2D blockerMap, vec4 coords, mat4 space, vec4 across, vec4 down)
{
    vec3 c = coords.xyz / coords.w;
    // Float depth skips the reference clamp OpenGL applies.
    float reference = min(c.z, 1.0);
    vec2 size = vec2(textureSize(stored, 0));
    vec2 texel = 1.0 / size;
    // Shadow units one world unit spans.
    vec3 axis = vec3(space[0].w, space[1].w, space[2].w);
    float perX = length(vec3(space[0].x, space[1].x, space[2].x) - c.x * axis) / coords.w;
    float perY = length(vec3(space[0].y, space[1].y, space[2].y) - c.y * axis) / coords.w;
    float perZ = length(vec3(space[0].z, space[1].z, space[2].z) - c.z * axis) / coords.w;
    // Receiver depth per map unit, from neighbouring pixels.
    vec3 alongX = (across.xyz - c * across.w) / coords.w;
    vec3 alongY = (down.xyz - c * down.w) / coords.w;
    float det = alongX.x * alongY.y - alongX.y * alongY.x;
    vec2 slope = abs(det) > 1e-20
        ? vec2(alongX.z * alongY.y - alongX.y * alongY.z, alongX.x * alongY.z - alongX.z * alongY.x) / det
        : vec2(0.0);
    // Silhouettes mix two surfaces; bound what they can claim.
    float steepest = sSunSteepest * perZ / max(min(perX, perY), 1e-9);
    slope *= min(1.0, steepest / max(length(slope), 1e-30));
    // World units every cascade searches, inside its border.
    float world = min(0.5 * sSunSpread * weather.sunSoft.w * sSunTallest, sSunBorder / max(max(perX, perY), 1e-9));
    float angle = sunTurn(gl_FragCoord.xy) * 6.2831853;
    vec2 turn = vec2(cos(angle), sin(angle));
    vec2 wide = max(world * vec2(perX, perY), sSunNearest * texel);
    vec4 near = textureGather(stored, c.xy, 0);
    vec4 shaded = vec4(lessThan(near, vec4(reference)));
    float blockers = dot(shaded, vec4(1.0));
    // Squared weights let the tallest blockers set the height.
    vec4 drop = (c.z - near) * shaded;
    float weights = dot(drop, drop);
    float depths = dot(drop * drop, drop);
    for (int step = 0; step < sSunSearch; ++step)
    {
        // A clear half ends the search.
        if (step == sSunSearch / 2 && blockers == 0.0)
            return 1.0;
        int tap = step < sSunSearch / 2 ? step * 2 : (step - sSunSearch / 2) * 2 + 1;
        vec2 spin = sSunDisk[tap * (16 / sSunSearch)];
        vec2 offset = vec2(spin.x * turn.x - spin.y * turn.y, spin.x * turn.y + spin.y * turn.x) * wide;
        float depth = textureLod(stored, c.xy + offset, 0.0).r;
        // The receiver's own plane is no blocker.
        float plane = dot(slope, offset);
        if (depth >= min(reference + plane, 1.0))
            continue;
        blockers += 1.0;
        float below = c.z - depth;
        weights += below * below;
        depths += below * below * below;
    }
    if (blockers == 0.0)
        return 1.0;
    // Every sample blocked leaves no penumbra.
    if (blockers >= float(sSunSearch) + 4.0)
        return 0.0;
    // Height the weighted blockers stand above this point.
    float height = depths / max(weights, 1e-30) / perZ;
    // The sun's disc widens an edge with height.
    float spread = sSunSpread * weather.sunSoft.x;
    float widest = world * weather.sunSoft.y / sSunSoftest;
    // Each axis blurs at least its own texel steps.
    vec2 span = max(min(0.5 * height * spread, widest) * vec2(perX, perY), sSunFloor * texel);
    // A narrow disc holds few texels.
    int taps = max(span.x * size.x, span.y * size.y) < 2.0 ? 8 : 16;
    float lit = 0.0;
    for (int tap = 0; tap < taps; ++tap)
    {
        vec2 spin = sSunDisk[tap * (16 / taps)];
        vec2 offset = vec2(spin.x * turn.x - spin.y * turn.y, spin.x * turn.y + spin.y * turn.x) * span;
        float depth = reference + dot(slope, offset);
        float share = textureLod(map, vec3(c.xy + offset, min(depth, 1.0)), 0.0);
        // Indoors a floor before this receiver hides the tap's caster.
        if (sunBlockerMargin > 0.0 && share < 1.0)
            share = mix(share, 1.0, sunBlockedShare(blockerMap, c.xy + offset, depth, perZ));
        lit += share;
    }
    return lit / float(taps);
}

#endif

#endif

#endif
