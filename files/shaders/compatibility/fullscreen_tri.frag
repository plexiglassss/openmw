#version @glslVersion
#include "lib/core/profile_fragment.glsl"

osg_Varying(vec2, uv)

#include "lib/core/fragment.h.glsl"

void main()
{
    osg_FragColor = samplerLastShader(uv);
}