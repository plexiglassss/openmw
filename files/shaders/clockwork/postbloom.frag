#version 450

#include "lib/core/tonemap.glsl"

// The level read, then the coarser sum that joins it.
layout(set = 0, binding = 3) uniform sampler2D finer;
layout(set = 0, binding = 4) uniform sampler2D coarser;

layout(location = 0) out vec4 colour;

#if @bloomStage == 0
// The brightest linear level a scene texel adds.
const float BLOOM_CAP = 8.0;

// The share of a level above the soft threshold.
vec3 bloomSource(vec3 level)
{
    const float peak = max(level.r, max(level.g, level.b));
    const float knee = max(bloomValues.z, 1e-4);
    const float soft = clamp(peak - bloomValues.y + knee, 0.0, 2.0 * knee);
    const float above = max(soft * soft / (4.0 * knee), peak - bloomValues.y);
    return level * (above / max(peak, 1e-4));
}
#endif

void main()
{
#if @bloomStage == 2
    // A tent over the coarser sum, then this level's share.
    const vec2 uv = gl_FragCoord.xy / vec2(textureSize(finer, 0));
    const vec2 step = 1.0 / vec2(textureSize(coarser, 0));
    vec3 tent = 4.0 * textureLod(coarser, uv, 0.0).rgb;
    tent += 2.0 * textureLod(coarser, uv + vec2(step.x, 0.0), 0.0).rgb;
    tent += 2.0 * textureLod(coarser, uv - vec2(step.x, 0.0), 0.0).rgb;
    tent += 2.0 * textureLod(coarser, uv + vec2(0.0, step.y), 0.0).rgb;
    tent += 2.0 * textureLod(coarser, uv - vec2(0.0, step.y), 0.0).rgb;
    tent += textureLod(coarser, uv + step, 0.0).rgb;
    tent += textureLod(coarser, uv - step, 0.0).rgb;
    tent += textureLod(coarser, uv + vec2(step.x, -step.y), 0.0).rgb;
    tent += textureLod(coarser, uv + vec2(-step.x, step.y), 0.0).rgb;
    colour = vec4(mix(textureLod(finer, uv, 0.0).rgb, tent / 16.0, bloomValues.w), 1.0);
#else
    // Four filtered taps cover four by four texels.
    const ivec2 size = textureSize(finer, 0);
    const vec2 uv = gl_FragCoord.xy / vec2(max(size / 2, ivec2(1)));
    const vec2 step = 1.0 / vec2(size);
    vec3 sum = vec3(0.0);
    for (int tap = 0; tap < 4; ++tap)
    {
        const vec2 offset = vec2((tap & 1) == 0 ? -1.0 : 1.0, (tap & 2) == 0 ? -1.0 : 1.0);
        vec3 value = textureLod(finer, uv + offset * step, 0.0).rgb;
#if @bloomStage == 0
        // A cap keeps lone glints from flickering.
        value = bloomSource(min(sceneLevel(value), vec3(BLOOM_CAP)));
#endif
        sum += value;
    }
    colour = vec4(sum * 0.25, 1.0);
#endif
}
