#version 330 compatibility
// Compatibility profile provides osg_ModelViewMatrix.

#extension GL_OVR_multiview : require
#extension GL_OVR_multiview2 : require
#include "lib/core/profile.glsl"

layout(num_views = @numViews) in;

#include "lib/core/vertex.h.glsl"

uniform mat4 projectionMatrixMultiView[@numViews];

vec4 modelToClip(vec4 pos)
{
    return viewToClip(modelToView(pos));
}

vec4 modelToView(vec4 pos)
{
    return osg_ModelViewMatrix * pos;
}

vec4 viewToClip(vec4 pos)
{
    return projectionMatrixMultiView[gl_ViewID_OVR] * pos;
}
