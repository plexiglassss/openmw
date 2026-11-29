// SPDX-License-Identifier: GPL-3.0-or-later
#version 450
layout(push_constant) uniform Matrices
{
    mat4 projection;
    mat4 modelView;
} matrices;
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 2) in vec2 uv;
layout(location = 0) out vec4 vertexColor;
layout(location = 1) out vec2 textureUV;
void main()
{
    gl_Position = matrices.projection * matrices.modelView * vec4(position, 1.0);
    vertexColor = color;
    textureUV = uv;
}
