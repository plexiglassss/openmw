#version 450

#include "lib/luminance/constants.glsl"

// The chain's own values, in the technique block's binding.
layout(std140, set = 0, binding = 1) uniform PostLuminance
{
    vec2 scaling;
    vec2 target;
    float deltaTime;
    float blank;
};

layout(set = 0, binding = 3) uniform sampler2D scene;

layout(location = 0) out vec4 colour;

void main()
{
    // The scene viewport cancels the fullscreen triangle's scaling.
    const vec2 uv = gl_FragCoord.xy / target;
    const float lum = max(dot(texture(scene, uv).rgb, vec3(0.2126, 0.7152, 0.0722)), epsilon);
    colour = vec4(clamp((log2(lum) - minLog) * invLogLumRange, 0.0, 1.0));
}
