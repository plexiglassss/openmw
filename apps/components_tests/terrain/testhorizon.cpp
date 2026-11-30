#include <components/terrain/horizon.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <numbers>
#include <utility>
#include <vector>

namespace
{
    using namespace Terrain::Horizon;

    constexpr float sPi = std::numbers::pi_v<float>;
    constexpr float sCell = 8192.f;
    constexpr float sSpacing = 128.f;
    constexpr std::size_t sCellVertices = std::size_t{ 65 } * 65;

    /// A north-south wall standing on flat land.
    struct Ridge
    {
        float mFront = 0.f;
        float mWidth = 256.f;
        float mHeight = 2000.f;

        float at(float x) const { return x >= mFront && x <= mFront + mWidth ? mHeight : 0.f; }
    };

    struct World
    {
        std::map<std::pair<int, int>, std::vector<float>> mCells;

        Cells heights() const
        {
            return [this](int x, int y) -> std::span<const float> {
                const auto found = mCells.find({ x, y });
                if (found == mCells.end())
                    return {};
                return found->second;
            };
        }
    };

    World makeWorld(const Ridge& ridge, int reach)
    {
        World world;
        for (int y = -reach - 1; y <= reach + 1; ++y)
            for (int x = -reach - 1; x <= reach + 1; ++x)
            {
                std::vector<float> cell(sCellVertices);
                for (int v = 0; v <= 64; ++v)
                    for (int u = 0; u <= 64; ++u)
                        cell[static_cast<std::size_t>(v) * 65 + u] = ridge.at(x * sCell + u * sSpacing);
                world.mCells[{ x, y }] = std::move(cell);
            }
        return world;
    }

    std::vector<std::uint8_t> horizonOf(const World& world, const Options& options, int reach)
    {
        const Field field(Grid{}, 0, 0, reach, 1, world.heights());
        std::vector<std::uint8_t> tile(
            static_cast<std::size_t>(options.mDirections) * options.mSamples * options.mSamples);
        field.compute(options, tile);
        return tile;
    }

    TEST(TerrainHorizonTest, matches_the_ridge_angle)
    {
        Options options;
        options.mRadius = 3 * sCell;
        // The wall stands east of cell (0, 0).
        const Ridge ridge{ 2 * sCell, 256.f, 2000.f };
        const World world = makeWorld(ridge, 3);
        const std::vector<std::uint8_t> tile = horizonOf(world, options, 3);
        for (const float azimuth : { 0.f, sPi / 4 })
            for (const int sample : { 0, 16, 40, 63 })
            {
                const float distance = (ridge.mFront - sample * sSpacing) / std::cos(azimuth);
                const float expected = std::atan(ridge.mHeight / distance);
                const float angle = horizonAt(tile, options, static_cast<float>(sample), 32.f, azimuth);
                // One footprint of the distance, plus the byte's step.
                const float nearer = std::atan(ridge.mHeight / (distance * (1.f - 1.f / 8)));
                const float farther = std::atan(ridge.mHeight / (distance * (1.f + 1.f / 8)));
                EXPECT_GE(angle, farther - 0.01f) << azimuth << " " << sample;
                EXPECT_LE(angle, nearer + 0.01f) << azimuth << " " << sample;
                EXPECT_NEAR(angle, expected, 0.1f * expected + 0.01f) << azimuth << " " << sample;
            }
    }

    TEST(TerrainHorizonTest, interpolates_between_directions)
    {
        Options options;
        options.mSamples = 2;
        options.mDirections = 4;
        std::vector<std::uint8_t> tile(16);
        const std::uint8_t values[] = { 40, 120, 200, 80 };
        for (std::size_t direction = 0; direction < 4; ++direction)
            for (std::size_t texel = 0; texel < 4; ++texel)
                tile[direction * 4 + texel] = values[direction];
        const auto expected = [](float a, float b, float blend) { return decode((a + (b - a) * blend) / 255.f); };
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, 0.f), decode(40.f / 255.f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, sPi / 4), expected(40.f, 120.f, 0.5f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, sPi * 0.625f), expected(120.f, 200.f, 0.25f));
        // Past the last direction it wraps to the first.
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, -sPi / 4), expected(80.f, 40.f, 0.5f));

        // Half a turn keeps both ends and clamps past them.
        options.mAzimuth = -sPi;
        options.mSpan = sPi;
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, -sPi), decode(40.f / 255.f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, -sPi / 2), expected(120.f, 200.f, 0.5f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, 0.f), decode(80.f / 255.f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, sPi * 0.4f), decode(80.f / 255.f));
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 0.5f, 0.5f, sPi * 0.6f), decode(40.f / 255.f));
    }

    TEST(TerrainHorizonTest, casts_the_ridge_shadow)
    {
        Options options;
        options.mRadius = 3 * sCell;
        const Ridge ridge{ 1.125f * sCell, 256.f, 1500.f };
        const World world = makeWorld(ridge, 3);
        const std::vector<std::uint8_t> tile = horizonOf(world, options, 3);
        // Short shadows read every vertex, long ones a footprint.
        for (const auto& [elevation, tolerance] : { std::pair(0.7f, 1.f), std::pair(0.9f, 1.f), std::pair(0.35f, 4.f) })
        {
            const float length = ridge.mHeight / std::tan(elevation);
            const float end = (ridge.mFront - length) / sSpacing;
            int firstShaded = options.mSamples;
            for (int sample = 0; sample < options.mSamples; ++sample)
                if (horizonAt(tile, options, static_cast<float>(sample), 32.f, 0.f) > elevation)
                {
                    firstShaded = sample;
                    break;
                }
            EXPECT_NEAR(static_cast<float>(firstShaded), end, tolerance) << elevation;
        }
    }

    TEST(TerrainHorizonTest, missing_land_reads_water)
    {
        Options options;
        options.mRadius = sCell;
        World world;
        // One sunken cell with no land to its east.
        world.mCells[{ 0, 0 }] = std::vector<float>(sCellVertices, -500.f);
        world.mCells[{ -1, 0 }] = std::vector<float>(sCellVertices, -500.f);
        const std::vector<std::uint8_t> tile = horizonOf(world, options, 1);
        // The cell's own edge vertex keeps its land height.
        const float angle = horizonAt(tile, options, 63.f, 32.f, 0.f);
        EXPECT_NEAR(angle, std::atan(500.f / (2 * sSpacing)), 0.02f);
        // Looking west over the sunken land sees nothing.
        EXPECT_FLOAT_EQ(horizonAt(tile, options, 32.f, 32.f, sPi), 0.f);
    }

    TEST(TerrainHorizonTest, stores_the_ground_as_half_floats)
    {
        Options options;
        World world;
        world.mCells[{ 0, 0 }] = std::vector<float>(sCellVertices, -500.f);
        const Field field(Grid{}, 0, 0, 1, 1, world.heights());
        std::vector<std::uint16_t> ground(static_cast<std::size_t>(options.mSamples) * options.mSamples);
        field.ground(options, ground);
        // Minus 500 as a half float.
        EXPECT_EQ(ground[std::size_t{ 32 } * 64 + 32], 0xdfd0);
    }

    TEST(TerrainHorizonTest, stores_the_caster_distance)
    {
        Options options;
        options.mRadius = 3 * sCell;
        const Ridge ridge{ 2 * sCell, 256.f, 2000.f };
        const World world = makeWorld(ridge, 3);
        const Field field(Grid{}, 0, 0, 3, 1, world.heights());
        const std::size_t plane = static_cast<std::size_t>(options.mDirections) * options.mSamples * options.mSamples;
        std::vector<std::uint8_t> tile(plane);
        std::vector<std::uint8_t> reaches(plane);
        field.compute(options, tile, reaches);
        for (const int sample : { 0, 40 })
        {
            const float distance = ridge.mFront - sample * sSpacing;
            const float stored = reaches[std::size_t{ 32 } * 64 + static_cast<std::size_t>(sample)] / 255.f;
            // One footprint of the distance, plus the byte's step.
            EXPECT_NEAR(
                sReachScale * stored * stored, distance, distance / 8 + 2 * std::sqrt(distance * sReachScale) / 255.f)
                << sample;
        }
    }

    TEST(TerrainHorizonTest, fits_the_device_volume_limit)
    {
        const Fit high{ 64, 16, 10 };
        const auto expectFit = [&](std::uint32_t limit, const Fit& expected) {
            const Fit fit = fitVolume(high, limit);
            EXPECT_EQ(fit.mSamples, expected.mSamples) << limit;
            EXPECT_EQ(fit.mDirections, expected.mDirections) << limit;
            EXPECT_EQ(fit.mRadius, expected.mRadius) << limit;
        };
        expectFit(2048, high);
        expectFit(1344, high);
        // Low detail holds every cell down to 672.
        expectFit(1343, { 32, 8, 10 });
        expectFit(672, { 32, 8, 10 });
        expectFit(671, { 32, 8, 9 });
        // The spec's minimum keeps three cells around the camera.
        expectFit(256, { 32, 8, 3 });
        expectFit(95, { 32, 8, 0 });
        // Low detail asked for stays low.
        EXPECT_EQ(fitVolume({ 32, 8, 10 }, 2048).mSamples, 32);
    }

    TEST(TerrainHorizonTest, pyramid_matches_every_vertex)
    {
        Options options;
        options.mRadius = 3 * sCell;
        const Ridge ridge{ 2.5f * sCell, 1024.f, 6000.f };
        const World world = makeWorld(ridge, 3);
        const std::vector<std::uint8_t> pyramid = horizonOf(world, options, 3);
        options.mShare = 0;
        const Field every(Grid{}, 0, 0, 3, 3, world.heights());
        std::vector<std::uint8_t> reference(pyramid.size());
        every.compute(options, reference);
        for (const int sample : { 0, 31, 63 })
        {
            const float coarse = horizonAt(pyramid, options, static_cast<float>(sample), 32.f, 0.f);
            const float exact = horizonAt(reference, options, static_cast<float>(sample), 32.f, 0.f);
            EXPECT_NEAR(coarse, exact, 0.1f * exact) << sample;
        }
    }
}
