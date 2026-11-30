#version @glslVersion
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

osg_Sampler2D(imageIn, @imageInUnit)

#define MAX_POSITIONS 100
osg_ParamsBegin(RipplesBlobberParams, 2, 24)
osg_Param(vec3, positions[MAX_POSITIONS])
osg_Param(int, positionCount)
osg_Param(vec2, offset)
osg_ParamsEnd

#include "lib/water/ripples.glsl"

void main()
{
    vec2 uv = (gl_FragCoord.xy + offset) / @rippleMapSize;

    vec4 color = texture2D(imageIn, uv);
    float wavesizeMultiplier = getTemporalWaveSizeMultiplier(osg_SimulationTime);
    for (int i = 0; i < positionCount; ++i)
    {
        float wavesize = wavesizeMultiplier * positions[i].z;
        float displace = clamp(0.2 * abs(length((positions[i].xy + offset) - gl_FragCoord.xy) / wavesize - 1.0) + 0.8, 0.0, 1.0);
        color.rg = mix(vec2(-1.0), color.rg, displace);
    }

    osg_FragColor = color;
}
