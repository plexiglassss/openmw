#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"

void main(void)
{
    gl_Position = modelToClip(osg_Vertex);
    osg_ClipVertex(modelToView(osg_Vertex));
}