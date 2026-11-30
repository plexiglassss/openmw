#ifndef OPENMW_SCENE_GLSL
#define OPENMW_SCENE_GLSL
#include "lib/core/profile.glsl"
osg_ParamsBegin(Scene, 0, 1)
osg_Param(vec2, screenRes)
osg_Param(vec3, gridSize)
osg_Param(float, near)
osg_Param(float, far)
osg_Param(mat4, projectionMatrix)
osg_Param(vec3, playerPos)
osg_Param(float, windSpeed)
osg_Param(float, skyBlendingStart)
osg_Param(float, waterHeight)
osg_Param(bool, waterEnabled)
osg_Param(bool, waterSurface)
osg_Param(bool, isReflection)
osg_Param(bool, useTreeAnim)
osg_Param(mat4, osg_ViewMatrix)
osg_Param(mat4, osg_ViewMatrixInverse)
osg_Param(float, osg_SimulationTime)
osg_Param(float, osg_DeltaFrameTime)
#if __VERSION__ >= 450
osg_Param(uint, terrainPairReady)
osg_Param(float, terrainFadeTime)
// The main camera's eye in every view.
osg_Param(vec3, lodEye)
osg_Param(uint, locationProfileFlags)
#endif
osg_ParamsEnd
#endif
