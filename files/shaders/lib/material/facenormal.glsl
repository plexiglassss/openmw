#ifndef LIB_MATERIAL_FACENORMAL
#define LIB_MATERIAL_FACENORMAL

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

// Cosines of 30 and 15 degrees: full bend, then none.
const vec2 FACE_BEND = vec2(0.866, 0.966);

/// Bends far-off normals onto their triangle's plane, by weight.
vec3 faceCorrectedNormal(vec3 normal, vec3 viewPos, float weight)
{
    vec3 face = cross(dFdx(viewPos), dFdy(viewPos));
    float face2 = dot(face, face);
    if (face2 <= 0.0)
        return normal;
    face *= inversesqrt(face2);
    float agree = dot(face, normal);
    if (agree < 0.0)
    {
        face = -face;
        agree = -agree;
    }
    float bend = weight * (1.0 - smoothstep(FACE_BEND.x, FACE_BEND.y, agree));
    return normalize(mix(normal, face, bend));
}

#endif

#endif
