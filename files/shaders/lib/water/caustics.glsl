#ifndef LIB_WATER_CAUSTICS
#define LIB_WATER_CAUSTICS
// Needs lib/core/scene.glsl and lib/light/sun.glsl.

// World units one caustic cell spans.
const float CAUSTIC_CELL = 150.0;
// How fast the cells' points circle, radians a second.
const float CAUSTIC_SPEED = 0.9;
// A line's glow width, in cells, and the pattern's mean.
const float CAUSTIC_WIDTH = 0.09;
const float CAUSTIC_MEAN = 0.211;
// Water depth over which the pattern fades by e.
const float CAUSTIC_DEPTH = 700.0;
// Water depth over which the pattern grows from the surface.
const float CAUSTIC_ONSET = 12.0;
// Water's refractive index, squared.
const float CAUSTIC_IOR2 = 1.7769;

/// Two fixed values in 0 to 1 per lattice cell.
vec2 causticHash(ivec2 cell)
{
    // Signed only: classic GLSL 1.20 has no unsigned types.
    int hash = (cell.x * 1597334677) ^ (cell.y * 1103515245);
    hash ^= (hash >> 16) & 0xffff;
    hash *= 0x7feb352d;
    hash ^= (hash >> 15) & 0x1ffff;
    hash *= -2073254261;
    hash ^= (hash >> 16) & 0xffff;
    return vec2(hash & 0xffff, (hash >> 16) & 0xffff) / 65535.0;
}

/// Distance to the wall between the two nearest moving points.
float causticEdge(vec2 at, float time)
{
    ivec2 base = ivec2(floor(at));
    vec2 inside = at - vec2(base);
    float first = 8.0;
    float second = 8.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            ivec2 offset = ivec2(x, y);
            vec2 phase = 6.2831853 * causticHash(base + offset);
            // Each point circles its cell at its own phase.
            vec2 point = vec2(offset) + 0.5 + 0.35 * sin(time * CAUSTIC_SPEED + phase);
            vec2 away = point - inside;
            float square = dot(away, away);
            second = min(second, max(first, square));
            first = min(first, square);
        }
    }
    return sqrt(second) - sqrt(first);
}

/// Two moving networks of glowing lines, zero to 1.1.
float causticCells(vec2 at, float time, float width)
{
    // Two warps of different size bend the walls.
    vec2 warped = at + 0.22 * sin(at.yx * 1.3 + time * vec2(0.7, 0.5))
        + 0.08 * sin(at.yx * vec2(3.1, 2.9) + time * vec2(-1.1, 0.9));
    float first = causticEdge(warped, time);
    // The second network is turned, finer and faster.
    vec2 turned = mat2(0.8, 0.6, -0.6, 0.8) * warped * 1.31 + vec2(7.3, 2.1);
    float second = causticEdge(turned, time * 1.3);
    return min(0.65 * exp(-first / width) + 0.45 * exp(-second / width), 1.5);
}

/// The moving pattern; footprint is the cells a sample spans.
float causticPattern(vec2 surface, float time, float footprint, float width, float mean)
{
    // Past a third of a cell, samples see the mean.
    float kept = 1.0 - smoothstep(0.15, 0.35, footprint);
    if (kept <= 0.0)
        return mean;
    return mix(mean, causticCells(surface / CAUSTIC_CELL, time, width), kept);
}

/// Where the refracted sun ray met the surface.
vec2 causticEntry(vec3 world, float depth)
{
    // weather.cloudSun holds the sun's slope in air.
    vec2 slope = weather.cloudSun.xy;
    float square = dot(slope, slope);
    return world.xy + slope * (depth * inversesqrt((1.0 + square) * CAUSTIC_IOR2 - square));
}
#endif
