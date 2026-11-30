#ifndef OPENMW_ONCE_FOGBLOCK
#define OPENMW_ONCE_FOGBLOCK
#include "lib/core/profile.glsl"

// The block of compatibility/fog.glsl.
struct Fog
{
    vec4 color;
    vec4 underwaterColor;
    vec4 aerial;
    float start;
    float underwaterStart;
    float end;
    float underwaterEnd;
    float depth;
    float visibility;
    // Height falloff, wisp amplitude, sky light, storm share.
    vec4 gloom;
    // Each wisp band's offset in tiles, then its inverse tile.
    vec4 drift[3];
    // Wind direction; z stretches storm sheets across it.
    vec4 wind;
    // The sky's sun in the world, then its storm disc.
    vec4 stormSun;
};

osg_ParamsBegin(FogParams, 2, 22)
osg_Param(Fog, fog)
osg_ParamsEnd
#endif
