#version @glslVersion
#if __VERSION__ >= 450
#extension GL_EXT_nonuniform_qualifier : require
#endif
#include "lib/core/profile_fragment.glsl"

#if __VERSION__ >= 450
#include "lib/core/gamma.glsl"
// A batch is one slot and the window ramp.
layout(set = 1, binding = 0) uniform sampler2D guiTextures[];
layout(push_constant) uniform GuiParams
{
    uint guiSlot;
    float guiGamma;
    float guiContrast;
};
#else
osg_Sampler2D(diffuseMap, @diffuseMapUnit)
#endif

osg_Varying(vec2, diffuseMapUV)
osg_Varying(vec4, passColor)

void main()
{
#if __VERSION__ >= 450
    vec4 color = texture(guiTextures[guiSlot], diffuseMapUV) * passColor;
    osg_FragColor = vec4(applyGamma(color.rgb, guiGamma, guiContrast), color.a);
#else
    osg_FragColor = texture2D(diffuseMap, diffuseMapUV) * passColor;
#endif
}
