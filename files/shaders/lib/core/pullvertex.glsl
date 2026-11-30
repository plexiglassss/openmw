#ifndef OPENMW_PULL_VERTEX_GLSL
#define OPENMW_PULL_VERTEX_GLSL
#include "lib/core/waterside.glsl"

vec4 osg_Vertex;
vec3 osg_Normal;
vec4 osg_Color;
vec4 osg_MultiTexCoord0;
vec4 osg_MultiTexCoord1;
vec4 osg_MultiTexCoord2;
vec4 osg_MultiTexCoord3;
vec4 osg_MultiTexCoord4;
vec4 osg_MultiTexCoord5;
vec4 osg_MultiTexCoord6;
vec4 osg_MultiTexCoord7;
uint instanceSlot;
uint vertexMaterial;
uvec2 vertexSkin;

float pullFloat(uint word)
{
    return uintBitsToFloat(waterSideParams.vertices.values[word]);
}

vec4 pullUV(uint word)
{
    return vec4(pullFloat(word), pullFloat(word + 1u), 0.0, 1.0);
}

void pullVertex()
{
    uvec2 reference = waterSideParams.references.values[gl_VertexIndex];
    uint word = reference.x * 16u;
    instanceSlot = reference.y;
    osg_Vertex = vec4(pullFloat(word), pullFloat(word + 1u), pullFloat(word + 2u), 1.0);
    osg_Normal = vec3(pullFloat(word + 3u), pullFloat(word + 4u), pullFloat(word + 5u));
    osg_Color = unpackUnorm4x8(waterSideParams.vertices.values[word + 6u]);
    osg_MultiTexCoord0 = pullUV(word + 7u);
    // Only wide programs read these, from the next record.
    osg_MultiTexCoord1 = pullUV(word + 16u);
    osg_MultiTexCoord2 = pullUV(word + 18u);
    osg_MultiTexCoord3 = pullUV(word + 20u);
    osg_MultiTexCoord4 = pullUV(word + 22u);
    osg_MultiTexCoord5 = pullUV(word + 24u);
    osg_MultiTexCoord6 = pullUV(word + 26u);
    osg_MultiTexCoord7 = vec4(pullFloat(word + 9u), pullFloat(word + 10u),
        pullFloat(word + 11u), pullFloat(word + 12u));
    vertexMaterial = waterSideParams.vertices.values[word + 13u];
    vertexSkin = uvec2(waterSideParams.vertices.values[word + 14u], waterSideParams.vertices.values[word + 15u]);
}
#endif
