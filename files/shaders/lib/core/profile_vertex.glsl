#ifndef OPENMW_PROFILE_VERTEX_GLSL
#define OPENMW_PROFILE_VERTEX_GLSL
#include "lib/core/profile.glsl"
#include "lib/core/profile_varyings.glsl"
// clockwork profile begin
#if __VERSION__ < 450
#define osg_Vertex gl_Vertex
#define osg_Normal gl_Normal
#define osg_Color gl_Color
#define osg_MultiTexCoord0 gl_MultiTexCoord0
#define osg_MultiTexCoord1 gl_MultiTexCoord1
#define osg_MultiTexCoord2 gl_MultiTexCoord2
#define osg_MultiTexCoord3 gl_MultiTexCoord3
#define osg_MultiTexCoord4 gl_MultiTexCoord4
#define osg_MultiTexCoord5 gl_MultiTexCoord5
#define osg_MultiTexCoord6 gl_MultiTexCoord6
#define osg_MultiTexCoord7 gl_MultiTexCoord7
#define osg_ClipVertex(v) gl_ClipVertex = (v)
#define osg_Varying(type, name) varying type name;
#define osg_VaryingCentroid(type, name) centroid varying type name;
#if __VERSION__ < 300
#define osg_Attribute(loc, type, name) attribute type name;
#else
#define osg_Attribute(loc, type, name) in type name;
#endif
#define osg_VaryingFlat(type, name) flat out type name;
#else
// Skin 4, instance slot 6, material 7.
#ifndef OPENMW_PULL_VERTEX
layout(location = 0) in vec4 osg_Vertex;
layout(location = 1) in vec3 osg_Normal;
layout(location = 2) in vec4 osg_Color;
layout(location = 3) in vec4 osg_MultiTexCoord0;
layout(location = 5) in vec4 osg_MultiTexCoord1;
layout(location = 8) in vec4 osg_MultiTexCoord2;
layout(location = 9) in vec4 osg_MultiTexCoord3;
layout(location = 10) in vec4 osg_MultiTexCoord4;
layout(location = 11) in vec4 osg_MultiTexCoord5;
layout(location = 12) in vec4 osg_MultiTexCoord6;
layout(location = 13) in vec4 osg_MultiTexCoord7;
#endif
#define osg_ClipVertex(v) gl_ClipDistance[0] = dot(osg_ClipPlane, (v))
#define osg_Varying(type, name) layout(location = OSG_VARYING_ ## name) out type name;
#define osg_VaryingCentroid(type, name) layout(location = OSG_VARYING_ ## name) centroid out type name;
#define osg_Attribute(loc, type, name) layout(location = loc) in type name;
#define osg_VaryingFlat(type, name) layout(location = OSG_VARYING_ ## name) flat out type name;
#endif
// clockwork profile end
#endif
