#include "lib/core/profile.glsl"
#include "lib/light/struct.glsl"

osg_ParamsBegin(LightListParams, 2, 19)
osg_Param(mat4, LightBuffer[@maxLights])
osg_Param(int, PointLightCount)
osg_ParamsEnd
#define LightAt(index) LightBuffer[index]
#include "lib/light/bindings-point.glsl"
