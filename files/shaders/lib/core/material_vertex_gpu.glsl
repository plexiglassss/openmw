#version 430 compatibility

#include "lib/core/material_vertex.h.glsl"
#include "lib/core/gpuscene_material.glsl"

uint instanceMaterial();

Material getMaterial()
{
    return gpuMaterialParams(int(instanceMaterial()));
}

vec2 getMaterialTransparency()
{
    return gpuMaterials[int(instanceMaterial())].transparency;
}

#if __VERSION__ >= 450
// A node's own sun ambient; w is one when set.
vec4 materialSunAmbient()
{
    return gpuMaterials[int(instanceMaterial())].sunAmbient;
}
#endif

// Uber materials keep the first UV set, which every unit repeats.
vec2 mapUV(int map, int unit, vec4 coord)
{
    int id = int(instanceMaterial());
#if @gpuUber
    // Profile fallback maps retain their original UV set, not their spare sampler unit.
    if (map < 10)
    {
        unit = gpuMapUnit(id, map);
#if __VERSION__ >= 450 && @gpuUvSets
        uint coordinates = uint(gpuMaterials[id].modes.w);
        if ((coordinates & 0x80000000u) != 0u)
        {
            unit = int((coordinates >> (map * 3 + 1)) & 7u);
            switch (unit)
            {
                case 0: coord = osg_MultiTexCoord0; break;
                case 1: coord = osg_MultiTexCoord1; break;
                case 2: coord = osg_MultiTexCoord2; break;
                case 3: coord = osg_MultiTexCoord3; break;
                case 4: coord = osg_MultiTexCoord4; break;
                case 5: coord = osg_MultiTexCoord5; break;
                case 6: coord = osg_MultiTexCoord6; break;
            }
        }
#endif
    }
#endif
    return (gpuTexMat(id, unit) * coord).xy;
}

bool hasMap(int map)
{
    return gpuHasMap(int(instanceMaterial()), map);
}
