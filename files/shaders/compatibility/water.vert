#version @glslVersion
#include "lib/core/profile_vertex.glsl"
#include "lib/core/scene.glsl"

#include "lib/core/vertex.h.glsl"
#include "lib/core/instance.h.glsl"

osg_Varying(vec4, position)
osg_Varying(float, linearDepth)

#include "shadows_vertex.glsl"
#include "lib/view/depth.glsl"

osg_ParamsBegin(WaterVertexParams, 2, 23)
osg_Param(vec3, nodePosition)
osg_ParamsEnd

osg_Varying(vec3, worldPos)
osg_Varying(vec2, rippleMapUV)
osg_Varying(vec3, passViewPos)

void main(void)
{
    vec4 vertex = instanceWorld() * osg_Vertex;
    vec3 vertexNormal = instanceNormal() * osg_Normal.xyz;
    gl_Position = modelToClip(vertex);

    position = vertex;

    worldPos = vertex.xyz + instanceWorldOffset(nodePosition);
    rippleMapUV = (worldPos.xy - playerPos.xy + (@rippleMapSize * @rippleMapWorldScale / 2.0)) / @rippleMapSize / @rippleMapWorldScale;

    vec4 viewPos = modelToView(vertex);
    passViewPos = viewPos.xyz;
    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);

    setupShadowCoords(viewPos, normalize(osg_NormalMatrix * vertexNormal));
}
