#version 430 compatibility

#include "lib/core/profile_vertex.glsl"
#include "lib/core/instance.h.glsl"
#include "lib/core/gpuscene_types.glsl"
#if __VERSION__ >= 450
#include "lib/core/scene.glsl"

layout(constant_id = 0) const bool instanceSkinning = true;
#endif

#ifndef OPENMW_PULL_VERTEX
osg_Attribute(6, uint, instanceSlot)
osg_Attribute(7, uint, vertexMaterial)
layout(location = 4) in uvec2 vertexSkin;
#endif

layout(std430, binding = 17) restrict readonly buffer ActorSkinBuffer
{
    uint actorSkin[];
};

#if __VERSION__ >= 450
struct PoseMatrix
{
    vec4 col0;
    vec4 col1;
    vec4 col2;
};

// The pose compute forms these per frame.
layout(std430, binding = 21) restrict readonly buffer PoseBuffer
{
    PoseMatrix poses[];
};
#endif

mat3 vertexNormal;
mat3 vertexTangent;

layout(std430, binding = 8) restrict readonly buffer InstanceBuffer
{
    Instance instances[];
};

layout(std430, binding = 10) restrict readonly buffer PlacementBuffer { Placement placements[]; };

#if @gpuMaterial
osg_VaryingFlat(int, gpuMaterialId)
#endif

osg_VaryingFlat(int, gpuInstanceFlags)
#if __VERSION__ >= 450
// A fading actor's opacity, or a static's fade byte.
osg_VaryingFlat(int, gpuFade)
#endif


uint instanceMaterial()
{
    uint material = instances[instanceSlot & 0xffffffu].material.x;
    return material == 0xffffffffu ? vertexMaterial : material;
}

uint instanceFlags()
{
    return instances[instanceSlot & 0xffffffu].meta.x >> 24u;
}

#if __VERSION__ >= 450
bool instanceActor()
{
    return (instanceFlags() & 128u) != 0u;
}

// Flag 32 marks a dynamic record under an effect root.
bool instanceEffect()
{
    return (instanceFlags() & 32u) != 0u;
}

layout(std430, binding = 9) restrict readonly buffer TerrainBatchBuffer
{
    Batch terrainBatches[];
};

uvec2 instanceTerrainPair()
{
    uint index = instanceSlot & 0xffffffu;
    Instance own = instances[index];
    if (terrainPairReady == 0u || own.material.y != 8u || own.material.w == 0u)
        return uvec2(0u);
    uint partner = own.material.w - 1u;
    Instance other = instances[partner];
    if (other.material.w != index + 1u || other.material.y != 8u
        || other.meta.yz != own.meta.yz)
        return uvec2(0u);
    uint first = terrainBatches[own.meta.x & 0xffffffu].born;
    uint second = terrainBatches[other.meta.x & 0xffffffu].born;
    if ((first != 0u && (terrainFadeTime - uintBitsToFloat(first)) / 0.3 < 1.0)
        || (second != 0u && (terrainFadeTime - uintBitsToFloat(second)) / 0.3 < 1.0))
        return uvec2(0u);
    return uvec2(other.material.x + 1u, index < partner ? 1u : 2u);
}

// Static flags stay below sixteen; dynamic records hold float fades.
bool instanceMorphs()
{
    return (instances[instanceSlot & 0xffffffu].material.y & ~7u) == 8u;
}
#endif

mat4 instanceMatrix(Instance inst)
{
    return transpose(mat4(inst.row0, inst.row1, inst.row2, vec4(0.0, 0.0, 0.0, 1.0)));
}

#if __VERSION__ >= 450
mat4 actorMatrix(uint index)
{
    PoseMatrix pose = poses[index];
    return transpose(mat4(pose.col0, pose.col1, pose.col2, vec4(0.0, 0.0, 0.0, 1.0)));
}
#else
mat4 actorMatrix(uint first)
{
    vec4 row0 = uintBitsToFloat(uvec4(actorSkin[first], actorSkin[first + 1u],
        actorSkin[first + 2u], actorSkin[first + 3u]));
    vec4 row1 = uintBitsToFloat(uvec4(actorSkin[first + 4u], actorSkin[first + 5u],
        actorSkin[first + 6u], actorSkin[first + 7u]));
    vec4 row2 = uintBitsToFloat(uvec4(actorSkin[first + 8u], actorSkin[first + 9u],
        actorSkin[first + 10u], actorSkin[first + 11u]));
    return transpose(mat4(row0, row1, row2, vec4(0.0, 0.0, 0.0, 1.0)));
}
#endif

mat4 actorTransform(Instance inst)
{
#if __VERSION__ >= 450
    // Records index poses by matrix.
    uint palette = inst.material.z - 1u + (vertexSkin.x & 0xffffffu);
#else
    uint palette = inst.material.z - 1u + (vertexSkin.x & 0xffffffu) * 12u;
#endif
    mat4 transform = actorMatrix(palette);
    if (vertexSkin.y == 0xffffffffu)
        return transform;
    uint group = inst.material.w + vertexSkin.y;
    uint first = inst.material.w + actorSkin[group];
#if __VERSION__ >= 450
    // A stray index can read a weight as the count.
    uint count = min(actorSkin[group + 1u], 4u);
#else
    uint count = actorSkin[group + 1u];
#endif
    mat4 skin = mat4(0.0);
    for (uint i = 0u; i < count; ++i)
    {
        uint bone = actorSkin[first + i * 2u];
        float weight = uintBitsToFloat(actorSkin[first + i * 2u + 1u]);
#if __VERSION__ >= 450
        skin += actorMatrix(palette + bone + 1u) * weight;
#else
        skin += actorMatrix(palette + (bone + 1u) * 12u) * weight;
#endif
    }
    skin[3].w = 1.0;
    return transform * skin;
}

// Also publishes the per-instance ids.
mat4 instanceWorld()
{
    Instance inst = instances[instanceSlot & 0xffffffu];
#if @gpuMaterial
    gpuMaterialId = int(instanceMaterial());
#endif
    gpuInstanceFlags = int(inst.meta.x >> 24u);
#if __VERSION__ >= 450
    if ((gpuInstanceFlags & 128) != 0)
        gpuInstanceFlags |= int(inst.meta.w << 8u);
#endif
#if __VERSION__ >= 450
#if @ditherFade || @fadeBlend
    gpuFade = int(inst.material.y);
#else
    // The cull packs a static's fade above its index.
    gpuFade = int(instanceSlot >> 24u);
#endif
#endif
    mat4 world = instanceMatrix(inst);
    if (inst.meta.z != 0u)
    {
        vec4 placement = placements[inst.meta.y].offset;
        world[3].xyz += placement.xyz;
#if __VERSION__ >= 450 && !@ditherFade && !@fadeBlend && (@orderIndependent == 1 || @waterSide)
        // Chunk swaps use complementary coverage.
        int swap = int(round(abs(placement.w) * 127.0));
        swap |= placement.w < 0.0 ? 128 : 0;
        if (swap != 0 && gpuFade == swap)
            gpuFade |= 256;
#endif
    }
    vertexNormal = mat3(world);
    vertexTangent = mat3(world);
#if __VERSION__ >= 450
    if (!instanceSkinning)
        return world;
#endif
    if (inst.material.z == 0u || vertexSkin.y == 0xfffffffeu)
        return world;
    mat4 skin = actorTransform(inst);
    if ((vertexSkin.x & 0x1000000u) != 0u)
        vertexNormal *= mat3(skin);
    if ((vertexSkin.x & 0x2000000u) != 0u)
        vertexTangent *= mat3(skin);
    return world * skin;
}

mat3 instanceNormal()
{
    return vertexNormal;
}

vec4 instanceTangent(vec4 tangent)
{
    return vec4(vertexTangent * tangent.xyz, tangent.w);
}

#if __VERSION__ >= 450
/// One where flat faces meet only at creases.
float instanceFaceted()
{
    // Palette bit 26, set by the packer.
    return float((vertexSkin.x >> 26u) & 1u);
}
#endif

vec3 instanceWorldOffset(vec3 nodePosition)
{
#if __VERSION__ >= 450
    // Records sit relative to the view's eye.
    return osg_ViewMatrixInverse[3].xyz;
#else
    return vec3(0.0);
#endif
}
