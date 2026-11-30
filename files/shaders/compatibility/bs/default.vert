#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_vertex.glsl"
#if @fallbackNormalMap
osg_Varying(vec2, fallbackNormalMapUV)
#endif
#if @fallbackSpecularMap
osg_Varying(vec2, fallbackSpecularMapUV)
#endif


#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

#if @emissiveMap
osg_Varying(vec2, emissiveMapUV)
#endif

#if @normalMap
osg_Varying(vec2, normalMapUV)
osg_Varying(vec4, passTangent)
#endif

osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)

osg_Varying(vec3, passViewPos)
osg_Varying(vec3, passNormal)

#include "lib/view/depth.glsl"
#include "lib/material/vertexcolors.glsl"

#include "compatibility/shadows_vertex.glsl"
#include "compatibility/normals.glsl"

osg_VaryingCentroid(vec4, passColor)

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
    passColor = osg_Color;
    passViewPos = viewPos.xyz;
    passNormal = instanceNormal() * osg_Normal.xyz;
    normalToViewMatrix = osg_NormalMatrix;

#if @normalMap
    passTangent = instanceTangent(osg_MultiTexCoord7);
    normalToViewMatrix *= generateTangentSpace(passTangent, passNormal);
#endif

#if @diffuseMap
    diffuseMapUV = mapUV(@diffuseMapIndex, @diffuseMapUV, osg_MultiTexCoord@diffuseMapUV);
#endif

#if @emissiveMap
    emissiveMapUV = mapUV(@emissiveMapIndex, @emissiveMapUV, osg_MultiTexCoord@emissiveMapUV);
#endif

#if @normalMap
    normalMapUV = mapUV(@normalMapIndex, @normalMapUV, osg_MultiTexCoord@normalMapUV);
#endif


#if @fallbackNormalMap
    fallbackNormalMapUV = mapUV(@fallbackNormalMapIndex, @fallbackNormalMapUV, osg_MultiTexCoord@fallbackNormalMapUV);
#endif
#if @fallbackSpecularMap
    fallbackSpecularMapUV = mapUV(@fallbackSpecularMapIndex, @fallbackSpecularMapUV, osg_MultiTexCoord@fallbackSpecularMapUV);
#endif

#if @shadows_enabled
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
    setupShadowCoords(viewPos, viewNormal);
#endif
}

#else

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#include "lib/light/objectlighting.glsl"
#include "lib/core/vertex.h.glsl"

#if @diffuseMap
varying vec2 diffuseMapUV;
uniform mat4 texMat@diffuseMapUV;
#endif

#if @fallbackNormalMap
varying vec2 fallbackNormalMapUV;
#if (!@diffuseMap || @diffuseMapUV != @fallbackNormalMapUV) && (!@emissiveMap || @emissiveMapUV != @fallbackNormalMapUV) && (!@normalMap || @normalMapUV != @fallbackNormalMapUV)
uniform mat4 texMat@fallbackNormalMapUV;
#endif
#endif
#if @fallbackTangent
attribute vec4 fallbackTangent;
#endif

#if @emissiveMap
varying vec2 emissiveMapUV;
uniform mat4 texMat@emissiveMapUV;
#endif

#if @normalMap
varying vec2 normalMapUV;
uniform mat4 texMat@normalMapUV;
varying vec4 passTangent;
#endif

varying float euclideanDepth;
varying float linearDepth;

varying vec3 passViewPos;
varying vec3 passNormal;

#include "lib/view/depth.glsl"
#include "lib/material/vertexcolors.glsl"

#include "compatibility/shadows_vertex.glsl"
#include "compatibility/normals.glsl"

centroid varying vec4 passColor;

void main(void)
{
    gl_Position = modelToClip(gl_Vertex);

    vec4 viewPos = modelToView(gl_Vertex);
    gl_ClipVertex = viewPos;
    euclideanDepth = length(viewPos.xyz);
    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);
    passColor = gl_Color;
    passViewPos = viewPos.xyz;
    passNormal = gl_Normal.xyz;
    normalToViewMatrix = gl_NormalMatrix;

#if @normalMap || @fallbackNormalMap
    vec4 tangent = gl_MultiTexCoord7.xyzw;
#if @fallbackTangent
    if (useFallbackNormalMap())
        tangent = fallbackTangent;
#endif
    normalToViewMatrix *= generateTangentSpace(tangent, passNormal);
#endif

#if @diffuseMap
    diffuseMapUV = (texMat@diffuseMapUV * gl_MultiTexCoord@diffuseMapUV).xy;
#endif

#if @emissiveMap
    emissiveMapUV = (texMat@emissiveMapUV * gl_MultiTexCoord@emissiveMapUV).xy;
#endif

#if @normalMap
    normalMapUV = (texMat@normalMapUV * gl_MultiTexCoord@normalMapUV).xy;
#endif
#if @fallbackNormalMap
    fallbackNormalMapUV = (texMat@fallbackNormalMapUV * gl_MultiTexCoord@fallbackNormalMapUV).xy;
#endif


#if @shadows_enabled
    vec3 viewNormal = normalize(gl_NormalMatrix * passNormal);
    setupShadowCoords(viewPos, viewNormal);
#endif
}

#endif
