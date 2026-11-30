#version @glslVersion
#include "lib/core/profile_vertex.glsl"

#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial
#include "lib/core/profile_vertex.glsl"
#include "lib/core/scene.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"
#include "lib/material/colormodes.glsl"
#if __VERSION__ >= 450
#include "lib/light/shadowparams.glsl"
#include "lib/core/terrainmorph.glsl"
#endif
#if @groundcoverCaster
#include "lib/material/groundcoversway.glsl"
#endif

osg_Varying(vec2, diffuseMapUV)

osg_Varying(float, alphaPassthrough)
#if __VERSION__ >= 450 && @casterColour
// The colour the surface's texture multiplies.
osg_Varying(vec4, passColor)
// Map depth of the water above, on the light's ray.
osg_Varying(float, waterDepth)
#endif

osg_ParamsBegin(ShadowcastingVertexParams, 2, 23)
osg_ParamInit(bool, useDiffuseMapForShadowAlpha, true)
osg_ParamInit(bool, alphaTestShadows, true)
osg_Param(float, alpha)
osg_Param(float, actorFade)
osg_Param(float, effectFade)
osg_ParamsEnd

void main(void)
{
    Material material = getMaterial();
    mat4 world = instanceWorld();
    vec4 vertex = world * osg_Vertex;
#if __VERSION__ >= 450
    // Terrain casts from the surface the views draw.
    if (instanceMorphs())
        vertex = world * terrainMorphVertex(terrainMorph(world));
#endif
#if @groundcoverCaster
    // Grass casts from where the wind bends it.
#if @gpuInstanced
    vec3 origin = osg_ViewMatrixInverse[3].xyz - osg_ModelViewMatrixInverse[3].xyz;
    vertex.xy += groundcoverDisplacement(vertex.xyz + origin, osg_Vertex.z);
#else
    vertex.xy += groundcoverDisplacement(vertex.xyz, osg_Vertex.z);
#endif
#endif
    gl_Position = osg_ModelViewProjectionMatrix * vertex;
#if __VERSION__ >= 450
    // Indoors the sun's actors cast and the world only blocks.
    bool actor = instanceActor();
#if @cascadeBlocker
    if (actor)
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
#else
    if (sunBlockerMargin > 0.0 && !actor)
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
#endif
    // Overlay movers sit past their pose; stale copies spare them.
    if (worldMoverPush > 0.0)
    {
        vec4 fromLight = osg_ModelViewMatrix * vertex;
        fromLight.xyz *= 1.0 + worldMoverPush / max(length(fromLight.xyz), 1.0);
        gl_Position = osg_ProjectionMatrix * fromLight;
    }
#endif

    vec4 viewPos = (osg_ModelViewMatrix * vertex);
    osg_ClipVertex(viewPos);

    if (useDiffuseMapForShadowAlpha)
        diffuseMapUV = mapUV(@diffuseMapIndex, 0, osg_MultiTexCoord0);
    else
        diffuseMapUV = vec2(0.0); // Avoid undefined behaviour if running on hardware predating the concept of dynamically uniform expressions
    if (material.vertexColorMode == ColorMode_AmbientAndDiffuse)
        alphaPassthrough = useTreeAnim ? 1.0 : osg_Color.a;
    else
        // This is uniform, so if it's too low, we might be able to put the position/clip vertex outside the view frustum and skip the fragment shader and rasteriser
        alphaPassthrough = material.diffuse.a;

#if __VERSION__ >= 450 && @casterColour
    // Bounced light reads the surface's colour.
    diffuseMapUV = mapUV(@diffuseMapIndex, 0, osg_MultiTexCoord0);
    bool tinted = material.vertexColorMode == ColorMode_AmbientAndDiffuse
        || material.vertexColorMode == ColorMode_Diffuse;
    passColor = vec4(tinted ? osg_Color.rgb : material.diffuse.rgb, 1.0);
    // Beyond every depth: no water in front.
    waterDepth = 2.0;
    // The light looks down view z, so slide along it.
    float rise = osg_ViewMatrixInverse[2].z;
    if (albedoCells.w != 0 && abs(rise) > 1e-4)
    {
        float below = waterHeight - (osg_ViewMatrixInverse * viewPos).z;
        vec4 water = osg_ProjectionMatrix * (viewPos + vec4(0.0, 0.0, below / rise, 0.0));
        waterDepth = water.z / water.w;
    }
#endif

#if @gpuMaterial
    vec2 transparency = getMaterialTransparency();
    alphaPassthrough *= transparency.y * transparency.x;
#else
    alphaPassthrough *= actorFade * alpha * (1.0 - effectFade);
#endif
}

#else

#include "lib/core/vertex.h.glsl"
#include "lib/core/skinning.glsl"
#include "lib/material/colormodes.glsl"

varying vec2 diffuseMapUV;

varying float alphaPassthrough;

uniform bool useTreeAnim;
uniform bool useDiffuseMapForShadowAlpha = true;
uniform bool alphaTestShadows = true;
uniform float alpha;
uniform float actorFade;
uniform mat4 texMat0;

void main(void)
{
    Material material = getMaterial();
    vec4 modelPosition = openmwRigMatrix() * gl_Vertex;

    gl_Position = gl_ModelViewProjectionMatrix * modelPosition;

    vec4 viewPos = (gl_ModelViewMatrix * modelPosition);
    gl_ClipVertex = viewPos;

    if (useDiffuseMapForShadowAlpha)
        diffuseMapUV = (texMat0 * gl_MultiTexCoord0).xy;
    else
        diffuseMapUV = vec2(0.0); // Avoid undefined behaviour if running on hardware predating the concept of dynamically uniform expressions
    if (material.vertexColorMode == ColorMode_AmbientAndDiffuse)
        alphaPassthrough = useTreeAnim ? 1.0 : gl_Color.a;
    else
        // This is uniform, so if it's too low, we might be able to put the position/clip vertex outside the view frustum and skip the fragment shader and rasteriser
        alphaPassthrough = material.diffuse.a;

    alphaPassthrough *= actorFade * alpha;
}

#endif
