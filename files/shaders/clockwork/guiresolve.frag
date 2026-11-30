#version 450

#include "lib/core/profile_fragment.glsl"
#include "lib/core/passinputs.glsl"

osg_Sampler2DMS(guiSamples, OSG_PASS_LAST_SHADER)

void main()
{
    const ivec2 at = ivec2(gl_FragCoord.xy);
    const int count = textureSamples(guiSamples);
    vec3 color = vec3(0.0);
    for (int sampleIndex = 0; sampleIndex < count; ++sampleIndex)
        color += texelFetch(guiSamples, at, sampleIndex).rgb;
    color /= float(count);
#if @guiLinearResolve
    color = mix(1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055,
        12.92 * color, lessThanEqual(color, vec3(0.0031308)));
#endif
    osg_FragColor = vec4(color, 1.0);
}
