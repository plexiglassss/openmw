#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial
#include "lib/core/profile_vertex.glsl"

osg_Varying(vec2, diffuseMapUV)
osg_Varying(float, alphaPassthrough)

#if __VERSION__ < 450
uniform float alpha;
#endif

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"
#include "lib/material/vertexcolors.glsl"

void main()
{
    Material material = getMaterial();
    vec4 vertex = instanceWorld() * osg_Vertex;
    gl_Position = modelToClip(vertex);

    vec4 viewPos = modelToView(vertex);
    osg_ClipVertex(viewPos);

    if (material.vertexColorMode == ColorMode_AmbientAndDiffuse)
        alphaPassthrough = osg_Color.a;
    else
        alphaPassthrough = material.diffuse.a;

#if __VERSION__ < 450
    alphaPassthrough *= alpha;
#endif

    diffuseMapUV = mapUV(@diffuseMapIndex, 0, osg_MultiTexCoord0);
}

#else

varying vec2 diffuseMapUV;
varying float alphaPassthrough;

uniform mat4 texMat0;
uniform float alpha;

#include "lib/core/vertex.h.glsl"
#include "lib/core/skinning.glsl"
#include "lib/material/vertexcolors.glsl"

void main()
{
    Material material = getMaterial();
    vec4 modelPosition = openmwRigMatrix() * gl_Vertex;

    gl_Position = modelToClip(modelPosition);

    vec4 viewPos = modelToView(modelPosition);
    gl_ClipVertex = viewPos;

    if (material.vertexColorMode == ColorMode_AmbientAndDiffuse)
        alphaPassthrough = gl_Color.a;
    else
        alphaPassthrough = material.diffuse.a;

    alphaPassthrough *= alpha;

    diffuseMapUV = (texMat0 * gl_MultiTexCoord0).xy;
}

#endif
