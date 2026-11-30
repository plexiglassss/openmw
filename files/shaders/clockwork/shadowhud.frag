#version 450

layout(push_constant) uniform ShadowHud
{
    mat4 hudTransform;
    uint hudMap;
};

layout(set = 2, binding = 3) uniform sampler2D hudTexture;

layout(location = 0) in vec2 hudUv;
layout(location = 1) in float hudDepth;

layout(location = 0) out vec4 hudColour;

void main()
{
    // The classic debug HUD's depth colours.
    float f = hudMap != 0u ? texture(hudTexture, hudUv).r : hudDepth;
    f = 256.0 * f;
    const float fC = floor(f) / 256.0;
    f = 256.0 * fract(f);
    float fS = floor(f) / 256.0;
    f = 256.0 * fract(f);
    float fH = floor(f) / 256.0;
    fS *= 0.5;
    fH = (fH * 0.34 + 0.66) * (1.0 - fS);
    vec3 rgb = vec3(fC > 0.5 ? (1.0 - fC) : fC, abs(fC - 0.333333), abs(fC - 0.666667));
    rgb = min(vec3(1.0), 3.0 * rgb);
    const float fMax = 1.0 / max(max(rgb.r, rgb.g), rgb.b);
    hudColour = vec4(fS + fH * fMax * rgb, 1.0);
}
