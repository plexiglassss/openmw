#ifndef LIB_LIGHT_FACE_DIRECTION
#define LIB_LIGHT_FACE_DIRECTION

// A direction from its face and parts.
vec3 faceDirection(uint face, vec2 ratio)
{
    if (face == 0u)
        return vec3(1.0, -ratio.x, ratio.y);
    if (face == 1u)
        return vec3(-1.0, ratio.x, ratio.y);
    if (face == 2u)
        return vec3(ratio.x, 1.0, ratio.y);
    if (face == 3u)
        return vec3(-ratio.x, -1.0, ratio.y);
    if (face == 4u)
        return vec3(-ratio.x, ratio.y, 1.0);
    return vec3(ratio.x, ratio.y, -1.0);
}

#endif
