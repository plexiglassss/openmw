#version 450

// The rectangle's corners carry the two textures' coordinates.
layout(push_constant) uniform BlitParams
{
    vec4 blitSource;
    vec4 blitMask;
    uint blitImage;
    uint blitMaskImage;
    uint blitMasked;
};

layout(location = 0) out vec2 passSource;
layout(location = 1) out vec2 passMask;

void main()
{
    const int corners[6] = int[6](0, 1, 2, 2, 1, 3);
    const int corner = corners[gl_VertexIndex];
    const vec2 along = vec2(corner & 1, corner >> 1);
    passSource = mix(blitSource.xy, blitSource.zw, along);
    passMask = mix(blitMask.xy, blitMask.zw, along);
    // The viewport is the destination rectangle.
    gl_Position = vec4(along * 2.0 - 1.0, 0.0, 1.0);
}
