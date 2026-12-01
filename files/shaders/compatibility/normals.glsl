osg_Varying(mat3, normalToViewMatrix)

#if __VERSION__ >= 450
float reconstructNormalZ(vec2 xy)
{
    // BC5/UNORM quantization can put a grazing normal just outside
    // the unit circle. Keep its reconstructed Z finite.
    return sqrt(max(0.0, 1.0 - dot(xy, xy)));
}
#endif

mat3 generateTangentSpace(vec4 tangent, vec3 normal)
{
    vec3 normalizedNormal = normalize(normal);
    vec3 normalizedTangent = normalize(tangent.xyz);
    vec3 binormal = cross(normalizedNormal, normalizedTangent) * tangent.w;
    return mat3(normalizedTangent, binormal, normalizedNormal);
}

vec3 normalToView(vec3 normal)
{
    return normalize(normalToViewMatrix * normal);
}
