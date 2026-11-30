#ifndef LIB_LIGHT_VOXELGRID
#define LIB_LIGHT_VOXELGRID

#include "lib/core/scene.glsl"

// Voxels per side, and their size in world units.
const int sVoxelSide = 96;
const float sVoxelSize = 32.0;
// Words per voxel: light red, green, blue, the summed lit normal,
// then where its surface lies, weighted by the light.
const uint sVoxelWords = 9u;
// Fixed point of the light, normal and place words.
const float sVoxelLightScale = 16.0;
const float sVoxelNormalScale = 256.0;
const float sVoxelPlaceScale = 64.0;
// The far level's voxels span four near ones.
const float sVoxelFarScale = 4.0;
// Occupancy words of both levels; point glow bits follow.
const uint sVoxelGlowBits = 2u * uint(sVoxelSide * sVoxelSide * sVoxelSide) / 32u;
// Particle RGB follows both levels of surface records.
const uint sVoxelGlowWords = 2u * uint(sVoxelSide * sVoxelSide * sVoxelSide) * sVoxelWords;
// Glow bits per brick of four voxels a side follow.
const int sGlowBrickSide = sVoxelSide / 4;
const uint sGlowBrickBits = 2u * sVoxelGlowBits;
const uint sGlowBrickWords = 2u * uint(sGlowBrickSide * sGlowBrickSide * sGlowBrickSide) / 32u;
// A glide's old map bits, then its new map bits.
const uint sGlideBits = sGlowBrickBits + sGlowBrickWords;
// The glide's new map share plus one; zero when settled.
const uint sGlideShareWord = sGlideBits + 2u * sVoxelGlowBits;

/// The grid's corner, snapped round the eye.
vec3 voxelOrigin()
{
    return (floor(osg_ViewMatrixInverse[3].xyz / sVoxelSize) - float(sVoxelSide / 2)) * sVoxelSize;
}

int voxelIndex(ivec3 cell)
{
    return cell.x + sVoxelSide * (cell.y + sVoxelSide * cell.z);
}

bool voxelInside(ivec3 cell)
{
    return all(greaterThanEqual(cell, ivec3(0))) && all(lessThan(cell, ivec3(sVoxelSide)));
}

/// A level's voxel size: zero is near, one far.
float voxelSizeOf(int level)
{
    return level == 0 ? sVoxelSize : sVoxelSize * sVoxelFarScale;
}

/// A level's corner, snapped round the eye.
vec3 voxelOriginOf(int level)
{
    float size = voxelSizeOf(level);
    return (floor(osg_ViewMatrixInverse[3].xyz / size) - float(sVoxelSide / 2)) * size;
}

/// The far level's voxels follow the near ones.
int voxelIndexOf(ivec3 cell, int level)
{
    return voxelIndex(cell) + level * sVoxelSide * sVoxelSide * sVoxelSide;
}

/// A voxel's glow brick, both levels counted.
int glowBrickOf(ivec3 cell, int level)
{
    ivec3 brick = cell >> 2;
    return brick.x + sGlowBrickSide * (brick.y + sGlowBrickSide * (brick.z + sGlowBrickSide * level));
}

/// Share kept toward a level's edge, by eye distance.
float voxelFadeOf(vec3 worldPos, int level)
{
    vec3 away = abs(worldPos - osg_ViewMatrixInverse[3].xyz);
    float edge = float(sVoxelSide / 2) * voxelSizeOf(level);
    // Rays leaving the grid miss light; fade before they do.
    return 1.0 - smoothstep(0.55 * edge, 0.9 * edge, max(max(away.x, away.y), away.z));
}

/// Share kept toward the near grid's edge.
float voxelFade(vec3 worldPos)
{
    return voxelFadeOf(worldPos, 0);
}

#endif
