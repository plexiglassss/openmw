#ifndef OPENMW_ONCE_GAMMA
#define OPENMW_ONCE_GAMMA

// The window ramp, as the 8-bit framebuffer sees it.
vec3 applyGamma(vec3 color, float gamma, float contrast)
{
    vec3 level = floor(clamp(color, 0.0, 1.0) * 255.0 + 0.5) / 256.0;
    level = (level - 0.5) * contrast + 0.5;
    level = pow(max(level, 0.0), vec3(1.0 / gamma));
    return min(level * 256.0, 255.0) / 255.0;
}

#endif
