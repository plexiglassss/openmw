#ifndef LIB_LIGHT_OCCLUSIONBLUR
#define LIB_LIGHT_OCCLUSIONBLUR

// Needs a readable ambientRaw from screengather.glsl's occlusionAt.

/// Depth a blur tap may differ by, absolute then relative.
const float sOcclusionTolerance = 8.0;
const float sOcclusionRelative = 0.05;

/// One blurred texel; a green zero marks the real target.
vec4 blurredOcclusion(ivec2 coord, ivec2 size)
{
    vec2 centre = imageLoad(ambientRaw, coord).rg;
    float tolerance = max(sOcclusionTolerance, centre.y * sOcclusionRelative);
    float sum = 0.0;
    float weight = 0.0;
#if @sunContact
    float contact = 0.0;
#endif
#if @sunContact && @pointContact
    float lamps = 0.0;
#endif
    for (int y = -1; y <= 2; ++y)
        for (int x = -1; x <= 2; ++x)
        {
#if @sunContact
            vec4 texel = imageLoad(ambientRaw, clamp(coord + ivec2(x, y), ivec2(0), size - 1));
            vec2 tap = texel.rg;
#else
            vec2 tap = imageLoad(ambientRaw, clamp(coord + ivec2(x, y), ivec2(0), size - 1)).rg;
#endif
            // Only a surface at this depth counts.
            float share = max(0.0, 1.0 - abs(tap.y - centre.y) / tolerance);
            sum += tap.x * share;
            weight += share;
#if @sunContact
            contact += texel.b * share;
#endif
#if @sunContact && @pointContact
            lamps += texel.a * share;
#endif
        }

#if @sunContact
    // Blue holds the sun's contact share.
    float lit = weight > 0.0 ? contact / weight : 1.0;
#if @pointContact
    // Alpha holds the lamps' contact share.
    float lampLit = weight > 0.0 ? lamps / weight : 1.0;
    return vec4(weight > 0.0 ? sum / weight : centre.x, 0.0, lit, lampLit);
#else
    return vec4(weight > 0.0 ? sum / weight : centre.x, 0.0, lit, 1.0);
#endif
#else
    return vec4(weight > 0.0 ? sum / weight : centre.x, 0.0, 0.0, 1.0);
#endif
}

#endif
