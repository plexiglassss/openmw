#ifndef OPENMW_ONCE_TONEMAP
#define OPENMW_ONCE_TONEMAP

layout(std140, set = 0, binding = 1) uniform PostToneMap
{
    // Exposure, threshold, rate, then the white point.
    vec4 toneMapValues;
    // Bloom strength, threshold, knee, then the coarser share.
    vec4 bloomValues;
};

// exposure.omwfx 1.3 by wareya and Hrnchamd, curve at every exposure.
vec3 sceneLevel(vec3 color)
{
    // exposure.omwfx's decode yields NaN below zero.
    return pow(max(color, vec3(0.0)), vec3(2.2)) * toneMapValues.x;
}

vec3 toneMapLevel(vec3 level)
{
    const vec3 over = level - vec3(toneMapValues.y);
    const float overshoot
        = clamp(max(0.0, max(over.r, max(over.g, over.b))) * toneMapValues.z * 0.333, 0.0, 1.0);
    level = mix(level, vec3(dot(level, vec3(0.3333))), overshoot);

    const float mean = (level.r + level.g + level.b) * 0.333;
    // The white point's curve value maps to full brightness.
    const float white = toneMapValues.w / sqrt(toneMapValues.w * toneMapValues.w + 1.0);
    return level / (sqrt(mean * mean + 1.0) * white);
}

// The SDR display encoding, kept apart from the mapping.
vec3 encodeDisplay(vec3 level)
{
    return clamp(pow(abs(level), vec3(1.0 / 2.2)), 0.0, 1.0);
}

// A scene colour with its bloom, ready for display.
vec3 toneMapBloomed(vec3 color, vec3 bloom)
{
    return encodeDisplay(toneMapLevel(sceneLevel(color) + bloomValues.x * bloom));
}

#endif
