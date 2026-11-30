#version @glslVersion
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

#include "lib/luminance/constants.glsl"

osg_Varying(vec2, uv)
osg_Sampler2D(luminanceSceneTex, @luminanceSceneTexUnit)
osg_Sampler2D(prevLuminanceSceneTex, @prevLuminanceSceneTexUnit)

void main()
{
    float prevLum = texture2D(prevLuminanceSceneTex, vec2(0.5, 0.5)).r;
    float currLum = texture2D(luminanceSceneTex, vec2(0.5, 0.5)).r;

    float avgLum = exp2((currLum * logLumRange) + minLog);
    osg_FragColor.r = prevLum + (avgLum - prevLum) * (1.0 - exp(-osg_DeltaFrameTime * hdrExposureTime));
}
