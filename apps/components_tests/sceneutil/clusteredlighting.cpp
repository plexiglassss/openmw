#include <components/sceneutil/clusteredlighting.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <numeric>
#include <vector>

namespace
{
    using SceneUtil::ClusterBound;
    using SceneUtil::PointLight;

    constexpr std::uint32_t sCrowd = SceneUtil::sClusterBoundLights;

    PointLight makeLight(const osg::Vec3f& position, float radius)
    {
        PointLight light{};
        light.mPosition = osg::Vec4f(position, 1.f);
        light.mRadius = radius;
        return light;
    }

    /// A far tile's drawn wall, 40 units deep at 1000.
    std::vector<osg::Vec3f> wallSamples()
    {
        return { { -100.f, -50.f, -1000.f }, { 100.f, 50.f, -1040.f }, { 0.f, 0.f, -1020.f } };
    }

    /// The given lights, then enough wall lamps for a box.
    std::vector<PointLight> crowded(std::vector<PointLight> lights)
    {
        for (std::uint32_t i = 0; i < sCrowd; ++i)
            lights.push_back(makeLight({ 0.f, 0.f, -1020.f }, 50.f));
        return lights;
    }

    std::vector<std::uint32_t> listOf(std::size_t count)
    {
        std::vector<std::uint32_t> list(count);
        std::iota(list.begin(), list.end(), 0u);
        return list;
    }

    TEST(SceneUtilClusterBound, dropsLightsPastTheDrawnDepth)
    {
        // This light reaches only the slice behind the wall.
        const std::vector<PointLight> lights = crowded({ makeLight({ 0.f, 0.f, -1800.f }, 300.f) });
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        std::vector<std::uint32_t> list = listOf(lights.size());
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, sCrowd);
        EXPECT_EQ(list.back(), 0u);
        EXPECT_EQ(SceneUtil::lightsWalked(bound, sCrowd + 1, { 0.f, 0.f, -1020.f }), sCrowd);
    }

    TEST(SceneUtilClusterBound, keepsLightsReachingTheDrawnDepth)
    {
        // Each reaches one corner of the wall.
        const std::vector<PointLight> lights
            = crowded({ makeLight({ -150.f, -50.f, -1000.f }, 60.f), makeLight({ 100.f, 50.f, -1090.f }, 60.f) });
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        std::vector<std::uint32_t> list = listOf(lights.size());
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, sCrowd + 2);
        EXPECT_EQ(list, listOf(lights.size()));
    }

    TEST(SceneUtilClusterBound, keepsBothHalvesInOrder)
    {
        const PointLight far = makeLight({ 0.f, 0.f, -1900.f }, 50.f);
        const std::vector<PointLight> lights = crowded({ far, far, far });
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        // Far lights first and between the lamps.
        std::vector<std::uint32_t> list{ 0, 3, 1, 4, 2 };
        for (std::uint32_t i = 5; i < lights.size(); ++i)
            list.push_back(i);
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, sCrowd);
        EXPECT_EQ(list[0], 3u);
        EXPECT_EQ(list[1], 4u);
        EXPECT_EQ(list[2], 5u);
        EXPECT_EQ(std::vector<std::uint32_t>(list.end() - 3, list.end()), (std::vector<std::uint32_t>{ 0, 1, 2 }));
    }

    TEST(SceneUtilClusterBound, keepsShortListsWhole)
    {
        // At the threshold no box forms; every point walks all.
        std::vector<PointLight> lights = crowded({});
        lights.front() = makeLight({ 0.f, 0.f, -1900.f }, 50.f);
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        std::vector<std::uint32_t> list = listOf(lights.size());
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, 0u);
        EXPECT_EQ(list, listOf(lights.size()));
        EXPECT_EQ(SceneUtil::lightsWalked(bound, sCrowd, { 0.f, 0.f, -1020.f }), sCrowd);
    }

    TEST(SceneUtilClusterBound, walksTheWholeListUnderSky)
    {
        // Nothing drawn: no point takes the short list.
        const std::vector<PointLight> lights = crowded({ makeLight({ 0.f, 0.f, -1800.f }, 300.f) });
        ClusterBound bound = SceneUtil::boundSamples({});
        std::vector<std::uint32_t> list = listOf(lights.size());
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, 0u);
        EXPECT_EQ(SceneUtil::lightsWalked(bound, sCrowd + 1, { 0.f, 0.f, -1800.f }), sCrowd + 1);
        EXPECT_EQ(SceneUtil::lightsWalked(bound, sCrowd + 1, { 0.f, 0.f, -1020.f }), sCrowd + 1);
    }

    TEST(SceneUtilClusterBound, keepsLightsOfBlendedSurfaces)
    {
        // Glass 300 units before the wall, lit only there.
        const std::vector<PointLight> lights = crowded({ makeLight({ 0.f, 0.f, -700.f }, 50.f) });
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        std::vector<std::uint32_t> list = listOf(lights.size());
        SceneUtil::partitionLights(bound, list, lights);
        EXPECT_EQ(bound.mCount, sCrowd);
        EXPECT_EQ(SceneUtil::lightsWalked(bound, sCrowd + 1, { 0.f, 0.f, -700.f }), sCrowd + 1);
        EXPECT_EQ(list.back(), 0u);
    }

    TEST(SceneUtilClusterBound, padsTheBoxByItsDepth)
    {
        ClusterBound bound = SceneUtil::boundSamples(wallSamples());
        bound.mCount = 4;
        bound.mRan = 1;
        const float margin = 1040.f * SceneUtil::sClusterBoundMargin;
        EXPECT_FLOAT_EQ(bound.mMin.z(), -1040.f - margin);
        EXPECT_FLOAT_EQ(bound.mMax.x(), 100.f + margin);
        // Just inside the margin takes the short list.
        const std::uint32_t count = sCrowd + 1;
        EXPECT_EQ(SceneUtil::lightsWalked(bound, count, { 0.f, 0.f, -1040.f - margin * 0.5f }), 4u);
        EXPECT_EQ(SceneUtil::lightsWalked(bound, count, { 0.f, 0.f, -1040.f - margin * 2.f }), count);
    }
}
