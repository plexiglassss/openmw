#ifndef LIB_UTIL_DITHER
#define LIB_UTIL_DITHER

// Set per pipeline: the samples a fade spreads over.
layout(constant_id = 2) const int fadeSamples = 1;

float bayerRank(vec2 fragCoord)
{
    ivec2 at = ivec2(floor(fragCoord)) & 3;
    int bits = at.x ^ at.y;
    return float(8 * (bits & 1) + 4 * (at.y & 1) + 2 * ((bits >> 1) & 1) + ((at.y >> 1) & 1));
}

// 4x4 Bayer order; ranks at or above the fade discard.
bool ditherDiscards(vec2 fragCoord, float fade)
{
    return (bayerRank(fragCoord) + 0.5) / 16.0 >= fade;
}

// Samples kept; each sample ranks above the pixel's Bayer rank.
int fadeSampleMask(vec2 fragCoord, float fade, bool inverted, int samples)
{
    float pixel = bayerRank(fragCoord);
    float ranks = 16.0 * float(samples);
    int kept = 0;
    for (int s = 0; s < samples; ++s)
    {
        // Rotated so neighbouring pixels keep different samples.
        float rank = pixel + 16.0 * float((s + int(pixel)) % samples);
        if (inverted)
            rank = ranks - 1.0 - rank;
        if ((rank + 0.5) / ranks < fade)
            kept |= 1 << s;
    }
    return kept;
}

// Fade byte; inverted ranks complement plain ones in crossfades.
int staticFadeMask(vec2 fragCoord, int bits, int samples)
{
    if (bits == 0)
        return -1;
    return fadeSampleMask(fragCoord, 1.0 - float(bits & 127) / 127.0, (bits & 128) != 0, samples);
}

// The same order over whole pixels.
bool staticFadeDiscards(vec2 fragCoord, int bits)
{
    return staticFadeMask(fragCoord, bits, 1) == 0;
}

#if __VERSION__ >= 450
// The samples an alpha covers, dithered as alpha-to-coverage is.
int alphaCoverageMask(float alpha, vec2 fragCoord)
{
    if (fadeSamples == 1)
        return ~0;
    float rank = (bayerRank(fragCoord) + 0.5) / 16.0;
    return (1 << int(clamp(alpha, 0.0, 1.0) * float(fadeSamples) + rank)) - 1;
}
#endif

#endif
