#ifndef OPENMW_PROFILE_FRAGMENT_GLSL
#define OPENMW_PROFILE_FRAGMENT_GLSL
#include "lib/core/profile.glsl"
#include "lib/core/profile_varyings.glsl"
// clockwork profile begin
#if __VERSION__ < 450
#define osg_FragColor gl_FragData[0]
#define osg_FragNormal gl_FragData[1]
#define osg_Varying(type, name) varying type name;
#define osg_VaryingCentroid(type, name) centroid varying type name;
#define osg_VaryingFlat(type, name) flat in type name;
#else
#ifdef OPENMW_NO_COLOR_OUTPUT
vec4 osg_FragColor;
#else
layout(location = 0) out vec4 osg_FragColor;
#endif
#if !@disableNormals
#ifdef OPENMW_NO_COLOR_OUTPUT
vec4 osg_FragNormal;
#else
layout(location = 1) out vec4 osg_FragNormal;
#endif
#endif
#define osg_Varying(type, name) layout(location = OSG_VARYING_ ## name) in type name;
#define osg_VaryingCentroid(type, name) layout(location = OSG_VARYING_ ## name) centroid in type name;
#define osg_VaryingFlat(type, name) layout(location = OSG_VARYING_ ## name) flat in type name;
#define texture2D texture
#define texture2DProj textureProj
#define texture2DLod textureLod
#define texture2DArray texture
#define textureCube texture
#define shadow2D(s, c) vec4(texture(s, c))
#define shadow2DProj(s, c) vec4(textureProj(s, c))
#endif
// clockwork profile end
#endif
