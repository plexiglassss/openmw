#ifndef LIB_CORE_TERRAINMORPH
#define LIB_CORE_TERRAINMORPH

// Unit seven holds the coarser level's height and normal.
float terrainMorph(mat4 world)
{
    vec4 morph = osg_MultiTexCoord7;
    if (morph.y <= 0.0)
        return 0.0;
    float start = morph.y * 0.7;
    // Ground distance, as the quad tree picks levels.
    float reach = distance(lodEye.xy, (world * osg_Vertex).xy);
    return clamp((reach - start) / (morph.y - start), 0.0, 1.0);
}

vec4 terrainMorphVertex(float blend)
{
    return vec4(osg_Vertex.xy, mix(osg_Vertex.z, osg_MultiTexCoord7.x, blend), 1.0);
}

#endif
