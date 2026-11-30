#version @glslVersion
#define OPENMW_NO_COLOR_OUTPUT
#include "lib/core/profile_fragment.glsl"

#include "lib/core/material_fragment.h.glsl"

osg_Varying(vec2, diffuseMapUV)
osg_Varying(float, alphaPassthrough)

void main()
{
    float alpha = sampleDiffuseMap(diffuseMapUV).a * alphaPassthrough;

    const float depthAlpha = 0.499;

    if (alpha < depthAlpha)
        discard;

#if __VERSION__ >= 450 && @roofMap && @surfaceWeather && @gpuMaterial
    // Leaves fill even texels only; odd texels keep solid cover.
    if (materialFoliage() && ((int(gl_FragCoord.x) + int(gl_FragCoord.y)) & 1) != 0)
        discard;
#endif

    // DO NOT write to color!
    // This is in charge of only updating depth buffer.
}
