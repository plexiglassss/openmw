#ifndef LIB_WATER_RIPPLES
#define LIB_WATER_RIPPLES

float getTemporalWaveSizeMultiplier(in float time)
{
    return 1.0 + 0.055 * sin(16.0 * time) + 0.065 * sin(12.87645 * time);
}

// A tagged pair describes two sides of a moving surface swimmer's wake.
// Stamp a tapered crest/trough in the swimmer's local frame. The existing
// spring simulation propagates and damps it; no extra texture or pass.
vec2 applySwimmerWake(vec2 heights, vec2 pixel, vec2 left, vec2 right, float radius)
{
    if (radius <= 0.0)
        return heights;
    vec2 delta = pixel - 0.5 * (left + right);
    if (max(abs(delta.x), abs(delta.y)) > 7.0 * radius)
        return heights;
    vec2 span = 0.5 * (left - right);
    float halfWidth = length(span);
    if (halfWidth < 0.01)
        return heights;
    vec2 side = span / halfWidth;
    vec2 forward = vec2(side.y, -side.x);
    float along = -dot(delta, forward) / radius;
    if (along <= -1.65 || along >= 3.8)
        return heights;
    float taper = smoothstep(-1.65, -0.8, along) * (1.0 - smoothstep(1.3, 3.8, along));
    float width = max(0.0, halfWidth / radius + 0.62 * along);
    float edge = abs(dot(delta, side)) / radius - width;
    float crest = 1.0 - smoothstep(0.0, 0.45, abs(edge));
    float trough = 1.0 - smoothstep(0.0, 0.45, abs(edge - 0.62));
    float strength = 0.65 * taper * max(crest, trough);
    float level = 1.6 * crest - 0.95 * trough;
    return mix(heights, vec2(level), strength);
}

vec4 applySprings(in vec4 samplerData, in vec4 n, in vec4 n2)
{
    vec4 storage = vec4(0.0, samplerData.r, 0.0, 0.0);

    // Tweak to look most like water, not a physically accurate simulation
    const float a = 0.28;
    const float udamp = 0.04;
    const float vdamp = 0.04;

    // Apply 2d wave equation with dampening
    // Continous impulse needed to maintain simulation, otherwise ripples will fade
    float nsum = n.x + n.y + n.z + n.w;
    storage.r = a * nsum + ((2.0 - udamp - vdamp) - 4.0 * a) * samplerData.r - (1.0 - vdamp) * samplerData.g;

    // Calculate normal and store in blue-alpha channel
    storage.ba = 2.0 * (n.xz - n.yw) + 0.5 * (n2.xz - n2.yw);

    return storage;
}

#endif
