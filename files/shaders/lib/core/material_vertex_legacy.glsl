#version @glslVersion

#include "lib/core/profile_vertex.glsl"
#include "lib/core/material_vertex.h.glsl"

osg_ParamsBegin(MaterialVertexParams, 2, 18)
osg_Param(Material, material)
osg_Param(mat4, texMat0)
osg_Param(mat4, texMat1)
osg_Param(mat4, texMat2)
osg_Param(mat4, texMat3)
osg_Param(mat4, texMat4)
osg_Param(mat4, texMat5)
osg_Param(mat4, texMat6)
osg_Param(mat4, texMat7)
osg_ParamsEnd

Material getMaterial()
{
    return material;
}

// A legacy material has one program per map combination. The vertex stage
// needs the same presence check as the fragment stage when a location profile
// chooses between vertex lighting and its normal/specular mapped path.
bool hasMap(int map)
{
    if (map == @normalMapIndex)
        return @normalMap != 0;
    if (map == @specularMapIndex)
        return @specularMap != 0;
    if (map == @fallbackNormalMapIndex)
        return @fallbackNormalMap != 0;
    if (map == @fallbackSpecularMapIndex)
        return @fallbackSpecularMap != 0;
    return false;
}

#include "lib/core/texmat.glsl"

vec2 mapUV(int map, int unit, vec4 coord)
{
    return (texMat(unit) * coord).xy;
}
