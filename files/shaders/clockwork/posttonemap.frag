#version 450

#include "lib/core/tonemap.glsl"

layout(set = 0, binding = 3) uniform sampler2D lastShader;
// Half size, rows from the top as the scene.
layout(set = 0, binding = 7) uniform sampler2D bloom;

layout(location = 0) out vec4 colour;

void main()
{
    const vec4 texel = texelFetch(lastShader, ivec2(gl_FragCoord.xy), 0);
    const vec2 size = vec2(textureSize(lastShader, 0));
    const vec3 glow = textureLod(bloom, vec2(gl_FragCoord.x, size.y - gl_FragCoord.y) / size, 0.0).rgb;
    colour = vec4(toneMapBloomed(texel.rgb, glow), texel.a);
}
