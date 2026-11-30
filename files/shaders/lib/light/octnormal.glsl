#ifndef LIB_LIGHT_OCTNORMAL
#define LIB_LIGHT_OCTNORMAL

/// A unit normal in 24 bits, octahedral.
uint packNormal(vec3 normal)
{
    vec3 n = normal / (abs(normal.x) + abs(normal.y) + abs(normal.z));
    vec2 p = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    uvec2 q = uvec2(clamp(p * 0.5 + 0.5, 0.0, 1.0) * 4095.0 + 0.5);
    return q.x | (q.y << 12u);
}

vec3 unpackNormal(uint word)
{
    vec2 f = vec2(word & 0xfffu, (word >> 12u) & 0xfffu) / 4095.0 * 2.0 - 1.0;
    vec3 n = vec3(f, 1.0 - abs(f.x) - abs(f.y));
    float fold = max(-n.z, 0.0);
    n.x += n.x >= 0.0 ? -fold : fold;
    n.y += n.y >= 0.0 ? -fold : fold;
    return normalize(n);
}

#endif
