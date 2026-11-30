#ifndef LIB_LIGHT_SURFACE
#define LIB_LIGHT_SURFACE

// The Vulkan entries own this feature.
#if __VERSION__ >= 450 && @surfaceWeather

#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
// Unrolled, these loops inflate the uber fragments' registers and code.
#extension GL_EXT_control_flow_attributes : require

#include "lib/core/passinputs.glsl"
#include "lib/core/scene.glsl"
#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"
#include "lib/water/rain_ripples.glsl"

// The precipitation pass: the highest surface seen from above.
layout(set = 2, binding = OSG_PASS_ORTHO_DEPTH) uniform sampler2D surfaceRoof;

// Cover height where shelter starts, then is whole.
const float ROOF_NEAR = 8.0;
const float ROOF_FULL = 24.0;
// Roof texels a wall looks past itself.
const float ROOF_REACH = 2.0;
// Leaves hold back at most this share of the rain.
const float LEAF_HOLD = 0.4;
// Units between the nodes leaf shelter is smoothed over.
const float LEAF_SPACING = 64.0;
// Albedo soaked ground and standing water lose at 1.
const float WET_DARK = 0.42;
const float PUDDLE_DARK = 0.55;
// Colour a soaked surface gains as it darkens.
const float WET_SATURATION = 0.3;
// Share of level ground puddles take at most at 1.
const float PUDDLE_SHARE = 0.3;
// Noise span over which water climbs a height map.
const float PUDDLE_DEPTH = 0.1;
// Standing water rides the colour's alpha above this mark.
const float PUDDLE_MARK = 2.0;
// Walls hold less water than the ground.
const float WALL_WET = 0.6;
// Water's reflectance head on, and a rough film's at grazing.
const float WATER_F0 = 0.02;
const float FILM_F90 = 0.25;
// Highlight sharpness of a wet film, then of standing water.
const float WET_SHININESS = 48.0;
const float PUDDLE_SHININESS = 600.0;

const vec3 SURFACE_LUMA = vec3(0.2126, 0.7152, 0.0722);
// Ash: mean of the storm regions' ash ground textures.
const vec3 ASH_COLOUR = vec3(0.214, 0.197, 0.185);
// Blight: the blight cloud texture's hue at ash brightness.
const vec3 BLIGHT_COLOUR = vec3(0.279, 0.181, 0.158);
// Dust's share at 1: the texture below shows through.
const float DUST_COVER = 0.6;
// Dust's depth as a fraction of snow's: holes stay open.
const float DUST_DEPTH = 0.65;
// Dust heaps: no fine noise, and soft edges.
const float DUST_EDGE = 0.2;
// Settled snow's colour, and its share at 1.
const vec3 SNOW_COLOUR = vec3(0.8, 0.82, 0.86);
const float SNOW_COVER = 0.9;
// Cover relief waves: wind axis, cell sizes along and across.
const vec4 SNOW_WAVES[4] = vec4[4](vec4(0.8, 0.6, 720.0, 360.0), vec4(0.6, -0.8, 110.0, 220.0),
    vec4(0.8, 0.6, 22.0, 32.0), vec4(0.96, 0.28, 5.0, 5.0));
// Each wave's height in units, then its albedo grain.
const vec2 SNOW_HEIGHTS[4] = vec2[4](vec2(24.0, 0.0), vec2(6.0, 0.0), vec2(1.2, 0.05), vec2(0.35, 0.1));
// Drop cell size in units, and drops a second each.
const float DROP_CELL = 20.0;
const float DROP_RATE = 1.3;
// A crown's radius, in units.
const float CROWN_RADIUS = 1.5;
// Puddle tilt from the water's rain rings at 1.
const float RING_TILT = 0.5;
// A crown against the sky light above: faint, not white.
const float SPLASH_LIGHT = 0.2;
// Emission luminance where cover starts thinning, then is gone.
const float GLOW_KEEPS = 0.3;
const float GLOW_BARE = 0.8;

// What rain left on a surface.
struct SurfaceWater
{
    // Darkening, zero to one.
    float wet;
    // Standing water, zero to one.
    float puddle;
    // The water film's share of the highlight.
    float gloss;
    // Rings on standing water, a world tilt.
    vec2 ripple;
    // Crowns where drops land, zero to one.
    float splash;
};

// Gather lanes of solid texels; leaves draw on even texels.
vec4 roofSolidLanes(vec2 uv, vec2 size)
{
    ivec2 base = ivec2(floor(uv * size - 0.5));
    return ((base.x + base.y) & 1) == 0 ? vec4(1.0, 0.0, 1.0, 0.0) : vec4(0.0, 1.0, 0.0, 1.0);
}

// Leaf cover over a point, smoothed across a world lattice.
float roofLeaves(vec3 point, vec3 coord, vec2 uv, vec2 size, float rise)
{
    vec2 cell = (point.xy + osg_ViewMatrixInverse[3].xy) / LEAF_SPACING;
    vec2 nearest = floor(cell + 0.5);
    vec2 blend = cell + 0.5 - nearest;
    // Quadratic B-spline weights over three nodes each way.
    vec3 across = vec3(0.5 * (1.0 - blend.x) * (1.0 - blend.x), 0.75 - (blend.x - 0.5) * (blend.x - 0.5),
        0.5 * blend.x * blend.x);
    vec3 along = vec3(0.5 * (1.0 - blend.y) * (1.0 - blend.y), 0.75 - (blend.y - 0.5) * (blend.y - 0.5),
        0.5 * blend.y * blend.y);
    vec2 step = weather.roofScale.xy * (0.5 * LEAF_SPACING);
    vec2 centre = uv + (nearest - cell) * step;
    float leaves = 0.0;
    [[dont_unroll]] for (int row = 0; row < 3; ++row)
    {
        [[dont_unroll]] for (int column = 0; column < 3; ++column)
        {
            vec2 node = centre + vec2(float(column - 1), float(row - 1)) * step;
            vec4 solid = roofSolidLanes(node, size);
            vec4 over = (textureGather(surfaceRoof, node, 0) - coord.z) / weather.roofScale.z;
            vec4 cover = smoothstep(vec4(ROOF_NEAR + rise), vec4(ROOF_FULL + rise), over);
            vec4 held = cover * solid;
            // Solid cover beside it marks a roof edge, not leaves.
            float roof = max(max(held.x, held.y), max(held.z, held.w));
            leaves += across[column] * along[row] * 0.5 * dot(cover, vec4(1.0) - solid) * (1.0 - roof);
        }
    }
    return leaves;
}

// Sky over a point: one open, zero sheltered.
float surfaceExposure(vec3 away, vec3 normal, float radius)
{
    if (weather.roofScale.w <= 0.0)
        return 0.0;
    vec2 size = vec2(textureSize(surfaceRoof, 0));
    // A wall looks past its own eaves.
    float texel = 2.0 / (abs(weather.roofScale.x) * size.x);
    vec3 point = away + vec3(normal.xy * (ROOF_REACH * texel), 0.0);
    vec3 coord = point * weather.roofScale.xyz + weather.roofOffset.xyz;
    // Below the map's floor, only drawn texels are roofs.
    coord.z = max(coord.z, 0.0);
    vec2 uv = coord.xy * 0.5 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        return 1.0;
    // A slope rises across them without sheltering itself.
    float rise = 2.0 * texel * sqrt(max(1.0 - normal.z * normal.z, 0.0)) / max(normal.z, 0.25);
    vec2 blend = fract(uv * size - 0.5);
    // Even shifts keep every gather's solid lanes.
    vec4 solid = roofSolidLanes(uv, size);
    if (radius > 3.0)
    {
        rise *= radius / 3.0;
        float open = 0.0;
        float weight = 0.0;
        [[dont_unroll]] for (int row = 0; row < 4; ++row)
        {
            [[dont_unroll]] for (int column = 0; column < 4; ++column)
            {
                vec2 low = vec2(float(2 * column - 3), float(2 * row - 3));
                vec4 over = (textureGather(surfaceRoof, uv + low / size, 0) - coord.z) / weather.roofScale.z;
                vec4 gap = vec4(1.0) - smoothstep(vec4(ROOF_NEAR + rise), vec4(ROOF_FULL + rise), over);
                vec2 lowWeight = max(vec2(radius) - abs(low - blend), vec2(0.0));
                vec2 highWeight = max(vec2(radius) - abs(low + 1.0 - blend), vec2(0.0));
                vec4 weights = solid
                    * vec4(lowWeight.x * highWeight.y, highWeight.x * highWeight.y, highWeight.x * lowWeight.y,
                        lowWeight.x * lowWeight.y);
                open += dot(gap, weights);
                weight += dot(weights, vec4(1.0));
            }
        }
        return open / weight * (1.0 - LEAF_HOLD * roofLeaves(point, coord, uv, size, rise));
    }
    // Rain slants: cover fades over a tent six texels wide.
    float open = 0.0;
    float weight = 0.0;
    [[dont_unroll]] for (int row = 0; row < 3; ++row)
    {
        [[dont_unroll]] for (int column = 0; column < 3; ++column)
        {
            vec2 shift = vec2(float(2 * column - 2), float(2 * row - 2)) / size;
            vec4 over = (textureGather(surfaceRoof, uv + shift, 0) - coord.z) / weather.roofScale.z;
            vec4 gap = vec4(1.0) - smoothstep(vec4(ROOF_NEAR + rise), vec4(ROOF_FULL + rise), over);
            vec2 low = vec2(float(2 * column), float(2 * row));
            vec2 high = low + 1.0;
            vec2 lowWeight = mix(low + 1.0 - blend, 5.0 - low + blend, step(3.0, low));
            vec2 highWeight = mix(high + 1.0 - blend, 5.0 - high + blend, step(3.0, high));
            vec4 weights = solid
                * vec4(lowWeight.x * highWeight.y, highWeight.x * highWeight.y, highWeight.x * lowWeight.y,
                    lowWeight.x * lowWeight.y);
            open += dot(gap, weights);
            weight += dot(weights, vec4(1.0));
        }
    }
    return open / weight * (1.0 - LEAF_HOLD * roofLeaves(point, coord, uv, size, rise));
}

float surfaceHash(vec2 cell)
{
    precise vec3 value = fract(vec3(cell.xyx) * 0.1031);
    value += dot(value, value.yzx + 33.33);
    return fract((value.x + value.y) * value.z);
}

// Smooth value noise, zero to one.
float surfaceNoise(vec2 point)
{
    vec2 cell = floor(point);
    vec2 blend = fract(point);
    blend = blend * blend * (3.0 - 2.0 * blend);
    return mix(mix(surfaceHash(cell), surfaceHash(cell + vec2(1.0, 0.0)), blend.x),
        mix(surfaceHash(cell + vec2(0.0, 1.0)), surfaceHash(cell + vec2(1.0, 1.0)), blend.x), blend.y);
}

// Crowns of landing drops on two offset grids.
float surfaceCrowns(vec2 world, float rain)
{
    float result = 0.0;
    [[dont_unroll]] for (int layer = 0; layer < 2; ++layer)
    {
        vec2 point = world / DROP_CELL + vec2(0.37, 0.71) * float(layer);
        vec2 cell = floor(point) + 97.0 * float(layer);
        if (surfaceHash(cell) > rain)
            continue;
        vec2 drop = (vec2(surfaceHash(cell + 7.1), surfaceHash(cell + 13.7)) * 0.4 + 0.3) * DROP_CELL;
        float age = fract(osg_SimulationTime * DROP_RATE + surfaceHash(cell + 29.3));
        float distance = length((point - floor(point)) * DROP_CELL - drop);
        result += (1.0 - smoothstep(0.3, 1.0, distance / CROWN_RADIUS)) * (1.0 - smoothstep(0.0, 0.12, age));
    }
    return result;
}

// rainCombined's grids in one loop: drivers inline one rain().
vec4 surfaceRainGrids(vec2 uv, float time)
{
#if @rainRippleDetail == 2
    const int grids = 5;
#else
    const int grids = 2;
#endif
    const vec2 scales[5] = vec2[5](vec2(1.0), vec2(1.0), vec2(0.75), vec2(0.9), vec2(1.0));
    const vec2 offsets[5] = vec2[5](vec2(0.0), vec2(0.0), vec2(3.7, 18.9), vec2(5.7, 30.1), vec2(10.5, 5.7));
    vec4 result = vec4(0.0);
    [[dont_unroll]] for (int grid = 0; grid < grids; ++grid)
    {
        vec2 point = grid == 1 ? complex_mult(uv, vec2(0.4, 0.7)) + vec2(1.2, 3.0) : uv * scales[grid] + offsets[grid];
        result += rain(point, time);
    }
    return result;
}

// Rain rings on a puddle: world tilt, then crest.
vec3 surfaceRings(vec2 world, float rings)
{
    vec4 ripple = surfaceRainGrids(world / 1000.0, osg_SimulationTime) * rings;
    return vec3(-ripple.xy, 0.5 * abs(ripple.w));
}

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SurfaceCells
{
    uint regions[];
};
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer SurfaceCovers
{
    vec4 covers[];
};

vec4 surfaceCell(ivec2 cell)
{
    cell = clamp(cell, ivec2(0), weather.surfaceBounds.zw - 1);
    uint region = SurfaceCells(weather.surfaceCells).regions[cell.y * weather.surfaceBounds.z + cell.x];
    return SurfaceCovers(weather.surfaceCovers).covers[region];
}

vec4 surfaceAmounts(vec3 viewPos)
{
    if (weather.surfaceBounds.z == 0)
        return weather.surface;
    vec2 world = (mat3(osg_ViewMatrixInverse) * viewPos).xy + osg_ViewMatrixInverse[3].xy;
    vec2 position = world / 8192.0;
    ivec2 cell = ivec2(floor(position)) - weather.surfaceBounds.xy;
    if (any(lessThan(cell, ivec2(0))) || any(greaterThanEqual(cell, weather.surfaceBounds.zw)))
        return vec4(0.0);
    vec4 cover = surfaceCell(cell);
    // Blend deposited cover within 512 units of region edges.
    vec2 centre = fract(position) - 0.5;
    vec2 blend = 0.5 * smoothstep(vec2(0.4375), vec2(0.5), abs(centre));
    ivec2 step = ivec2(sign(centre));
    if (blend.x > 0.0)
        cover = mix(cover, surfaceCell(cell + ivec2(step.x, 0)), blend.x);
    if (blend.y > 0.0)
    {
        vec4 across = surfaceCell(cell + ivec2(0, step.y));
        if (blend.x > 0.0)
            across = mix(across, surfaceCell(cell + step), blend.x);
        cover = mix(cover, across, blend.y);
    }
    return cover;
}

// Rain's traces by face normal; height -1 means no map.
SurfaceWater surfaceWater(vec4 amounts, vec3 viewPos, vec3 viewNormal, vec3 albedo, bool actor, float height)
{
    SurfaceWater water = SurfaceWater(0.0, 0.0, 0.0, vec2(0.0), 0.0);
    float amount = amounts.x;
    if (amount <= 0.0 && weather.levels.z <= 0.0)
        return water;
    vec3 away = mat3(osg_ViewMatrixInverse) * viewPos;
    // Crowns and rings fade before they shrink below a pixel.
    float footprint = length(fwidth(away.xy));
    vec3 world = away + osg_ViewMatrixInverse[3].xyz;
    if (waterEnabled && world.z <= waterHeight)
        return water;
    float crowns = 1.0 - smoothstep(0.75, 2.0, footprint / CROWN_RADIUS);
    vec3 normal = normalize(mat3(osg_ViewMatrixInverse) * viewNormal);
    float open = surfaceExposure(away, normal, 3.0);
    float rain = weather.levels.z * open * smoothstep(0.7, 0.9, normal.z);
    if (rain > 0.0 && crowns > 0.0)
        water.splash = surfaceCrowns(world.xy, rain) * crowns;
    float wet = amount * open;
    if (wet <= 0.0)
        return water;
    // World-plane streaks, blended by facing, stay still as faces sway.
    float facing = normal.x * normal.x / max(dot(normal.xy, normal.xy), 0.0001);
    float streak = mix(surfaceNoise(vec2(world.x / 24.0, world.z / 320.0)),
        surfaceNoise(vec2(world.y / 24.0 + 7.0, world.z / 320.0)), facing);
    float wall = WALL_WET * (0.3 + 0.7 * streak);
    // Faces turned down stay dry.
    water.wet = wet * mix(wall, 1.0, smoothstep(0.3, 0.8, normal.z)) * smoothstep(-0.3, 0.0, normal.z);
    // Dark cracks and pores hold the most water.
    float luma = dot(albedo, SURFACE_LUMA);
    water.gloss = water.wet * clamp(1.4 - 1.6 * luma, 0.35, 1.0);
    if (actor)
        return water;
    // Level ground pools where noise is high.
    float level = smoothstep(0.94, 0.99, normal.z);
    float pool = 0.65 * surfaceNoise(world.xy / 220.0) + 0.35 * surfaceNoise(world.xy / 70.0 + 17.0);
    float reach = min(PUDDLE_SHARE * weather.levels.w * smoothstep(0.4, 1.0, wet), 0.9);
    // Cracks fill first; with heights, lows reach past the edge.
    if (height < 0.0)
        water.puddle = level * smoothstep(1.0 - reach, 1.025 - reach, pool - 0.25 * (luma - 0.2));
    else
        water.puddle = level * smoothstep(height - 0.1, height, 1.0 + (pool - 1.0 + reach) / PUDDLE_DEPTH);
    water.gloss = max(water.gloss, water.puddle);
    // Puddles ring like the water under the same rain.
    float rings = rain * water.puddle * (1.0 - smoothstep(1.5, 4.0, footprint));
    if (rings > 0.0)
    {
        vec3 ripple = surfaceRings(world.xy, rings);
        water.ripple = ripple.xy;
        water.splash += ripple.z;
    }
    return water;
}

// Share of cover and water a self-lit face keeps.
float surfaceKept(vec3 emission)
{
    return 1.0 - smoothstep(GLOW_KEEPS, GLOW_BARE, dot(emission, SURFACE_LUMA));
}

// Rain's traces scaled to the share a face keeps.
SurfaceWater surfaceWaterKept(SurfaceWater water, float kept)
{
    water.wet *= kept;
    water.puddle *= kept;
    water.gloss *= kept;
    water.ripple *= kept;
    water.splash *= kept;
    return water;
}

// A pixel's share above the water; nothing settles below.
float surfaceAboveWater(vec3 away)
{
    if (!waterEnabled)
        return 1.0;
    float height = away.z + osg_ViewMatrixInverse[3].z - waterHeight;
    return clamp(height / max(fwidth(away.z), 0.001), 0.0, 1.0);
}

struct SurfaceFootprint
{
    vec4 centre;
    vec4 axes;
    vec4 plane;
};
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer SurfaceFootprints
{
    SurfaceFootprint prints[];
};

float surfaceFootprint(vec3 world)
{
    if (weather.footprintEnd <= osg_SimulationTime)
        return 0.0;
    vec2 nearby = world.xy - playerPos.xy;
    if (dot(nearby, nearby) > 2048.0 * 2048.0)
        return 0.0;
    ivec2 cell = ivec2(floor(world.xy / 64.0));
    uint bucket = (uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u) % 64u;
    SurfaceFootprints tracks = SurfaceFootprints(weather.footprints);
    float pixel = length(fwidth(world.xy));
    float pressed = 0.0;
    [[dont_unroll]] for (uint index = 0u; index < 4u; ++index)
    {
        SurfaceFootprint mark = tracks.prints[bucket * 4u + index];
        float left = mark.centre.w - osg_SimulationTime;
        vec2 delta = world.xy - mark.centre.xy;
        float height = mark.centre.z - dot(mark.plane.xy, delta) / max(mark.plane.z, 0.001);
        if (left <= 0.0 || abs(world.z - height) > 8.0)
            continue;
        vec2 sole = vec2(dot(delta, mark.axes.xy), dot(delta, mark.axes.zw));
        float edge = max(2.0 * pixel * max(length(mark.axes.xy), length(mark.axes.zw)), 0.05);
        float mask = 1.0 - smoothstep(1.0 - edge, 1.0 + edge, dot(sole, sole));
        pressed = max(pressed, mask * min(left / 10.0, 1.0));
    }
    return pressed;
}

// Dust and snow shares, patchy on slopes.
vec2 surfaceCovers(vec4 amounts, vec3 viewPos, vec3 viewNormal, bool actor)
{
    vec2 amount = vec2(DUST_DEPTH * (amounts.y + amounts.z), amounts.w);
    if (all(lessThanEqual(amount, vec2(0.0))) || actor)
        return vec2(0.0);
    vec3 away = mat3(osg_ViewMatrixInverse) * viewPos;
    float above = surfaceAboveWater(away);
    vec3 normal = normalize(mat3(osg_ViewMatrixInverse) * viewNormal);
    float up = smoothstep(0.35, 0.9, normal.z);
    if (up <= 0.0 || above <= 0.0)
        return vec2(0.0);
    vec2 world = away.xy + osg_ViewMatrixInverse[3].xy;
    vec2 depth = amount * up * surfaceExposure(away, normal, 4.0);
    // Thin cover lies in patches that close as it deepens.
    vec2 fine = vec2(0.0, 0.3);
    vec2 patches = (1.0 - fine) * surfaceNoise(world / 150.0) + fine * surfaceNoise(world / 40.0 + 5.0);
    // Deep cover closes even the highest patches.
    patches *= mix(vec2(1.0), vec2(0.8), smoothstep(0.6, 0.9, depth));
    float pressed = surfaceFootprint(away + osg_ViewMatrixInverse[3].xyz);
    vec2 edge = vec2(DUST_EDGE, 0.1);
    vec2 shares = above * min(vec2(DUST_COVER, SNOW_COVER) * weather.levels.w, vec2(1.0))
        * smoothstep(patches - edge, patches + edge, depth) * (1.0 - 0.85 * pressed);
    return mix(vec2(0.0), shares, greaterThan(amount, vec2(0.0)));
}

// A cell corner's unit gradient.
vec2 surfaceGradient(vec2 cell)
{
    float angle = 6.2831853 * surfaceHash(cell);
    return vec2(cos(angle), sin(angle));
}

// Gradient noise: value, then slope per cell.
vec3 surfaceWave(vec2 point)
{
    vec2 cell = floor(point);
    vec2 blend = point - cell;
    vec2 ease = blend * blend * blend * (blend * (blend * 6.0 - 15.0) + 10.0);
    vec2 rate = 30.0 * blend * blend * (blend * (blend - 2.0) + 1.0);
    vec2 a = surfaceGradient(cell);
    vec2 b = surfaceGradient(cell + vec2(1.0, 0.0));
    vec2 c = surfaceGradient(cell + vec2(0.0, 1.0));
    vec2 d = surfaceGradient(cell + vec2(1.0, 1.0));
    float va = dot(a, blend);
    float vb = dot(b, blend - vec2(1.0, 0.0));
    float vc = dot(c, blend - vec2(0.0, 1.0));
    float vd = dot(d, blend - vec2(1.0, 1.0));
    float twist = va - vb - vc + vd;
    float value = va + ease.x * (vb - va) + ease.y * (vc - va) + ease.x * ease.y * twist;
    vec2 slope = a + ease.x * (b - a) + ease.y * (c - a) + ease.x * ease.y * (a - b - c + d)
        + rate * (ease.yx * twist + vec2(vb, vc) - va);
    return vec3(value, slope);
}

// A cover's grainy colour; bends the normal by its share.
vec3 surfaceCoverColour(vec3 viewPos, vec3 faceNormal, float share, float amount, vec3 colour, inout vec3 viewNormal)
{
    if (amount <= 0.0)
        return colour;
    vec3 away = mat3(osg_ViewMatrixInverse) * viewPos;
    // Waves fade out before a cell shrinks to three pixels.
    float footprint = length(fwidth(away.xy));
    if (share <= 0.0)
        return colour;
    vec2 world = away.xy + osg_ViewMatrixInverse[3].xy;
    vec2 slope = vec2(0.0);
    float grain = 0.0;
    [[dont_unroll]] for (int index = 0; index < 4; ++index)
    {
        vec4 wave = SNOW_WAVES[index];
        float fade = 1.0 - smoothstep(0.17, 0.33, footprint / min(wave.z, wave.w));
        if (fade <= 0.0)
            break;
        vec2 across = vec2(-wave.y, wave.x);
        vec3 noise = surfaceWave(vec2(dot(world, wave.xy), dot(world, across)) / wave.zw);
        vec2 rise = noise.yz / wave.zw;
        slope += (fade * SNOW_HEIGHTS[index].x) * (rise.x * wave.xy + rise.y * across);
        grain += fade * SNOW_HEIGHTS[index].y * noise.x;
    }
    // Deeper cover drifts more; the face's slope carries the waves.
    vec3 rise = vec3(slope * amount, 0.0);
    vec3 normal = normalize(mat3(osg_ViewMatrixInverse) * faceNormal);
    vec3 bent = normalize(normal - (rise - normal * dot(normal, rise)));
    viewNormal = normalize(mix(viewNormal, mat3(osg_ViewMatrix) * bent, share));
    return colour * (1.0 + grain);
}

vec3 surfaceSnowColour(vec4 amounts, vec3 viewPos, vec3 faceNormal, float snow, inout vec3 viewNormal)
{
    return surfaceCoverColour(viewPos, faceNormal, snow, amounts.w, SNOW_COLOUR, viewNormal);
}

// Settled dust in its storms' colours, grainy like snow.
vec3 surfaceDustColour(vec4 amounts, vec3 viewPos, vec3 faceNormal, float dust, inout vec3 viewNormal)
{
    float amount = amounts.y + amounts.z;
    vec3 colour = (amounts.y * ASH_COLOUR + amounts.z * BLIGHT_COLOUR) / max(amount, 0.0001);
    return surfaceCoverColour(viewPos, faceNormal, dust, DUST_DEPTH * amount, colour, viewNormal);
}

// Albedo once water fills the pores: darker, more saturated.
vec3 surfaceAlbedo(vec3 albedo, SurfaceWater water)
{
    float strength = weather.levels.w;
    float dark = WET_DARK * water.wet + (PUDDLE_DARK - WET_DARK) * water.puddle;
    vec3 richer = mix(vec3(dot(albedo, SURFACE_LUMA)), albedo, 1.0 + WET_SATURATION * strength * water.wet);
    return max(richer, vec3(0.0)) * (1.0 - min(strength * dark, 0.85));
}

// The film's share of the highlight, zero to one.
float surfaceGloss(SurfaceWater water)
{
    return min(weather.levels.w * water.gloss, 1.0);
}

float surfaceShininess(SurfaceWater water)
{
    return mix(WET_SHININESS, PUDDLE_SHININESS, water.puddle);
}

// The lobe's GGX alpha, from its Blinn-Phong exponent.
float surfaceRoughness(SurfaceWater water)
{
    return sqrt(2.0 / (surfaceShininess(water) + 2.0));
}

// A lobe's peak keeping its energy: sharp ones glint.
float surfacePeak(SurfaceWater water)
{
    return (surfaceShininess(water) + 8.0) / (8.0 * 3.14159265);
}

// Standing water lies level, rippled by the drops.
vec3 surfaceNormal(vec3 viewNormal, SurfaceWater water)
{
    if (water.puddle <= 0.0)
        return viewNormal;
    vec3 surface = vec3(water.ripple * (RING_TILT * weather.levels.w), 1.0);
    return normalize(mix(viewNormal, mat3(osg_ViewMatrix) * surface, water.puddle));
}

// Water's mirror share toward the eye; standing water's is whole.
float surfaceFresnel(vec3 viewPos, vec3 viewNormal, SurfaceWater water)
{
    float facing = clamp(dot(-normalize(viewPos), viewNormal), 0.0, 1.0);
    return WATER_F0 + (mix(FILM_F90, 1.0, water.puddle) - WATER_F0) * pow(1.0 - facing, 5.0);
}

// Height of the mirrored ray above the horizon.
float surfaceMirrorUp(vec3 viewPos, vec3 viewNormal)
{
    return (mat3(osg_ViewMatrixInverse) * reflect(normalize(viewPos), viewNormal)).z;
}

// Walls and hills hide the sky near the horizon.
float surfaceOpenSky(vec3 viewPos, vec3 viewNormal)
{
    return smoothstep(0.0, 0.5, surfaceMirrorUp(viewPos, viewNormal));
}

// Film mirrors sky light, puddles the dome; needs fog.glsl first.
vec3 surfaceSky(vec3 viewPos, vec3 viewNormal, SurfaceWater water)
{
    float up = surfaceMirrorUp(viewPos, viewNormal);
    vec3 film = sun.ambient.rgb * max(vec3(1.0) + weather.skyLight.rgb * up, vec3(0.0));
    vec3 dome = mix(fog.color.rgb, weather.skyColour.rgb, smoothstep(0.0, 0.6, up));
    return mix(film, dome, water.puddle) * surfaceOpenSky(viewPos, viewNormal);
}

// Light under standing water; ground stands in for hidden sky.
float surfaceTransmission(vec3 viewPos, vec3 viewNormal, SurfaceWater water)
{
    return 1.0
        - min(weather.levels.w * water.puddle, 1.0) * surfaceFresnel(viewPos, viewNormal, water)
        * surfaceOpenSky(viewPos, viewNormal);
}

// The sky's reflection on the film, and the drops' crowns.
vec3 surfaceReflection(vec3 viewPos, vec3 viewNormal, SurfaceWater water)
{
    vec3 above = sun.ambient.rgb * max(vec3(1.0) + weather.skyLight.rgb, vec3(0.0));
    return surfaceGloss(water) * surfaceFresnel(viewPos, viewNormal, water) * surfaceSky(viewPos, viewNormal, water)
        + above * (SPLASH_LIGHT * weather.levels.w * water.splash);
}

// The film's sun glint when lighting runs per vertex.
vec3 surfaceGlint(vec3 viewPos, vec3 viewNormal, SurfaceWater water, float shadowing)
{
    vec3 light = normalize(sun.position.xyz);
    if (dot(viewNormal, light) <= 0.0)
        return vec3(0.0);
    vec3 halfway = normalize(light - normalize(viewPos));
    float lobe = pow(max(dot(viewNormal, halfway), 0.0), surfaceShininess(water)) * surfacePeak(water);
    return surfaceGloss(water) * surfaceFresnel(viewPos, viewNormal, water) * sun.specular.rgb * (lobe * shadowing);
}

#endif

#endif
