#ifndef LIB_LIGHT_WORLD_FILTER
#define LIB_LIGHT_WORLD_FILTER

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
#if @localWorldShadows

#include "lib/light/cubeface.glsl"

// Stored depth of every mapped light's cube.
layout(set = 0, binding = 32) uniform sampler2DArray worldShadowDepth;
// Finer cubes of moving lights.
layout(set = 0, binding = 50) uniform sampler2DArray worldFineDepth;

const float sWorldFace = float(@localWorldFaceSize);
// sWorldFineSize of sceneutil/worldshadows.hpp.
const float sWorldFineFace = 1024.0;
// The layer word's bit naming the fine atlas.
const uint sWorldFineLayer = 0x80000000u;
// Half a face's tangent, guard band included.
const float sWorldTan = @localWorldFaceTan;
// Texels a penumbra may span.
const float sWorldSoftest = 4.0;
// Sources wider than this many units search for blockers.
const float sWorldBroad = 2.0;
// Texels a broad source's penumbra may span.
const float sWorldWidest = 16.0;
// Gathers the broad blocker search spends.
const int sWorldSearch = 8;
// The filter limits grazing slopes; blocker searches follow the plane.
const float sWorldGrazing = 0.17;
// The golden angle's turn between filter taps.
const vec2 sWorldGolden = vec2(-0.7373689, 0.6754903);

// A golden-angle spiral over the unit disc.
const vec2 sWorldDisk[16] = vec2[16](vec2(0.1768, 0.0000), vec2(-0.2258, 0.2068), vec2(0.0346, -0.3938),
    vec2(0.2846, 0.3712), vec2(-0.5222, -0.0924), vec2(0.4947, -0.3147), vec2(-0.1655, 0.6155),
    vec2(-0.3156, -0.6076), vec2(0.6846, 0.2500), vec2(-0.7123, 0.2940), vec2(0.3434, -0.7337),
    vec2(0.2537, 0.8089), vec2(-0.7647, -0.4432), vec2(0.8971, -0.1972), vec2(-0.5475, 0.7788),
    vec2(-0.1265, -0.9761));

// One gather of the fine or the coarse atlas.
vec4 worldGather(bool fine, vec3 at)
{
    return fine ? textureGather(worldFineDepth, at, 0) : textureGather(worldShadowDepth, at, 0);
}

// Bilinear share a face keeps.
float worldLit(sampler2DArray atlas, float size, float layer, vec2 coord, float depth)
{
    vec2 pixel = coord * size - 0.5;
    vec2 weight = fract(pixel);
    vec4 stored = textureGather(atlas, vec3((floor(pixel) + 1.0) / size, layer), 0);
    vec4 lit = vec4(greaterThanEqual(stored, vec4(depth)));
    return mix(mix(lit.w, lit.z, weight.x), mix(lit.x, lit.y, weight.x), weight.y);
}

// Lit share, hard at a caster's foot, in one atlas.
float worldSoftAtlas(
    sampler2DArray atlas, float size, float layer, vec2 coord, float scale, float bias, float major, float source)
{
    float depth = scale - bias / major;
    vec2 pixel = floor(coord * size - 0.5) + 1.0;
    vec4 stored = textureGather(atlas, vec3(pixel / size, layer), 0);
    vec4 lit = vec4(greaterThanEqual(stored, vec4(depth)));
    // Nothing near this fragment blocks.
    if (dot(lit, vec4(1.0)) >= 4.0)
        return 1.0;
    // The mean blocker, not the nearest texel.
    vec4 shaded = vec4(1.0) - lit;
    float mean = dot(stored * shaded, vec4(1.0)) / dot(shaded, vec4(1.0));
    float blocker = bias / max(scale - mean, 1e-6);
    // A nearer blocker throws a wider penumbra.
    float spread = clamp(source * (major - blocker) * size
            / max(blocker * 2.0 * major * sWorldTan, 1e-4),
        0.7, sWorldSoftest);
    vec2 step = vec2(spread) / size;
    float soft = worldLit(atlas, size, layer, coord - step, depth);
    soft += worldLit(atlas, size, layer, coord + vec2(step.x, -step.y), depth);
    soft += worldLit(atlas, size, layer, coord + vec2(-step.x, step.y), depth);
    soft += worldLit(atlas, size, layer, coord + step, depth);
    return soft * 0.25;
}

// Lit share, hard at a caster's foot, either atlas.
float worldSoft(bool fine, float size, float layer, vec2 coord, float scale, float bias, float major, float source)
{
    // A select would gather from both atlases.
    if (fine)
        return worldSoftAtlas(worldFineDepth, size, layer, coord, scale, bias, major, source);
    return worldSoftAtlas(worldShadowDepth, size, layer, coord, scale, bias, major, source);
}

// A vector in a face's minor, minor, major frame.
vec3 worldFaceFrame(uint face, vec3 v)
{
    if (face == 0u)
        return vec3(-v.y, v.z, v.x);
    if (face == 1u)
        return vec3(v.y, v.z, -v.x);
    if (face == 2u)
        return vec3(v.x, v.z, v.y);
    if (face == 3u)
        return vec3(-v.x, v.z, -v.y);
    if (face == 4u)
        return vec3(-v.x, v.y, v.z);
    return vec3(v.x, v.y, -v.z);
}

// Receiver depth slope and the filter's grazing limit.
vec3 worldPlane(uint face, vec3 normal, vec3 away, float bias, float size)
{
    vec3 local = worldFaceFrame(face, normal);
    float span = length(away);
    float facing = -dot(normal, away) / max(span, 1e-6);
    // A facet turned from the light has no useful plane.
    if (facing <= 0.0)
        return vec3(0.0);
    facing = max(facing, 1e-6);
    vec2 plane = bias * 2.0 * sWorldTan / (size * span * facing) * vec2(local.x, -local.y);
    return vec3(plane, min(facing / sWorldGrazing, 1.0));
}

// A gather here stays on the face, guard band included.
bool worldInside(vec2 pixel, float size)
{
    return all(greaterThanEqual(pixel, vec2(0.5))) && all(lessThan(pixel, vec2(size - 0.5)));
}

// Bilinear lit share of one broad filter tap.
float worldTap(bool fine, float size, float layer, vec2 pixel, float depth)
{
    vec2 weight = fract(pixel - 0.5);
    vec4 stored = worldGather(fine, vec3((floor(pixel - 0.5) + 1.0) / size, layer));
    vec4 lit = vec4(greaterThanEqual(stored, vec4(depth)));
    return mix(mix(lit.w, lit.z, weight.x), mix(lit.x, lit.y, weight.x), weight.y);
}

// Lit share of a wide source, both penumbra sides.
/// Spread returns the penumbra's half width in texels.
/// Thorough searches every tap, so no penumbra texel reads clear.
float worldBroad(bool fine, float size, float layer, vec2 coord, float scale, float bias, float major, float source,
    vec3 plane, vec2 pixel, bool thorough, out float spread)
{
    spread = 0.0;
    float depth = scale - bias / major;
    vec2 centre = coord * size;
    // Texels one world unit spans at the receiver.
    float dense = size / (2.0 * major * sWorldTan);
    // The widest spread a blocker at the near plane throws.
    float front = bias / scale;
    float reach = clamp(source * max(major - front, 0.0) / front * dense, 1.0, sWorldWidest);
    float angle = fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715)))) * 6.2831853;
    vec2 turn = vec2(cos(angle), sin(angle));
    vec4 stored = worldGather(fine, vec3((floor(centre - 0.5) + 1.0) / size, layer));
    vec4 shaded = vec4(lessThan(stored, vec4(depth)));
    float blockers = dot(shaded, vec4(1.0));
    float sum = dot(stored, shaded);
    float samples = 4.0;
    for (int step = 0; step < sWorldSearch; ++step)
    {
        // A clear half ends the search.
        if (!thorough && step == sWorldSearch / 2 && blockers == 0.0)
            return 1.0;
        int tap = step < sWorldSearch / 2 ? step * 2 : (step - sWorldSearch / 2) * 2 + 1;
        vec2 spin = sWorldDisk[tap * (16 / sWorldSearch)];
        vec2 offset = vec2(spin.x * turn.x - spin.y * turn.y, spin.x * turn.y + spin.y * turn.x) * reach;
        // Past the face, clamped texels are no blockers.
        if (!worldInside(centre + offset, size))
            continue;
        vec4 found = worldGather(fine, vec3((floor(centre + offset - 0.5) + 1.0) / size, layer));
        // The receiver's own plane is no blocker.
        vec4 below = vec4(lessThan(found, vec4(depth + dot(plane.xy, offset))));
        blockers += dot(below, vec4(1.0));
        sum += dot(found, below);
        samples += 4.0;
    }
    if (blockers == 0.0)
        return 1.0;
    // Every texel blocked leaves no penumbra.
    if (blockers >= samples)
        return 0.0;
    float blocker = bias / max(scale - sum / blockers, 1e-6);
    // A nearer blocker throws a wider penumbra.
    spread = clamp(source * (major - blocker) / max(blocker, 1e-4) * dense, 0.7, reach);
    // A narrow disc holds few texels.
    int taps = spread < sWorldSoftest ? 8 : 32;
    float lit = 0.0;
    float count = 0.0;
    vec2 spin = turn;
    vec2 filteredPlane = plane.xy * plane.z;
    for (int tap = 0; tap < taps; ++tap)
    {
        // Each tap covers an equal share of the disc.
        vec2 offset = spin * (sqrt((float(tap) + 0.5) / float(taps)) * spread);
        spin = vec2(spin.x * sWorldGolden.x - spin.y * sWorldGolden.y,
            spin.x * sWorldGolden.y + spin.y * sWorldGolden.x);
        if (!worldInside(centre + offset, size))
            continue;
        lit += worldTap(fine, size, layer, centre + offset, depth + dot(filteredPlane, offset));
        count += 1.0;
    }
    // The first tap lies inside the guard band.
    return lit / max(count, 1.0);
}

#endif

#endif

#endif
