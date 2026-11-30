#version 450

// The post chain's bindings for the scene inputs.
layout(set = 0, binding = 3) uniform sampler2D sceneColour;
layout(set = 0, binding = 5) uniform sampler2D sceneDepth;
layout(set = 0, binding = 6) uniform sampler2D sceneNormals;

#if @firstPersonDepth == 1
layout(set = 0, binding = 4) uniform sampler2D firstPersonDepth;
#elif @firstPersonDepth == 2
layout(set = 0, binding = 4) uniform sampler2DMS firstPersonDepth;
#endif

#if @toneMap
#include "lib/core/tonemap.glsl"

// Half size, rows from the top as the scene.
layout(set = 0, binding = 7) uniform sampler2D bloom;
#endif

layout(location = 0) out vec4 colour;
#if @postNormals
layout(location = 1) out vec4 normals;
#endif

void main()
{
    // The chain stores rows from the bottom, as OpenGL does.
    ivec2 texel = ivec2(gl_FragCoord.xy);
    texel.y = textureSize(sceneColour, 0).y - 1 - texel.y;
    colour = texelFetch(sceneColour, texel, 0);
#if @toneMap
    const vec2 size = vec2(textureSize(sceneColour, 0));
    const vec3 glow = textureLod(bloom, vec2(gl_FragCoord.x, size.y - gl_FragCoord.y) / size, 0.0).rgb;
    colour.rgb = toneMapBloomed(colour.rgb, glow);
#endif
#if @postDepth
    float depth = texelFetch(sceneDepth, texel, 0).r;
#if @firstPersonDepth
    float handDepth = 0.0;
#if @firstPersonDepth == 1
    handDepth = texelFetch(firstPersonDepth, texel, 0).r;
#else
    // Any covered sample keeps sky effects off the hand.
    for (int sampleIndex = 0; sampleIndex < textureSamples(firstPersonDepth); ++sampleIndex)
        handDepth = max(handDepth, texelFetch(firstPersonDepth, texel, sampleIndex).r);
#endif
    if (handDepth > 0.0)
        depth = handDepth;
#endif
    gl_FragDepth = depth;
#endif
#if @postNormals
    normals = texelFetch(sceneNormals, texel, 0);
#endif
}
