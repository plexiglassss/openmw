#ifndef OPENMW_COMPONENTS_TERRAIN_MORPH_H
#define OPENMW_COMPONENTS_TERRAIN_MORPH_H

#include <osg/Vec2f>

#include <span>
#include <vector>

namespace Terrain::Morph
{
    /// Distance where the parent node replaces this one.
    float switchDistance(float chunkSize, float cellSize, float lodFactor);

    /// Blend toward the coarse height, one at the switch.
    float weight(float distance, float switchDistance);

    /// Coarse height and switch scale per vertex.
    std::vector<osg::Vec2f> targets(std::span<const float> heights, unsigned int verts, unsigned int lodFlags);
}

#endif
