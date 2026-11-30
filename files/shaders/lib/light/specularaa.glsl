#ifndef LIB_LIGHT_SPECULARAA
#define LIB_LIGHT_SPECULARAA

// Tokuyoshi and Kaplanyan 2019; scale keeps the lobe's energy.
float widenShininess(vec3 normal, float shininess, out float scale)
{
    vec3 dx = dFdx(normal);
    vec3 dy = dFdy(normal);
    // Twice the paper's variance of 1 / (2 pi).
    float kernel = min(0.31830989 * (dot(dx, dx) + dot(dy, dy)), 0.18);
    float roughness2 = 2.0 / (shininess + 2.0);
    float widened = min(roughness2 + kernel, 1.0);
    scale = roughness2 / widened;
    // pow(0, 0) is undefined; keep the caller's floor.
    return max(2.0 / widened - 2.0, 1e-4);
}

#endif
