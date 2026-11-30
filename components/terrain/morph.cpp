#include "morph.hpp"

#include "defs.hpp"

#include <algorithm>
#include <cassert>

namespace Terrain::Morph
{
    namespace
    {
        constexpr float sBandStart = 0.7f;
    }

    float switchDistance(float chunkSize, float cellSize, float lodFactor)
    {
        return 2.f * chunkSize * cellSize * lodFactor;
    }

    float weight(float distance, float switchDistance)
    {
        const float start = switchDistance * sBandStart;
        return std::clamp((distance - start) / (switchDistance - start), 0.f, 1.f);
    }

    std::vector<osg::Vec2f> targets(std::span<const float> heights, unsigned int verts, unsigned int lodFlags)
    {
        assert(heights.size() == std::size_t{ verts } * verts);
        const auto at = [&](unsigned int col, unsigned int row) { return heights[verts * col + row]; };
        std::vector<osg::Vec2f> result(heights.size());
        for (unsigned int col = 0; col < verts; ++col)
            for (unsigned int row = 0; row < verts; ++row)
            {
                float target = at(col, row);
                const bool oddCol = col % 2 == 1;
                const bool oddRow = row % 2 == 1;
                if (oddCol && oddRow)
                {
                    // Same diamond pattern as the coarse index buffer.
                    const unsigned int quadCol = (col - 1) / 2;
                    const unsigned int quadRow = (row - 1) / 2;
                    if ((quadRow + quadCol % 2) % 2 == 1)
                        target = (at(col + 1, row - 1) + at(col - 1, row + 1)) / 2.f;
                    else
                        target = (at(col - 1, row - 1) + at(col + 1, row + 1)) / 2.f;
                }
                else if (oddCol)
                    target = (at(col - 1, row) + at(col + 1, row)) / 2.f;
                else if (oddRow)
                    target = (at(col, row - 1) + at(col, row + 1)) / 2.f;
                result[verts * col + row] = osg::Vec2f(target, 1.f);
            }

        // Stitched edges take the coarser neighbour's morph.
        for (unsigned int side = 0; side < 4; ++side)
        {
            const unsigned int delta = (lodFlags >> (4 * side)) & 0xf;
            if (delta == 0)
                continue;
            const unsigned int step = 1u << delta;
            const auto index = [&](unsigned int e) {
                switch (side)
                {
                    case South:
                        return verts * e;
                    case North:
                        return verts * e + verts - 1;
                    case West:
                        return e;
                    default:
                        return verts * (verts - 1) + e;
                }
            };
            for (unsigned int e = 0; e < verts; e += step)
            {
                float target = heights[index(e)];
                if (e % (2 * step) != 0 && e + step < verts)
                    target = (heights[index(e - step)] + heights[index(e + step)]) / 2.f;
                result[index(e)] = osg::Vec2f(target, static_cast<float>(step));
            }
        }
        return result;
    }
}
