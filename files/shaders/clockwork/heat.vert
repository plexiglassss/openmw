#version 450

// heat.frag's block.
layout(push_constant) uniform HeatParams
{
    mat4 clipToWorld;
    vec4 rect;
    vec4 boxLow;
    vec4 boxHigh;
    vec4 eye;
};

layout(location = 0) out vec2 passClip;

void main()
{
    const int corners[6] = int[6](0, 1, 2, 2, 1, 3);
    const int corner = corners[gl_VertexIndex];
    const vec2 along = vec2(corner & 1, corner >> 1);
    // The box's screen rectangle in device coordinates.
    passClip = mix(rect.xy, rect.zw, along);
    gl_Position = vec4(passClip, 0.0, 1.0);
}
