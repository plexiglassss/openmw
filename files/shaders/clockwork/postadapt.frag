#version 450

#include "lib/luminance/constants.glsl"

layout(std140, set = 0, binding = 1) uniform PostLuminance
{
    vec2 scaling;
    vec2 target;
    float deltaTime;
    float blank;
};

// This frame's log average, then the last frame's result.
layout(set = 0, binding = 3) uniform sampler2D luminance;
layout(set = 0, binding = 4) uniform sampler2D previous;

layout(location = 0) out vec4 colour;

void main()
{
    const float current = textureLod(luminance, vec2(0.5), float(textureQueryLevels(luminance) - 1)).r;
    // The classic first frame starts from the encoded average.
    const float last = blank > 0.5 ? current : texture(previous, vec2(0.5)).r;
    const float average = exp2(current * logLumRange + minLog);
    colour = vec4(last + (average - last) * (1.0 - exp(-deltaTime * hdrExposureTime)));
}
