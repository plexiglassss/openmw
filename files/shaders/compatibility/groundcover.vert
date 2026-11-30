#version @glslVersion

#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif
#include "lib/core/profile_vertex.glsl"
#include "lib/core/scene.glsl"

@link "lib/core/instance.glsl" if @gpuInstanced
@link "compatibility/groundcover_instance.glsl" if !@gpuInstanced

#include "lib/core/vertex.h.glsl"

#define GROUNDCOVER

mat4 instanceWorld();
mat3 instanceNormal();
vec4 instanceTangent(vec4 tangent);

#if @diffuseMap
osg_Varying(vec2, diffuseMapUV)
#endif

#if @normalMap
osg_Varying(vec2, normalMapUV)
#endif

osg_Varying(float, euclideanDepth)
osg_Varying(float, linearDepth)

#if !@forcePPL
osg_VaryingCentroid(vec3, shadedLighting)
osg_VaryingCentroid(vec3, passLighting)
#include "lib/light/clamp.glsl"
#endif

osg_Varying(vec3, passNormal)
osg_Varying(vec3, passViewPos)
#if __VERSION__ >= 450
// Height above the tuft's root, for its shading.
osg_VaryingCentroid(float, grassRise)
#endif

#include "shadows_vertex.glsl"
#include "compatibility/normals.glsl"
#include "lib/view/depth.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#endif

osg_VaryingCentroid(vec4, passColor)

#include "lib/material/groundcoversway.glsl"

#if __VERSION__ >= 450
// A tuft's height, past which blockers shade grass.
const float GRASS_SHADE_REACH = 25.0;
#endif

#if __VERSION__ >= 450
// Prepass and main pass share it.
invariant gl_Position;
#endif

void main(void)
{
    mat4 instanceMatrix = instanceWorld();
    vec4 worldPos = instanceMatrix * osg_Vertex;
    vec3 position = instanceMatrix[3].xyz;
    Material material = getMaterial();
#if @gpuInstanced
    vec3 origin = osg_ViewMatrixInverse[3].xyz - osg_ModelViewMatrixInverse[3].xyz;
    worldPos.xy += groundcoverDisplacement(worldPos.xyz + origin, osg_Vertex.z);
    vec4 viewPos = modelToView(worldPos);
#else
    worldPos.xy += groundcoverDisplacement(worldPos.xyz, osg_Vertex.z);
    vec4 viewPos = osg_ViewMatrix * worldPos;
#endif
    passViewPos = viewPos.xyz;
#if __VERSION__ >= 450
    grassRise = osg_Vertex.z;
#endif
    osg_ClipVertex(viewPos);
    euclideanDepth = length(viewPos.xyz);

#if @gpuInstanced
    if (length(modelToView(vec4(position, 1.0))) > @groundcoverFadeEnd)
#else
    if (length(osg_ViewMatrix * vec4(position, 1.0)) > @groundcoverFadeEnd)
#endif
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
    else
        gl_Position = viewToClip(viewPos);
#if __VERSION__ >= 450
    // The far plane follows the view distance.
#if @gpuInstanced
    if (length(modelToView(vec4(position, 1.0))) > far)
#else
    if (length(osg_ViewMatrix * vec4(position, 1.0)) > far)
#endif
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
#endif

    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);

    passNormal = instanceNormal() * osg_Normal.xyz;
    normalToViewMatrix = osg_NormalMatrix;
#if @normalMap
    normalToViewMatrix *= generateTangentSpace(instanceTangent(osg_MultiTexCoord7), passNormal);
#endif

#if (!@forcePPL || @shadows_enabled)
    vec3 viewNormal = normalize(osg_NormalMatrix * passNormal);
#endif

#if @diffuseMap
    diffuseMapUV = mapUV(@diffuseMapIndex, @diffuseMapUV, osg_MultiTexCoord@diffuseMapUV);
#endif

#if @normalMap
    normalMapUV = mapUV(@normalMapIndex, @normalMapUV, osg_MultiTexCoord@normalMapUV);
#endif

#if @forcePPL
    passViewPos = viewPos.xyz;
#else
    float shininess = max(1e-4, material.shininess);
    vec3 viewDir = viewPos.xyz / euclideanDepth;

    vec3 sunDiffuse, sunAmbient, unusedSpecular1, pointDiffuse, pointAmbient, unusedSpecular2;
    directionalLighting(viewDir, viewNormal, shininess, sunDiffuse, sunAmbient, unusedSpecular1);
#if __VERSION__ >= 450 && (@skyLight || @skyVisibility)
    sunAmbient *= weatherAmbient(viewPos.xyz, viewNormal, false);
#endif
    pointLighting(clipToScreen(gl_Position), viewDir, viewPos.xyz, viewNormal, shininess, pointDiffuse, pointAmbient, unusedSpecular2);
#if __VERSION__ >= 450
    // Negative lights take ambient light only, keeping its hue.
    float left = ambientLeft(pointAmbient + sunAmbient);
    pointAmbient *= left;
    sunAmbient *= left;
#endif
    shadedLighting = pointDiffuse + pointAmbient + sunAmbient;
    passLighting = shadedLighting + sunDiffuse;
    clampLighting(shadedLighting);
    clampLighting(passLighting);
#endif

#if (@shadows_enabled)
#if __VERSION__ >= 450
#if @classicShadows
    setupShadowCoords(viewPos, viewNormal);
#else
    // Blockers within a tuft's height leave grass to its gradient.
    setupShadowCoords(viewPos + vec4(normalize(sun.position.xyz) * GRASS_SHADE_REACH, 0.0), viewNormal);
#endif
#else
    setupShadowCoords(viewPos, viewNormal);
#endif
#endif
}
