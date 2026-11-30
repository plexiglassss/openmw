#version 450

// The debug pass pushes model to clip space.
layout(push_constant) uniform DebugDraw
{
    mat4 debugTransform;
};

layout(location = 0) in vec3 debugPosition;
layout(location = 2) in vec4 debugColour;

layout(location = 0) out vec4 passColor;

#if @debugShapes
// The drawer's shapes: a shape's colour bytes carry its normal.
layout(location = 3) in vec4 debugPlace;
layout(location = 4) in vec4 debugScale;
layout(location = 5) in vec4 debugTint;

layout(location = 1) out vec3 vertexNormal;
#endif

void main()
{
#if @debugShapes
    const bool normalAsColour = debugPlace.w != 0.0;
    gl_Position = debugTransform * vec4(debugPosition * debugScale.xyz + debugPlace.xyz, 1.0);
    vertexNormal = normalAsColour ? vec3(1.0) : debugColour.xyz;
    passColor = vec4(normalAsColour ? debugColour.xyz : debugTint.xyz, 1.0);
#else
    gl_Position = debugTransform * vec4(debugPosition, 1.0);
    passColor = debugColour;
#endif
    gl_PointSize = 1.0;
}
