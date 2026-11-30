#ifndef LIB_PARTICLE_STATE
#define LIB_PARTICLE_STATE

// One simulated particle in the state buffer.
struct ParticleState
{
    vec4 positionAge;
    vec4 velocityLife;
    vec4 angleAlive;
    vec4 angularVelocity;
    vec4 previousPosition;
    vec4 previousAngle;
    vec4 sizeAlpha;
    vec4 colorStart;
    vec4 colorEnd;
    vec4 color;
    vec4 current;
    vec4 tiles;
    vec4 texCoords;
};

#endif
