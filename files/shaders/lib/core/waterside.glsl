#ifndef LIB_CORE_WATERSIDE
#define LIB_CORE_WATERSIDE

#include "lib/core/scene.glsl"

#ifdef OPENMW_PULL_VERTEX
#extension GL_EXT_buffer_reference : require
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer StreamWords { uint values[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer StreamRefs { uvec2 values[]; };
#endif

// A blend crossing the water draws once per side.
layout(push_constant) uniform WaterSideParams
{
#ifdef OPENMW_PULL_VERTEX
    layout(offset = 0) StreamWords vertices;
    layout(offset = 8) StreamRefs references;
#endif
    // Zero keeps all, one the water's far side, two near.
    layout(offset = 16) int side;
}
waterSideParams;

// As classic's clip planes, four units toward the eye.
const float WATER_SIDE_MARGIN = 4.0;

// The kept side's distance past the split, for clipping.
float waterSideClip(vec3 viewPos, float margin)
{
    if (waterSideParams.side == 0)
        return 1.0;
    bool below = osg_ViewMatrixInverse[3].z < waterHeight;
    float split = waterHeight + (below ? margin : -margin);
    float height = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).z;
    float far = below ? height - split : split - height;
    return waterSideParams.side == 1 ? far : -far;
}

#endif
