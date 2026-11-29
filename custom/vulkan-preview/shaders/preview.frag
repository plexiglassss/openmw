// SPDX-License-Identifier: GPL-3.0-or-later
#version 450
layout(set = 0, binding = 0) uniform sampler2D baseTexture;
layout(location = 0) in vec4 vertexColor;
layout(location = 1) in vec2 textureUV;
layout(location = 0) out vec4 outColor;
void main()
{
    // Deliberately an unlit, opaque asset preview, not OpenMW lighting parity.
    outColor = vec4(texture(baseTexture, textureUV).rgb * vertexColor.rgb, 1.0);
}
