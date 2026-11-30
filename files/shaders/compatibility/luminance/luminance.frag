#version @glslVersion
#include "lib/core/profile_fragment.glsl"

#include "lib/luminance/constants.glsl"

osg_Varying(vec2, uv)
osg_Sampler2D(sceneTex, @sceneTexUnit)

void main()
{
    float lum = dot(texture2D(sceneTex, uv).rgb, vec3(0.2126, 0.7152, 0.0722));
    lum = max(lum, epsilon);

    osg_FragColor.r = clamp((log2(lum) - minLog) * invLogLumRange, 0.0, 1.0);
}
