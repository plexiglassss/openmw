#ifndef LIB_MATERIAL_RELIEF
#define LIB_MATERIAL_RELIEF

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

#include "lib/light/sun.glsl"

// Mips above the pixel's own keep texel grain out.
const float RELIEF_BIAS = 2.0;
// Pixel mip levels over which relief fades out.
const vec2 RELIEF_FADE = vec2(1.0, 3.0);
// Steepest tilt, as the tangent of its angle.
const float RELIEF_TILT = 0.5;

float reliefHeight(vec2 uv, float lod)
{
    return dot(sampleDiffuseMapLod(uv, lod).rgb, vec3(0.2126, 0.7152, 0.0722));
}

/// Mikkelsen's surface gradient (2010) over diffuse luminance.
vec3 reliefNormal(vec3 normal, vec3 viewPos, vec2 uv)
{
    vec2 size = diffuseMapSize();
    vec2 uvX = dFdx(uv);
    vec2 uvY = dFdy(uv);
    vec2 texelsX = uvX * size;
    vec2 texelsY = uvY * size;
    float level = max(0.5 * log2(max(max(dot(texelsX, texelsX), dot(texelsY, texelsY)), 1e-8)), 0.0);
    float fade = 1.0 - smoothstep(RELIEF_FADE.x, RELIEF_FADE.y, level);
    if (fade <= 0.0)
        return normal;
    float lod = level + RELIEF_BIAS;
    // Taps one texel of the sampled level apart.
    vec2 spacing = exp2(lod) / size;
    float height = reliefHeight(uv, lod);
    vec2 rise = vec2(reliefHeight(uv + vec2(spacing.x, 0.0), lod), reliefHeight(uv + vec2(0.0, spacing.y), lod));
    vec2 slope = (rise - height) / spacing * (weather.material.y * fade);
    // Height change per screen pixel, by the chain rule.
    float slopeX = dot(slope, uvX);
    float slopeY = dot(slope, uvY);
    vec3 alongX = dFdx(viewPos);
    vec3 alongY = dFdy(viewPos);
    vec3 acrossY = cross(alongY, normal);
    vec3 acrossX = cross(normal, alongX);
    float area = dot(alongX, acrossY);
    vec3 gradient = sign(area) * (slopeX * acrossY + slopeY * acrossX);
    // The tilt's tangent is the gradient over the area.
    float limit = RELIEF_TILT * abs(area);
    float gradient2 = dot(gradient, gradient);
    if (gradient2 > limit * limit)
        gradient *= limit * inversesqrt(gradient2);
    vec3 bent = abs(area) * normal - gradient;
    float length2 = dot(bent, bent);
    return length2 > 0.0 ? bent * inversesqrt(length2) : normal;
}

#endif

#endif
