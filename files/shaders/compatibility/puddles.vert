#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

void main()
{
    // The triangle covers the screen; the instance only keys it.
    instanceWorld();
    gl_Position = vec4(osg_Vertex.xy, 0.0, 1.0);
}
