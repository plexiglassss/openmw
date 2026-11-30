#ifndef OPENMW_PROFILE_GLSL
#define OPENMW_PROFILE_GLSL
// clockwork profile begin
#if __VERSION__ < 450
#define osg_ModelViewMatrix gl_ModelViewMatrix
#define osg_ProjectionMatrix gl_ProjectionMatrix
#define osg_ModelViewProjectionMatrix gl_ModelViewProjectionMatrix
#define osg_ModelViewMatrixInverse gl_ModelViewMatrixInverse
#define osg_NormalMatrix gl_NormalMatrix
#define osg_ParamsBegin(name, s, b)
#define osg_Param(type, name) uniform type name;
#define osg_ParamInit(type, name, value) uniform type name = value;
#define osg_ParamsEnd
#define osg_Sampler2D(name, unit) uniform sampler2D name;
#define osg_Sampler2DShadow(name, unit) uniform sampler2DShadow name;
#define osg_Sampler2DArray(name, unit) uniform sampler2DArray name;
#define osg_Sampler2DMS(name, unit) uniform sampler2DMS name;
#else
layout(set = 0, binding = 0) uniform ViewParams
{
    mat4 osg_ModelViewMatrix;
    mat4 osg_ProjectionMatrix;
    mat4 osg_ModelViewProjectionMatrix;
    mat4 osg_ModelViewMatrixInverse;
    mat3 osg_NormalMatrix;
    vec4 osg_ClipPlane;
};
#define osg_ParamsBegin(name, s, b) layout(set = s, binding = b) uniform name {
#define osg_Param(type, name) type name;
#define osg_ParamInit(type, name, value) type name;
#define osg_ParamsEnd };
#define osg_Sampler2D(name, unit) layout(set = 2, binding = unit) uniform sampler2D name;
#define osg_Sampler2DShadow(name, unit) layout(set = 2, binding = unit) uniform sampler2DShadow name;
#define osg_Sampler2DArray(name, unit) layout(set = 2, binding = unit) uniform sampler2DArray name;
#define osg_Sampler2DMS(name, unit) layout(set = 2, binding = unit) uniform sampler2DMS name;
#endif
// clockwork profile end
#endif
