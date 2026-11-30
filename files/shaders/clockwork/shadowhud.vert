#version 450

// The HUD's square, or the frustum through a map.
layout(push_constant) uniform ShadowHud
{
    mat4 hudTransform;
    uint hudMap;
};

layout(location = 0) in vec3 debugPosition;
layout(location = 2) in vec4 debugColour;

layout(location = 0) out vec2 hudUv;
layout(location = 1) out float hudDepth;

void main()
{
    vec4 clip = hudTransform * vec4(debugPosition, 1.0);
    // The classic frustum program colours GL depth.
    hudDepth = clip.z / clip.w;
    hudUv = debugColour.xy;
    gl_Position = vec4(clip.xy, 0.5 * (clip.z + clip.w), clip.w);
}
