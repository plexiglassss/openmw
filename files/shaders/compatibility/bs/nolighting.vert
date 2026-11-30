#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_vertex.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

osg_Varying(vec3, passNormal)
osg_Varying(vec3, passViewPos)
osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)
osg_Varying(float, passFalloff)

osg_VaryingCentroid(vec4, passColor)

osg_ParamsBegin(BsNolightingVertexParams, 2, 23)
osg_Param(bool, useFalloff)
osg_Param(vec4, falloffParams)
osg_ParamsEnd

#include "lib/view/depth.glsl"
#include "lib/material/vertexcolors.glsl"

#include "compatibility/shadows_vertex.glsl"

#if __VERSION__ >= 450
// The depth prepass needs the position alone.
invariant gl_Position;
#if @waterSide
#include "lib/core/waterside.glsl"
#endif
#endif

void main(void)
{
    vec4 vertex = instanceWorld() * osg_Vertex;
    gl_Position = modelToClip(vertex);

    vec4 viewPos = modelToView(vertex);
    osg_ClipVertex(viewPos);
#if __VERSION__ >= 450
#if @waterSide
    // A sorted blend rasterizes only its water side.
    gl_ClipDistance[1] = waterSideClip(viewPos.xyz, WATER_SIDE_MARGIN);
#endif
#if @depthOnly && !@depthAlpha
    // The prepass derives the slot surface from it.
    passViewPos = viewPos.xyz;
    return;
#endif
#endif
    euclideanDepth = length(viewPos.xyz);
    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);

#if @diffuseMap
    diffuseMapUV = mapUV(@diffuseMapIndex, @diffuseMapUV, osg_MultiTexCoord@diffuseMapUV);
#endif

    passColor = osg_Color;
    passViewPos = viewPos.xyz;
    passNormal = instanceNormal() * osg_Normal.xyz;

    if (useFalloff)
    {
        vec3 viewNormal = osg_NormalMatrix * normalize(passNormal);
        vec3 viewDir = normalize(viewPos.xyz);
        float viewAngle = abs(dot(viewNormal, viewDir));
        passFalloff = smoothstep(falloffParams.x, falloffParams.y, viewAngle);

        float startOpacity = min(falloffParams.z, 1.0);
        float stopOpacity = max(falloffParams.w, 0.0);

        passFalloff = mix(startOpacity, stopOpacity, passFalloff);
    }
    else
    {
        passFalloff = 1.0;
    }

#if @shadows_enabled
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
    setupShadowCoords(viewPos, viewNormal);
#endif
}
