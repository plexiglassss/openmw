#version 450
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_buffer_reference : require

#include "lib/core/gamma.glsl"

layout(set = 1, binding = 0) uniform sampler2D statsImages[];

// Resource::StatsRings: frame steps, timeline blocks, graph samples.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer StatsRings
{
    uint statsWords[];
};

layout(push_constant) uniform StatsParams
{
    vec4 statsLayers[2];
    vec4 statsTarget;
    vec4 statsGlyph;
    uint statsAtlas;
    uint statsNewest;
    uint statsBlocks;
    uint statsSamples;
    StatsRings statsRings;
};

const uint sFrames = 32u;
const uint sRows = 128u;
const uint sSamples = 2048u;
const uint sBlockBase = sFrames * 2u;
const uint sSampleBase = sBlockBase + sRows * sFrames * 4u;

const uint sFillBlocks = 1u;
const uint sFillMarkers = 2u;
const uint sFillGraph = 3u;

layout(location = 0) in vec4 passColour;
layout(location = 1) in vec2 passTexel;
layout(location = 2) flat in uint passGlyph;
layout(location = 3) flat in vec4 passRect;

layout(location = 0) out vec4 statsColour;

float word(uint index)
{
    return uintBitsToFloat(statsRings.statsWords[index]);
}

// Units from the previous frame.
bool frameStep(uint frame, out float step)
{
    const uint index = frame % sFrames * 2u;
    step = word(index + 1u);
    return statsRings.statsWords[index] == frame;
}

// A row's bars, placed from the oldest frame shown.
bool onBlocks(uint row, vec2 units)
{
    const float up = clamp((units.y - passRect.y) / (passRect.w - passRect.y), 0.0, 1.0);
    const uint oldest = statsNewest - (statsBlocks - 1u);
    float offset = 0.0;
    for (uint i = 0u; i < statsBlocks; ++i)
    {
        const uint frame = oldest + i;
        float step = 0.0;
        if (i > 0u && !frameStep(frame, step))
            return false;
        offset += step;
        const uint index = sBlockBase + (row * sFrames + frame % sFrames) * 4u;
        if (statsRings.statsWords[index] != frame)
            continue;
        // The narrowest bar widens at its top only.
        const float begin = passRect.x + offset + word(index + 1u);
        const float end = passRect.x + offset + mix(word(index + 2u), word(index + 3u), up);
        if (units.x >= begin && units.x < end)
            return true;
    }
    return false;
}

// A line lights the pixel column its x falls in.
bool onMarker(vec4 layer, vec2 units)
{
    if (units.y < passRect.y || units.y >= passRect.w)
        return false;
    const uint oldest = statsNewest - (statsBlocks - 1u);
    float offset = 0.0;
    for (uint i = 0u; i <= statsBlocks; ++i)
    {
        float step = 0.0;
        if (i > 0u && !frameStep(oldest + i, step))
            return false;
        offset += step;
        if (floor((passRect.x + offset - layer.x) * layer.z) == floor(gl_FragCoord.x))
            return true;
    }
    return false;
}

float graphSample(uint series, uint first, float at)
{
    const uint below = uint(at);
    const uint base = sSampleBase + series * sSamples;
    const float value = word(base + (first + below) % sSamples);
    const float along = at - float(below);
    if (along <= 0.0)
        return value;
    return mix(value, word(base + (first + below + 1u) % sSamples), along);
}

// One sample per unit, the newest at the right.
bool onGraph(uint series, vec4 layer)
{
    const uint count = min(statsSamples, uint(passRect.z - passRect.x + 0.5));
    if (count < 2u)
        return false;
    const uint first = statsSamples - count;
    const float last = float(count - 1u);
    const float left = floor(gl_FragCoord.x) / layer.z + layer.x - passRect.x;
    const float right = left + 1.0 / layer.z;
    if (right < 0.0 || left > last)
        return false;
    const float from = clamp(left, 0.0, last);
    const float to = clamp(right, 0.0, last);
    const float atFrom = graphSample(series, first, from);
    const float atTo = graphSample(series, first, to);
    float low = min(atFrom, atTo);
    float high = max(atFrom, atTo);
    for (float at = ceil(from); at < to; at += 1.0)
    {
        const float value = graphSample(series, first, at);
        low = min(low, value);
        high = max(high, value);
    }
    const float middle = graphSample(series, first, clamp((left + right) * 0.5, 0.0, last));

    // Pixels from the bottom, as the vertex stage places them.
    const float base = (passRect.y - layer.y) * layer.z;
    const float height = (passRect.w - passRect.y) * layer.z;
    const float y = statsTarget.y - gl_FragCoord.y;
    const float centre = y - (base + middle * height);
    return (y >= base + low * height && y <= base + high * height) || (centre >= -0.5 && centre < 0.5);
}

void main()
{
    const uint code = passGlyph & 0xffu;
    const uint fill = (passGlyph >> 16) & 0xffu;
    float coverage = 1.0;
    if (code != 0u)
        coverage = texelFetch(statsImages[statsAtlas], ivec2(passTexel), 0).r;
    else if (fill != 0u)
    {
        if (statsBlocks == 0u)
            discard;
        const vec4 layer = statsLayers[(passGlyph >> 8) & 1u];
        const vec2 units = vec2(gl_FragCoord.x, statsTarget.y - gl_FragCoord.y) / layer.z + layer.xy;
        const uint index = passGlyph >> 24;
        bool lit = false;
        if (fill == sFillBlocks)
            lit = onBlocks(index, units);
        else if (fill == sFillMarkers)
            lit = onMarker(layer, units);
        else if (fill == sFillGraph)
            lit = onGraph(index, layer);
        if (!lit)
            discard;
    }
    statsColour = vec4(applyGamma(passColour.rgb, statsTarget.z, statsTarget.w), passColour.a * coverage);
}
