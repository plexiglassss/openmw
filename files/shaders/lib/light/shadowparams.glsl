#ifndef OPENMW_ONCE_SHADOW_PARAMS
#define OPENMW_ONCE_SHADOW_PARAMS
#include "lib/core/profile.glsl"
osg_ParamsBegin(ShadowParams, 0, 33)
osg_Param(mat4, shadowSpaceMatrices[3])
osg_Param(mat4, validRegionMatrices[3])
osg_Param(float, maximumShadowMapDistance)
osg_Param(float, shadowFadeStart)
#if __VERSION__ >= 450
osg_Param(int, localShadowCount)
osg_Param(float, localShadowFloor)
osg_Param(vec4, localShadowReach)
osg_Param(bool, localShadowBlockers)
osg_Param(bool, localShadowPeel)
// World units behind a blocker that end the sun's shadow.
osg_Param(float, sunBlockerMargin)
#if @localWorldShadows
osg_Param(int, localWorldCount)
#endif
// Colour cells: stride, first, row, water; zero stride writes none.
osg_Param(ivec4, albedoCells)
// Zero when no sun cascade holds a caster.
osg_Param(bool, sunCasters)
// World units a face overlay draws movers past their pose.
osg_Param(float, worldMoverPush)
#if @farShadows
osg_Param(mat4, farShadowSpace)
// Texel size, depth bias, drawn, the replaced map's share.
osg_Param(vec4, farShadowParams)
osg_Param(mat4, farShadowPrevious)
#endif
#endif
osg_ParamsEnd
#endif
