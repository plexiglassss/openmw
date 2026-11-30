#version @glslVersion

#include "lib/core/instance.h.glsl"

mat4 instanceWorld()
{
    return mat4(1.0);
}

mat3 instanceNormal()
{
    return mat3(1.0);
}

vec4 instanceTangent(vec4 tangent)
{
    return tangent;
}

vec3 instanceWorldOffset(vec3 nodePosition)
{
    return nodePosition;
}

#if __VERSION__ >= 450
bool instanceActor()
{
    return false;
}

bool instanceMorphs()
{
    return false;
}

bool instanceEffect()
{
    return false;
}
#endif
