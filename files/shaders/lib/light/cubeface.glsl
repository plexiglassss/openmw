#ifndef LIB_LIGHT_CUBE_FACE
#define LIB_LIGHT_CUBE_FACE

// Face of a direction, with its parts.
uint worldFaceOf(vec3 away, out float major, out vec2 minor)
{
    vec3 size = abs(away);
    if (size.x >= size.y && size.x >= size.z)
    {
        major = size.x;
        minor = vec2(away.x > 0.0 ? -away.y : away.y, away.z);
        return away.x > 0.0 ? 0u : 1u;
    }
    if (size.y >= size.z)
    {
        major = size.y;
        minor = vec2(away.y > 0.0 ? away.x : -away.x, away.z);
        return away.y > 0.0 ? 2u : 3u;
    }
    major = size.z;
    minor = vec2(away.z > 0.0 ? -away.x : away.x, away.y);
    return away.z > 0.0 ? 4u : 5u;
}

// A face's texel for a direction's parts.
vec2 worldFaceCoord(vec2 minor, float major, float tangent)
{
    return vec2(0.5) + vec2(0.5, -0.5) * minor / (major * tangent);
}

#endif
