#ifndef LIB_LIGHT_GIALBEDO
#define LIB_LIGHT_GIALBEDO

// Casters leave surface colours where bounce samples read.
const uint sAlbedoSunSide = 512u;
const uint sAlbedoSunHalf = sAlbedoSunSide * sAlbedoSunSide;
const uint sAlbedoFaceSide = 32u;
const uint sAlbedoFaceCells = sAlbedoFaceSide * sAlbedoFaceSide;
// Two GI sun map halves, then a block per face.
const uint sAlbedoFaces = 2u * sAlbedoSunHalf;
// Atlas faces with cells; cached faces follow them.
const uint sAlbedoFaceSlots = 512u;
// No surface reached a cleared cell.
const uint sAlbedoEmpty = 0xffffffffu;
// Bounced light takes half the surface's hue: a tint.
const float sAlbedoHue = 0.5;
// fog.glsl's water colour at full scale: cells keep hue.
const vec3 sAlbedoWater = vec3(0.090195, 0.115685, 0.12745) / 0.12745;

/// Depth above colour, so the nearer surface wins.
uint albedoPack(float depth, vec3 colour)
{
    uvec3 bits = uvec3(clamp(colour, 0.0, 1.0) * vec3(31.0, 63.0, 31.0) + 0.5);
    uint near = uint(clamp(depth, 0.0, 1.0) * 65534.0);
    return (near << 16u) | (bits.r << 11u) | (bits.g << 5u) | bits.b;
}

/// A cell's hue scaled to mean one; white when empty.
vec3 albedoHue(uint cell)
{
    if (cell == sAlbedoEmpty)
        return vec3(1.0);
    vec3 colour = vec3((cell >> 11u) & 31u, (cell >> 5u) & 63u, cell & 31u) / vec3(31.0, 63.0, 31.0);
    float mean = (colour.r + colour.g + colour.b) / 3.0;
    // Black keeps the light's own colour.
    return mean > 1.0 / 64.0 ? mix(vec3(1.0), colour / mean, sAlbedoHue) : vec3(1.0);
}

#endif
