#include <gtest/gtest.h>

#include <osg/Geometry>

#include <components/sceneutil/waterutil.hpp>
#include <components/sceneutil/watershore.hpp>
#include <components/sceneutil/swimwake.hpp>
#include <components/sceneutil/waterwind.hpp>

#include <limits>

#include <map>
#include <utility>

namespace
{
    TEST(WaterWind, CalmStormAndInvalidInputs)
    {
        SceneUtil::WaterWindState calm, storm, invalid, high;
        calm.update(0.f, 1.f, false);
        storm.update(0.9f, 1.f, false);
        invalid.update(std::numeric_limits<float>::infinity(), 1.f, false);
        high.update(3.f, 1.f, false);
        EXPECT_NEAR(calm.getStrength(), 0.f, 1e-6f);
        EXPECT_NEAR(calm.getTime(), 0.5f, 1e-6f);
        EXPECT_NEAR(storm.getStrength(), 1.f, 1e-6f);
        EXPECT_NEAR(storm.getTime(), 1.3f, 1e-6f);
        EXPECT_FLOAT_EQ(invalid.getStrength(), 0.f);
        EXPECT_FLOAT_EQ(high.getStrength(), 1.f);
        invalid.update(-1.f, 10.f, false);
        EXPECT_FLOAT_EQ(invalid.getStrength(), 0.f);
    }

    TEST(WaterWind, FrameSubdivisionPreservesTimeAndStrength)
    {
        SceneUtil::WaterWindState a, b;
        a.update(0.f, 1.f, false);
        b.update(0.f, 1.f, false);
        a.update(0.9f, 2.f, false);
        for (int i = 0; i < 200; ++i)
            b.update(0.9f, 0.01f, false);
        EXPECT_NEAR(a.getStrength(), b.getStrength(), 1e-5f);
        EXPECT_NEAR(a.getTime(), b.getTime(), 1e-5f);
        EXPECT_GT(a.getStrength(), 0.6f);
        EXPECT_LT(a.getStrength(), 0.7f);
    }

    TEST(WaterWind, PausedAndInvalidDtLeaveStateUnchanged)
    {
        SceneUtil::WaterWindState state;
        state.update(0.2f, 1.f, false);
        const float time = state.getTime(), strength = state.getStrength();
        state.update(0.9f, 30.f, true);
        state.update(0.9f, -1.f, false);
        state.update(0.9f, std::numeric_limits<float>::quiet_NaN(), false);
        EXPECT_EQ(state.getTime(), time);
        EXPECT_EQ(state.getStrength(), strength);
    }

    TEST(WaterWind, ChangingWindNeverReversesClock)
    {
        SceneUtil::WaterWindState state;
        for (int i = 0; i < 2000; ++i)
        {
            const float before = state.getTime();
            state.update(i % 2 ? 0.f : 2.f, 0.005f, false);
            EXPECT_GE(state.getTime(), before);
            EXPECT_GE(state.getStrength(), 0.f);
            EXPECT_LE(state.getStrength(), 1.f);
        }
    }

    TEST(SwimWake, SwimmingProducesTwoTrailingImpulses)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.016f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.25f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_NEAR(wake.mLeft.x(), -10.f, 0.001f);
        EXPECT_NEAR(wake.mLeft.y(), 28.f, 0.001f);
        EXPECT_NEAR(wake.mRight.x(), -10.f, 0.001f);
        EXPECT_NEAR(wake.mRight.y(), -28.f, 0.001f);
        // The two 22-unit cores must not intersect each other or the
        // stock 12-unit centre ripple. Their propagated waves may overlap.
        EXPECT_GT((wake.mLeft - wake.mRight).length(), 44.f);
        EXPECT_GT((wake.mLeft - osg::Vec2f(20.f, 0.f)).length(), 34.f);
        EXPECT_GT((wake.mRight - osg::Vec2f(20.f, 0.f)).length(), 34.f);
    }

    TEST(SwimWake, StationaryAndBobbingDoNotTrail)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        for (int i = 0; i < 50; ++i)
            EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
    }

    TEST(SwimWake, SubmergedAndTeleportResetTrail)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.2f, osg::Vec2f(1000.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(1030.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.2f, osg::Vec2f(1040.f, 0.f), false, wake));
        EXPECT_FALSE(tracker.update(0.2f, osg::Vec2f(1070.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(1090.f, 0.f), true, wake));
    }

    TEST(SwimWake, CooldownAndNonfiniteInputsAreSafe)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.01f, osg::Vec2f(40.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(std::numeric_limits<float>::infinity(), 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(40.f, 0.f), true, wake));
    }

    TEST(SwimWake, ExplicitCellTransitionReset)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(25.f, 0.f), true, wake));
        tracker.reset();
        // Crossing into another cell must not generate a wake in the first frame.
        EXPECT_FALSE(tracker.update(0.2f, osg::Vec2f(40.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(60.f, 0.f), true, wake));
    }

    TEST(SwimWake, WaterLevelGuardRejectsDifferentPlanes)
    {
        using Tracker = SceneUtil::SwimWakeTracker;
        EXPECT_TRUE(Tracker::matchesWaterLevel(0.f, 0.f));
        EXPECT_TRUE(Tracker::matchesWaterLevel(19.f, 0.f));
        EXPECT_FALSE(Tracker::matchesWaterLevel(20.f, 0.f));
        EXPECT_FALSE(Tracker::matchesWaterLevel(-400.f, 0.f));
        EXPECT_FALSE(Tracker::matchesWaterLevel(std::numeric_limits<float>::quiet_NaN(), 0.f));
        EXPECT_FALSE(Tracker::matchesWaterLevel(0.f, std::numeric_limits<float>::infinity()));
    }

    TEST(SwimWake, ZeroDurationCannotGenerateWake)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.2f, osg::Vec2f(40.f, 0.f), true, wake));
    }

    TEST(SwimWake, SteeringRetainsDirectionalInertia)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        ASSERT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(35.f, 15.f), true, wake));
        const osg::Vec2f side = (wake.mLeft - wake.mRight) / 56.f;
        EXPECT_LT(side.x(), -0.1f);
        EXPECT_GT(side.x(), -0.7072f);
        EXPECT_NEAR((wake.mLeft - wake.mRight).length(), 56.f, 0.001f);
        const osg::Vec2f center = (wake.mLeft + wake.mRight) / 2.f;
        EXPECT_NEAR(center.x(), 35.f - 30.f / std::sqrt(2.f), 0.001f);
        EXPECT_NEAR(center.y(), 15.f - 30.f / std::sqrt(2.f), 0.001f);
    }

    TEST(SwimWake, ReversalStartsLocalPacketWithoutOldHeading)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        ASSERT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_NEAR(wake.mLeft.x(), 30.f, 0.001f);
        EXPECT_NEAR(wake.mLeft.y(), -28.f, 0.001f);
        EXPECT_NEAR(wake.mRight.x(), 30.f, 0.001f);
        EXPECT_NEAR(wake.mRight.y(), 28.f, 0.001f);
    }

    TEST(SwimWake, NoDelayedEmissionAfterStopping)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        ASSERT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        ASSERT_FALSE(tracker.update(0.01f, osg::Vec2f(40.f, 0.f), true, wake));
        for (int i = 0; i < 20; ++i)
            EXPECT_FALSE(tracker.update(0.02f, osg::Vec2f(40.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(45.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.1f, osg::Vec2f(52.f, 0.f), true, wake));
    }

    TEST(SwimWake, ImmediateTeleportAndLongFrameReset)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        ASSERT_FALSE(tracker.update(0.1f, osg::Vec2f(0.f, 0.f), true, wake));
        ASSERT_TRUE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.01f, osg::Vec2f(320.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.01f, osg::Vec2f(0.f, 0.f), true, wake));
        EXPECT_TRUE(tracker.update(0.1f, osg::Vec2f(20.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.6f, osg::Vec2f(90.f, 0.f), true, wake));
        EXPECT_FALSE(tracker.update(0.1f, osg::Vec2f(95.f, 0.f), true, wake));
    }

    TEST(SwimWake, EmissionCadenceAndPairEncodingBounded)
    {
        SceneUtil::SwimWakeTracker tracker;
        SceneUtil::SwimWake wake;
        int count = 0;
        for (int i = 0; i <= 240; ++i)
        {
            if (tracker.update(1.f / 240.f, osg::Vec2f(static_cast<float>(i) * 0.6f, 0.f), true, wake))
            {
                ++count;
                EXPECT_NEAR((wake.mLeft - wake.mRight).length(), 56.f, 0.001f);
            }
        }
        EXPECT_GE(count, 8);
        EXPECT_LE(count, 12);
    }

    TEST(SwimWakeQueue, PairCapacityAndStockPriority)
    {
        SceneUtil::SwimWakeQueue queue;
        for (int i = 0; i < 16; ++i)
            EXPECT_TRUE(queue.push({ osg::Vec2f(static_cast<float>(i), 1.f), osg::Vec2f(static_cast<float>(i), -1.f) }));
        EXPECT_FALSE(queue.push({ osg::Vec2f(99.f, 1.f), osg::Vec2f(99.f, -1.f) }));
        int emitted = 0;
        queue.drain(5, [&](const SceneUtil::SwimWake& wake) {
            EXPECT_FLOAT_EQ(wake.mLeft.x(), static_cast<float>(emitted));
            EXPECT_FLOAT_EQ(wake.mRight.x(), static_cast<float>(emitted));
            ++emitted;
        });
        EXPECT_EQ(emitted, 2);
        queue.drain(100, [&](const SceneUtil::SwimWake&) { ++emitted; });
        EXPECT_EQ(emitted, 2);
    }

    TEST(SwimWakeQueue, ClearAndInsufficientSpaceDropPendingPairs)
    {
        SceneUtil::SwimWakeQueue queue;
        const SceneUtil::SwimWake wake{ osg::Vec2f(1.f, 1.f), osg::Vec2f(1.f, -1.f) };
        int emitted = 0;
        const auto emit = [&](const SceneUtil::SwimWake&) { ++emitted; };
        EXPECT_TRUE(queue.push(wake));
        queue.drain(1, emit);
        EXPECT_EQ(emitted, 0);
        EXPECT_TRUE(queue.push(wake));
        queue.clear();
        queue.drain(100, emit);
        EXPECT_EQ(emitted, 0);
        EXPECT_TRUE(queue.push(wake));
        queue.drain(2, emit);
        EXPECT_EQ(emitted, 1);
    }

    TEST(WaterShore, ConservativeDepthPreservesOceanAndProtectsSharedBorders)
    {
        using Field = SceneUtil::WaterShoreField;
        const auto depth = [](const auto& encoded, int x, int y) {
            return (static_cast<int>(encoded[(y * Field::Size + x) * Field::Channels]) - 128) * 2;
        };
        Field field;
        EXPECT_EQ(depth(field.encode(0.f), 0, 0), 0);
        std::vector<float> ocean(Field::CellSamples * Field::CellSamples, -512.f);
        for (int y = 0; y < Field::Cells; ++y)
            for (int x = 0; x < Field::Cells; ++x)
                field.mergeCell(x, y, ocean, 0.f);
        auto deep = field.encode(0.f);
        ASSERT_EQ(deep.size(), Field::Size * Field::Size * Field::Channels);
        for (std::size_t i = 0; i < deep.size(); i += Field::Channels)
        {
            EXPECT_EQ(deep[i], 255);
            EXPECT_EQ(deep[i + 1], Field::SignatureG);
            EXPECT_EQ(deep[i + 2], Field::SignatureB);
            EXPECT_EQ(deep[i + 3], 255);
        }
        // Mismatching shared border still takes the higher terrain corner.
        // Unlike the earlier one-ring dilation, adjacent underwater points
        // keep their real clearance, rather than inheriting the dry point.
        ocean[32 * Field::CellSamples + 64] = 32.f;
        field.mergeCell(1, 1, ocean, 0.f);
        auto shore = field.encode(0.f);
        EXPECT_EQ(depth(shore, 128, 96), -32);
        EXPECT_EQ(depth(shore, 127, 96), 254);
        EXPECT_EQ(depth(shore, 129, 96), 254);
    }

    TEST(WaterShore, ShallowAndMalformedHeightsRespectTheActualWaterLevel)
    {
        using Field = SceneUtil::WaterShoreField;
        const auto depth = [](const auto& encoded, int x, int y) {
            return (static_cast<int>(encoded[(y * Field::Size + x) * Field::Channels]) - 128) * 2;
        };
        Field field;
        std::vector<float> heights(Field::CellSamples * Field::CellSamples, -60.f);
        field.mergeCell(1, 1, heights, 0.f);
        EXPECT_EQ(depth(field.encode(0.f), 96, 96), 60);
        EXPECT_EQ(depth(field.encode(-60.f), 96, 96), 0);
        EXPECT_EQ(depth(field.encode(-61.f), 96, 96), -2);
        EXPECT_EQ(depth(field.encode(-59.f), 96, 96), 0);
        heights[32 * Field::CellSamples + 32] = std::numeric_limits<float>::quiet_NaN();
        field.mergeCell(1, 1, heights, 0.f);
        EXPECT_EQ(depth(field.encode(0.f), 96, 96), 0);
        Field empty;
        for (int y = 0; y < Field::Cells; ++y)
            for (int x = 0; x < Field::Cells; ++x)
                empty.mergeCell(x, y, {}, 0.f);
        EXPECT_EQ(depth(empty.encode(0.f), 0, 0), 254);
        Field malformed;
        std::vector<float> invalid(2, -512.f);
        malformed.mergeCell(1, 1, invalid, 0.f);
        EXPECT_EQ(depth(malformed.encode(0.f), 96, 96), 0);
        EXPECT_EQ(depth(field.encode(std::numeric_limits<float>::quiet_NaN()), 96, 96), 0);
    }

    TEST(WaterGeometry, OriginalFlatMeshRemainsUnchanged)
    {
        auto geometry = SceneUtil::createWaterGeometry(1228800.f, 40, 900.f);
        ASSERT_TRUE(geometry.valid());
        ASSERT_EQ(geometry->getVertexArray()->getNumElements(), 6400u);
        ASSERT_EQ(geometry->getNumPrimitiveSets(), 1u);
        EXPECT_EQ(geometry->getPrimitiveSet(0)->getMode(), osg::PrimitiveSet::QUADS);
        EXPECT_NE(geometry->getTexCoordArray(0), nullptr);
    }

    TEST(WaterGeometry, DisplacedMeshHasSharedSeamAndConsistentWinding)
    {
        for (int quality = 1; quality <= 3; ++quality)
        {
            constexpr float radius = 901120.f;
            auto geometry = SceneUtil::createDisplacedWaterGeometry(radius, quality);
            ASSERT_TRUE(geometry.valid());
            const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
            ASSERT_NE(vertices, nullptr);
            ASSERT_EQ(geometry->getNumPrimitiveSets(), 1u);
            const auto* indices = dynamic_cast<const osg::DrawElementsUInt*>(geometry->getPrimitiveSet(0));
            ASSERT_NE(indices, nullptr);
            ASSERT_EQ(indices->size() % 3, 0u);
            ASSERT_GT(vertices->size(), 1000u);
            ASSERT_LT(vertices->size(), 70000u);
            EXPECT_EQ(vertices->front(), osg::Vec3f(0.f, 0.f, 0.f));
            const unsigned int sectors = 64u * static_cast<unsigned int>(quality);
            ASSERT_EQ((vertices->size() - 1u) % sectors, 0u);
            std::map<std::pair<unsigned int, unsigned int>, int> edges;
            for (std::size_t i = 0; i < indices->size(); i += 3)
            {
                const unsigned int a = (*indices)[i], b = (*indices)[i + 1], c = (*indices)[i + 2];
                ASSERT_LT(a, vertices->size());
                ASSERT_LT(b, vertices->size());
                ASSERT_LT(c, vertices->size());
                EXPECT_GT((((*vertices)[b] - (*vertices)[a]) ^ ((*vertices)[c] - (*vertices)[a])).z(), 0.f);
                for (auto [x, y] : { std::pair{ a, b }, std::pair{ b, c }, std::pair{ c, a } })
                {
                    if (x > y)
                        std::swap(x, y);
                    ++edges[{ x, y }];
                }
            }
            unsigned int boundary = 0;
            for (const auto& [edge, count] : edges)
            {
                EXPECT_TRUE(count == 1 || count == 2);
                if (count == 1)
                {
                    ++boundary;
                    EXPECT_GE(edge.first, vertices->size() - sectors);
                    EXPECT_GE(edge.second, vertices->size() - sectors);
                }
            }
            EXPECT_EQ(boundary, sectors);
            EXPECT_NEAR(vertices->back().length(), radius, 1.f);
            EXPECT_TRUE(geometry->getUseVertexBufferObjects());
        }
    }
}
