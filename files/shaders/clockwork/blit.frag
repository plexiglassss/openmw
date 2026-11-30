#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 1, binding = 0) uniform sampler2D blitImages[];

layout(push_constant) uniform BlitParams
{
    vec4 blitSource;
    vec4 blitMask;
    uint blitImage;
    uint blitMaskImage;
    uint blitMasked;
};

layout(location = 0) in vec2 passSource;
layout(location = 1) in vec2 passMask;

layout(location = 0) out vec4 blitColour;

void main()
{
    vec4 colour = texture(blitImages[blitImage], passSource);
    // The mask scales the alpha, as globalmap.frag does.
    if (blitMasked != 0u)
        colour.a *= texture(blitImages[blitMaskImage], passMask).a;
    blitColour = colour;
}
