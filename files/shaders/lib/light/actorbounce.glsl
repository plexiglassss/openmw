#ifndef LIB_LIGHT_ACTORBOUNCE
#define LIB_LIGHT_ACTORBOUNCE

#ifdef ACTOR_BOUNCE_WRITE
layout(std430, set = 0, binding = 62) buffer ActorBounce
#else
layout(std430, set = 0, binding = 62) readonly buffer ActorBounce
#endif
{
    uvec4 actorBounce[];
};

uint actorBounceTexel(uint receiver, ivec2 coord, bool emission)
{
    uvec4 box = actorBounce[receiver * 2u];
    uvec2 local = uvec2(coord) - box.xy;
    return actorBounce[receiver * 2u + 1u].x + local.y * box.z + local.x
        + (emission ? box.z * box.w : 0u);
}

#endif
