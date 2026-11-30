#include "lib/core/profile.glsl"
#include "lib/light/struct.glsl"

struct LightGrid {
    uint offset;
    uint count;
};

struct Cluster {
    vec4 minPoint;
    vec4 maxPoint;
};

#if __VERSION__ < 450
layout(std430, binding = 1) restrict buffer clusterSSBO {
    Cluster clusters[];
};

layout(std430, binding = 2) restrict buffer pointLightSSBO {
    PointLight pointLight[];
};

layout(std430, binding = 3) restrict buffer lightGridSSBO {
    LightGrid lightGrid[];
};

layout(std430, binding = 4) restrict buffer lightIndexListSSBO {
    uint lightIndexList[];
};

layout(std430, binding = 5) restrict buffer lightIndexCounterSSBO {
    uint globalLightIndexCount;
};
#else
// Draw stages may not write storage buffers.
#if @lightCullWrite
#define OPENMW_LIGHT_ACCESS
#else
#define OPENMW_LIGHT_ACCESS readonly
#endif

layout(std430, binding = 25) restrict OPENMW_LIGHT_ACCESS buffer clusterSSBO {
    Cluster clusters[];
};

layout(std430, binding = 26) restrict OPENMW_LIGHT_ACCESS buffer pointLightSSBO {
    PointLight pointLight[];
};

layout(std430, binding = 27) restrict OPENMW_LIGHT_ACCESS buffer lightGridSSBO {
    LightGrid lightGrid[];
};

layout(std430, binding = 28) restrict OPENMW_LIGHT_ACCESS buffer lightIndexListSSBO {
    uint lightIndexList[];
};

layout(std430, binding = 29) restrict OPENMW_LIGHT_ACCESS buffer lightIndexCounterSSBO {
    uint globalLightIndexCount;
    /// Negative lights stay off the cluster lists; these list them.
    uint negativeLightCount;
    uint negativeLights[];
};

/// A darkening light; the CPU lists these alike.
bool negativeLight(PointLight light)
{
    return any(lessThan(light.diffuse.rgb, vec3(0.0)));
}

// Box of a cluster's drawn samples; count lights reach it.
struct ClusterBound {
    vec3 minPoint;
    uint count;
    vec3 maxPoint;
    /// One where the depth pass wrote it this frame.
    uint ran;
};

layout(std430, binding = 46) restrict OPENMW_LIGHT_ACCESS buffer clusterBoundSSBO {
    ClusterBound clusterBounds[];
};
#endif

// Short CPU lists keep their light set in the grid.
uint clusterLight(inout LightGrid grid, uint index)
{
#if __VERSION__ >= 450
    if ((grid.offset & 0x80000000u) != 0u)
    {
        uint light = uint(findLSB(grid.offset & 0x7fffffffu));
        grid.offset &= grid.offset - 1u;
        return light;
    }
#endif
    return lightIndexList[grid.offset + index];
}

#include "lib/light/sun.glsl"
