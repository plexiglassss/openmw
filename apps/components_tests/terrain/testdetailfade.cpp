#include <components/terrain/material.hpp>

#include <gtest/gtest.h>

#include <cmath>

namespace
{
    using namespace Terrain;

    unsigned int log2Floor(unsigned int n)
    {
        unsigned int level = 0;
        while (n >>= 1)
            ++level;
        return level;
    }

    // Mirrors DefaultLodCallback::isSufficientDetail without the grid.
    bool isSufficient(float size, float dist, float minSize, float lodFactor, int cellSize)
    {
        const unsigned int native = log2Floor(static_cast<unsigned int>(size / minSize));
        const unsigned int wanted = log2Floor(static_cast<unsigned int>(dist / (cellSize * minSize * lodFactor)));
        return native <= wanted;
    }

    TEST(TerrainDetailFadeTest, endsWhereCompositeChunksStart)
    {
        constexpr float minSize = 1 / 8.f;
        for (const int cellSize : { 4096, 8192 })
            for (const float level : { 0.25f, 0.5f, 1.f, 2.f, 4.f })
                for (const float lodFactor : { 0.5f, 1.f, 1.5f, 3.f })
                {
                    const DetailFade fade = compositeDetailFade(level, cellSize, lodFactor);
                    EXPECT_TRUE(isSufficient(level, fade.mEnd, minSize, lodFactor, cellSize))
                        << level << ' ' << lodFactor << ' ' << cellSize;
                    EXPECT_FALSE(isSufficient(level, std::nextafter(fade.mEnd, 0.f), minSize, lodFactor, cellSize))
                        << level << ' ' << lodFactor << ' ' << cellSize;
                    EXPECT_TRUE(isSufficient(level / 2, fade.mStart, minSize, lodFactor, cellSize))
                        << level << ' ' << lodFactor << ' ' << cellSize;
                    EXPECT_LT(fade.mStart, fade.mEnd);
                }
    }

    TEST(TerrainDetailFadeTest, noFadeWithoutDistance)
    {
        const DetailFade fade = compositeDetailFade(1.f, 8192, 0.f);
        EXPECT_FALSE(fade.mEnd > fade.mStart);
    }
}
