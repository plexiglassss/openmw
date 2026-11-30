#version @glslVersion
#include "lib/core/profile_fragment.glsl"

osg_ParamsBegin(OutlineParams, 2, 24)
osg_Param(vec4, color)
osg_ParamsEnd

void main()
{
    osg_FragColor = color;
}