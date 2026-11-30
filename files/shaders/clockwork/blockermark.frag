#version 450

// Every entry holds this cascade's casters.
layout(set = 0, binding = 37) uniform sampler2D sunCascadeDepth[3];

// Only texels without a caster take this depth.
void main()
{
    if (texelFetch(sunCascadeDepth[0], ivec2(gl_FragCoord.xy), 0).r < 1.0)
        discard;
}
