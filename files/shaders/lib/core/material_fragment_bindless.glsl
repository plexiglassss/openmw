#version 430 compatibility
#include "lib/core/profile_fragment.glsl"

#include "lib/core/fragment_extensions.glsl"

#if __VERSION__ < 450
#ifdef GL_NV_gpu_shader5
#define GPU_SAMPLER(handle) sampler2D(handle)
#else
#define GPU_SAMPLER(handle) nonuniformEXT(sampler2D(handle))
#endif
#else
#if @bindlessSubgroups
#extension GL_KHR_shader_subgroup_ballot : require
#endif
layout(set = 1, binding = 0) uniform sampler2D textures[];
#define GPU_SAMPLER(slot) textures[nonuniformEXT(slot)]
#endif

#include "lib/core/material_fragment.h.glsl"
#include "lib/core/gpuscene_material.glsl"

osg_VaryingFlat(int, gpuMaterialId)

Material getMaterial()
{
    return gpuMaterialParams(gpuMaterialId);
}

vec2 getMaterialTransparency()
{
    return gpuMaterials[gpuMaterialId].transparency;
}

#if __VERSION__ >= 450
// A flora mesh's leaves, marked at load.
bool materialFoliage()
{
    return (gpuMaterials[gpuMaterialId].modes.w & 1) != 0;
}

// A node's own sun ambient; w is one when set.
vec4 materialSunAmbient()
{
    return gpuMaterials[gpuMaterialId].sunAmbient;
}

// An enchantment's glow in the environment map slot.
bool materialGlow()
{
    return (gpuMaterials[gpuMaterialId].modes.z & (1 << 30)) != 0;
}
#endif

bool hasMap(int map)
{
    return gpuHasMap(gpuMaterialId, map);
}

// Slot zero means the map is absent.
uint mapHandle(int map)
{
    return gpuMaterials[gpuMaterialId].maps[map] - 1u;
}

// Absent maps sample as white.
vec4 sampleMap(int map, vec2 uv)
{
    if (!hasMap(map))
        return vec4(1.0);
#if __VERSION__ >= 450 && @bindlessSubgroups
    uint handle = mapHandle(map);
    uint first = subgroupBroadcastFirst(handle);
    // One handle across the subgroup samples without a loop.
    if (subgroupBallot(handle == first) == subgroupBallot(true))
        return texture(textures[first], uv);
#endif
    return texture(GPU_SAMPLER(mapHandle(map)), uv);
}

#if __VERSION__ >= 450
vec4 terrainPartner(uint material, vec2 uv, vec2 dx, vec2 dy)
{
    vec4 result = vec4(1.0);
    for (int unit = 0; unit < 2; ++unit)
    {
        int map = unit == 0 ? @diffuseMapIndex : @blendMapIndex;
        uint handle = gpuMaterials[material].maps[map];
        if (handle == 0u)
            continue;
        mat4 transform = gpuTexMat(int(material), unit);
        vec2 position = (transform * vec4(uv, 0.0, 1.0)).xy;
        vec2 sx = (transform * vec4(dx, 0.0, 0.0)).xy;
        vec2 sy = (transform * vec4(dy, 0.0, 0.0)).xy;
        vec4 sampled = textureGrad(GPU_SAMPLER(handle - 1u), position, sx, sy);
        if (unit == 0)
            result.rgb = sampled.rgb;
        else
            result.a = sampled.a;
    }
    return result;
}
#endif

vec4 sampleDiffuseMap(vec2 uv)
{
    return sampleMap(@diffuseMapIndex, uv);
}

#if __VERSION__ >= 450
vec4 sampleDiffuseMapLod(vec2 uv, float lod)
{
    if (!hasMap(@diffuseMapIndex))
        return vec4(1.0);
    return textureLod(GPU_SAMPLER(mapHandle(@diffuseMapIndex)), uv, lod);
}

vec2 diffuseMapSize()
{
    if (!hasMap(@diffuseMapIndex))
        return vec2(1.0);
    return vec2(textureSize(GPU_SAMPLER(mapHandle(@diffuseMapIndex)), 0));
}
#endif

vec4 sampleDarkMap(vec2 uv)
{
    return sampleMap(@darkMapIndex, uv);
}

vec4 sampleDetailMap(vec2 uv)
{
    return sampleMap(@detailMapIndex, uv);
}

vec4 sampleDecalMap(vec2 uv)
{
    return sampleMap(@decalMapIndex, uv);
}

vec4 sampleEmissiveMap(vec2 uv)
{
    return sampleMap(@emissiveMapIndex, uv);
}

vec4 sampleNormalMap(vec2 uv)
{
    return sampleMap(@normalMapIndex, uv);
}

vec4 sampleEnvMap(vec2 uv)
{
    return sampleMap(@envMapIndex, uv);
}

vec4 sampleSpecularMap(vec2 uv)
{
    return sampleMap(@specularMapIndex, uv);
}

vec4 sampleBumpMap(vec2 uv)
{
    return sampleMap(@bumpMapIndex, uv);
}

vec4 sampleGlossMap(vec2 uv)
{
    return sampleMap(@glossMapIndex, uv);
}

vec4 sampleBlendMap(vec2 uv)
{
    return sampleMap(@blendMapIndex, uv);
}

// The sky's mask, after the material maps.
vec4 sampleMaskMap(vec2 uv)
{
    return sampleMap(11, uv);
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
    if (!hasMap(map))
        return 1.0;
    vec2 size = vec2(textureSize(GPU_SAMPLER(mapHandle(map)), 0));
    return 1.0 + mapMipmapLevel(uv * size) * 0.25;
#else
    return 1.0;
#endif
}

vec2 transformUV(int unit, vec2 uv)
{
    return (gpuTexMat(gpuMaterialId, unit) * vec4(uv, 0.0, 1.0)).xy;
}

#if __VERSION__ >= 450
// Bit 16 + map: shares the diffuse map's transform.
vec2 uberMapUV(int map, vec2 diffuseUV, vec2 coord)
{
    if ((gpuMaterials[gpuMaterialId].modes.z & (1 << (16 + map))) != 0)
        return diffuseUV;
    return transformUV(gpuMapUnit(gpuMaterialId, map), coord);
}
#endif

float getAlphaRef()
{
    return gpuMaterials[gpuMaterialId].params.w;
}

vec4 getEnvMapColor()
{
    return gpuMaterials[gpuMaterialId].envMapColor;
}

vec2 getEnvMapLumaBias()
{
    return gpuMaterials[gpuMaterialId].lumaBias.xy;
}

mat2 getBumpMapMatrix()
{
    return mat2(gpuMaterials[gpuMaterialId].bumpMatrix);
}

vec4 sampleFallbackNormalMap(vec2 uv)
{
    return sampleMap(@fallbackNormalMapIndex, uv);
}

vec4 sampleFallbackSpecularMap(vec2 uv)
{
    return sampleMap(@fallbackSpecularMapIndex, uv);
}
