#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#include "lib/core/profile_fragment.glsl"
#include "lib/core/passinputs.glsl"
#include "lib/core/material_fragment.h.glsl"

osg_ParamsBegin(MaterialParams, 2, 18)
osg_Param(Material, material)
osg_Param(float, alphaRef)
osg_Param(vec4, envMapColor)
osg_Param(vec2, envMapLumaBias)
osg_Param(mat2, bumpMapMatrix)
osg_Param(mat4, texMat0)
osg_Param(mat4, texMat1)
osg_Param(mat4, texMat2)
osg_Param(mat4, texMat3)
osg_Param(mat4, texMat4)
osg_Param(mat4, texMat5)
osg_Param(mat4, texMat6)
osg_Param(mat4, texMat7)
osg_ParamsEnd

osg_Sampler2D(diffuseMap, OSG_MAP_DIFFUSE)
osg_Sampler2D(darkMap, OSG_MAP_DARK)
osg_Sampler2D(detailMap, OSG_MAP_DETAIL)
osg_Sampler2D(decalMap, OSG_MAP_DECAL)
osg_Sampler2D(emissiveMap, OSG_MAP_EMISSIVE)
osg_Sampler2D(normalMap, OSG_MAP_NORMAL)
osg_Sampler2D(envMap, OSG_MAP_ENV)
osg_Sampler2D(specularMap, OSG_MAP_SPECULAR)
osg_Sampler2D(bumpMap, OSG_MAP_BUMP)
osg_Sampler2D(glossMap, OSG_MAP_GLOSS)
osg_Sampler2D(blendMap, OSG_MAP_BLEND)


Material getMaterial()
{
    return material;
}

// Maps are compiled in or out per program.
bool hasMap(int map)
{
    if (map == @diffuseMapIndex)
        return @diffuseMap != 0;
    if (map == @darkMapIndex)
        return @darkMap != 0;
    if (map == @detailMapIndex)
        return @detailMap != 0;
    if (map == @decalMapIndex)
        return @decalMap != 0;
    if (map == @emissiveMapIndex)
        return @emissiveMap != 0;
    if (map == @normalMapIndex)
        return @normalMap != 0;
    if (map == @envMapIndex)
        return @envMap != 0;
    if (map == @specularMapIndex)
        return @specularMap != 0;
    if (map == @bumpMapIndex)
        return @bumpMap != 0;
    if (map == @glossMapIndex)
        return @glossMap != 0;
    if (map == @fallbackNormalMapIndex)
        return @fallbackNormalMap != 0;
    if (map == @fallbackSpecularMapIndex)
        return @fallbackSpecularMap != 0;
    return @blendMap != 0;
}

vec4 sampleDiffuseMap(vec2 uv)
{
    return texture2D(diffuseMap, uv);
}

#if __VERSION__ >= 450
vec4 sampleDiffuseMapLod(vec2 uv, float lod)
{
    return textureLod(diffuseMap, uv, lod);
}

vec2 diffuseMapSize()
{
    return vec2(textureSize(diffuseMap, 0));
}
#endif

vec4 sampleDarkMap(vec2 uv)
{
    return texture2D(darkMap, uv);
}

vec4 sampleDetailMap(vec2 uv)
{
    return texture2D(detailMap, uv);
}

vec4 sampleDecalMap(vec2 uv)
{
    return texture2D(decalMap, uv);
}

vec4 sampleEmissiveMap(vec2 uv)
{
    return texture2D(emissiveMap, uv);
}

vec4 sampleNormalMap(vec2 uv)
{
    return texture2D(normalMap, uv);
}

vec4 sampleEnvMap(vec2 uv)
{
    return texture2D(envMap, uv);
}

vec4 sampleSpecularMap(vec2 uv)
{
    return texture2D(specularMap, uv);
}

vec4 sampleBumpMap(vec2 uv)
{
    return texture2D(bumpMap, uv);
}

vec4 sampleGlossMap(vec2 uv)
{
    return texture2D(glossMap, uv);
}

vec4 sampleBlendMap(vec2 uv)
{
    return texture2D(blendMap, uv);
}

vec2 mapSize(int map)
{
#if @useGPUShader4
    if (map == @diffuseMapIndex)
        return vec2(textureSize2D(diffuseMap, 0));
    if (map == @darkMapIndex)
        return vec2(textureSize2D(darkMap, 0));
    if (map == @detailMapIndex)
        return vec2(textureSize2D(detailMap, 0));
    if (map == @decalMapIndex)
        return vec2(textureSize2D(decalMap, 0));
    if (map == @emissiveMapIndex)
        return vec2(textureSize2D(emissiveMap, 0));
    if (map == @normalMapIndex)
        return vec2(textureSize2D(normalMap, 0));
    if (map == @envMapIndex)
        return vec2(textureSize2D(envMap, 0));
    if (map == @specularMapIndex)
        return vec2(textureSize2D(specularMap, 0));
    if (map == @bumpMapIndex)
        return vec2(textureSize2D(bumpMap, 0));
    if (map == @glossMapIndex)
        return vec2(textureSize2D(glossMap, 0));
    return vec2(textureSize2D(blendMap, 0));
#else
    return vec2(256.0);
#endif
}

float mapMipmapLevel(vec2 scaledUV)
{
    vec2 dUVdx = dFdx(scaledUV);
    vec2 dUVdy = dFdy(scaledUV);
    float maxDUVSquared = max(dot(dUVdx, dUVdx), dot(dUVdy, dUVdy));
    return max(0.0, 0.5 * log2(maxDUVSquared));
}

float mapCoverageScale(int map, vec2 uv)
{
#if @adjustCoverage
    return 1.0 + mapMipmapLevel(uv * mapSize(map)) * 0.25;
#else
    return 1.0;
#endif
}

#include "lib/core/texmat.glsl"

vec2 transformUV(int unit, vec2 uv)
{
    return (texMat(unit) * vec4(uv, 0.0, 1.0)).xy;
}

float getAlphaRef()
{
    return alphaRef;
}

vec4 getEnvMapColor()
{
    return envMapColor;
}

vec2 getEnvMapLumaBias()
{
    return envMapLumaBias;
}

mat2 getBumpMapMatrix()
{
    return bumpMapMatrix;
}

#if __VERSION__ < 450
uniform sampler2D fallbackNormalMap;
uniform sampler2D fallbackSpecularMap;
vec4 sampleFallbackNormalMap(vec2 uv)
{
    return texture2D(fallbackNormalMap, uv);
}
vec4 sampleFallbackSpecularMap(vec2 uv)
{
    return texture2D(fallbackSpecularMap, uv);
}
#endif
