#version 450

layout(location = 0) in vec4 passColor;

#if @debugShapes
layout(location = 1) in vec3 vertexNormal;
#endif

layout(location = 0) out vec4 debugColour;

void main()
{
#if @debugShapes
    // The classic debug program's light.
    const vec3 lightDir = normalize(vec3(-1.0, -0.5, -2.0));
    const float lightAttenuation = dot(-lightDir, vertexNormal) * 0.5 + 0.5;
    debugColour = vec4(passColor.xyz * lightAttenuation, 1.0);
#else
    debugColour = passColor;
#endif
}
