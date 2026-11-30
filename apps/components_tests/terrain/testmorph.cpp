#include <components/terrain/defs.hpp>
#include <components/terrain/morph.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

namespace
{
    using namespace Terrain;

    constexpr unsigned int sVerts = 9;

    float terrainHeight(unsigned int col, unsigned int row)
    {
        return static_cast<float>((col * 7919 + row * 104729 + col * row * 31) % 997);
    }

    std::vector<float> grid(unsigned int verts, unsigned int colStart, unsigned int rowStart, unsigned int step)
    {
        std::vector<float> heights(std::size_t{ verts } * verts);
        for (unsigned int col = 0; col < verts; ++col)
            for (unsigned int row = 0; row < verts; ++row)
                heights[verts * col + row] = terrainHeight(colStart + col * step, rowStart + row * step);
        return heights;
    }

    /// Height of the coarse mesh's triangle under a point.
    float coarseMeshHeight(const std::vector<float>& coarse, unsigned int verts, float x, float y)
    {
        const unsigned int c = std::min(static_cast<unsigned int>(x), verts - 2);
        const unsigned int r = std::min(static_cast<unsigned int>(y), verts - 2);
        const float fx = x - static_cast<float>(c);
        const float fy = y - static_cast<float>(r);
        const float h00 = coarse[verts * c + r];
        const float h10 = coarse[verts * (c + 1) + r];
        const float h01 = coarse[verts * c + r + 1];
        const float h11 = coarse[verts * (c + 1) + r + 1];
        if ((r + c % 2) % 2 == 1)
        {
            if (fx + fy <= 1.f)
                return h00 + fx * (h10 - h00) + fy * (h01 - h00);
            return h11 + (1.f - fx) * (h01 - h11) + (1.f - fy) * (h10 - h11);
        }
        if (fx >= fy)
            return h00 + (fx - fy) * (h10 - h00) + fy * (h11 - h00);
        return h00 + (fy - fx) * (h01 - h00) + fx * (h11 - h00);
    }

    TEST(TerrainMorphTest, targetsMatchCoarseMesh)
    {
        // The parent covers twice the area at half resolution.
        const std::vector<float> fine = grid(sVerts, 0, 0, 1);
        const std::vector<float> parent = grid(sVerts, 0, 0, 2);
        const std::vector<osg::Vec2f> targets = Morph::targets(fine, sVerts, 0);
        for (unsigned int col = 0; col < sVerts; ++col)
            for (unsigned int row = 0; row < sVerts; ++row)
            {
                const float expected = coarseMeshHeight(parent, sVerts, col / 2.f, row / 2.f);
                EXPECT_FLOAT_EQ(targets[sVerts * col + row].x(), expected) << col << " " << row;
                EXPECT_FLOAT_EQ(targets[sVerts * col + row].y(), 1.f);
            }
    }

    TEST(TerrainMorphTest, bandEndsAtSwitchDistance)
    {
        constexpr float minSize = 1 / 8.f;
        constexpr float cellSize = 8192.f;
        constexpr float factor = 1.f;
        const auto parentSufficient = [&](float chunkSize, float dist) {
            const unsigned int parentLevel = static_cast<unsigned int>(std::log2(2.f * chunkSize / minSize));
            const unsigned int distLevel
                = static_cast<unsigned int>(std::floor(std::log2(std::floor(dist / (cellSize * minSize * factor)))));
            return parentLevel <= distLevel;
        };
        for (float chunkSize : { 1.f, 2.f, 4.f, 8.f })
        {
            const float end = Morph::switchDistance(chunkSize, cellSize, factor);
            EXPECT_TRUE(parentSufficient(chunkSize, end)) << chunkSize;
            EXPECT_FALSE(parentSufficient(chunkSize, end * 0.999f)) << chunkSize;
            EXPECT_FLOAT_EQ(Morph::weight(end, end), 1.f);
            EXPECT_LT(Morph::weight(end * 0.999f, end), 1.f);
            EXPECT_GT(Morph::weight(end * 0.999f, end), 0.f);
            EXPECT_FLOAT_EQ(Morph::weight(end * 0.5f, end), 0.f);
        }
    }

    TEST(TerrainMorphTest, stitchedEdgesMatchCoarserNeighbour)
    {
        // The east neighbour is one level coarser.
        const std::vector<float> fine = grid(sVerts, 0, 0, 1);
        const std::vector<float> east = grid(sVerts, sVerts - 1, 0, 2);
        const std::vector<osg::Vec2f> fineTargets = Morph::targets(fine, sVerts, 1u << (4 * East));
        const std::vector<osg::Vec2f> eastTargets = Morph::targets(east, sVerts, 0);
        for (unsigned int row = 0; row < sVerts; row += 2)
        {
            const osg::Vec2f ours = fineTargets[sVerts * (sVerts - 1) + row];
            const osg::Vec2f theirs = eastTargets[row / 2];
            EXPECT_FLOAT_EQ(ours.x(), theirs.x()) << row;
            // The neighbour's chunk is twice as large.
            EXPECT_FLOAT_EQ(ours.y(), 2.f * theirs.y()) << row;
        }
    }

    TEST(TerrainMorphTest, stitchedEdgesEverySide)
    {
        // South neighbour two levels coarser, sharing our south edge.
        const std::vector<float> fine = grid(sVerts, 0, 32, 1);
        const std::vector<float> south = grid(sVerts, 0, 0, 4);
        const std::vector<osg::Vec2f> fineTargets = Morph::targets(fine, sVerts, 2u << (4 * South));
        const std::vector<osg::Vec2f> southTargets = Morph::targets(south, sVerts, 0);
        for (unsigned int col = 0; col < sVerts; col += 4)
        {
            const osg::Vec2f ours = fineTargets[std::size_t{ sVerts } * col];
            const osg::Vec2f theirs = southTargets[sVerts * (col / 4) + sVerts - 1];
            EXPECT_FLOAT_EQ(ours.x(), theirs.x()) << col;
            EXPECT_FLOAT_EQ(ours.y(), 4.f * theirs.y()) << col;
        }
    }
}
