#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/sceneutil/clusteredlighting.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Group>
#include <osg/Matrixf>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// A 2x2x2 grid and one near light.
    GpuSceneVkFixture::Cluster makeCluster(double near, float radius)
    {
        GpuSceneVkFixture::Cluster cluster;
        cluster.mProjection = osg::Matrixd::perspective(60.0, 1.0, near, 100.0);
        cluster.mScreenRes = osg::Vec2f(64.f, 64.f);
        cluster.mFar = 1000.f;
        cluster.mGrid = osg::Vec3i(2, 2, 2);
        cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
        cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
        SceneUtil::PointLight light{};
        light.mPosition = osg::Vec4f(0.f, 0.f, -2.f, 1.f);
        light.mRadius = radius;
        cluster.mLights.push_back(light);
        return cluster;
    }

    std::vector<std::uint32_t> runClusterCull(Device& value, Scene& scene, const GpuSceneVkFixture::Cluster& cluster)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        value.mRing->begin(0);
        device.uploadClusters(cluster);
        device.mSetStale = true;
        device.bindFrame();
        device.cullClusters(cluster);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        return readArena(value, device.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
    }

    TEST_F(MWRenderGpuSceneVk, culls_lights_into_clusters)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageLightCluster]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageLightGrid]);

        const std::vector<std::uint32_t> grid = runClusterCull(value, scene, makeCluster(1.0, 1.f));
        ASSERT_EQ(grid.size(), 16u);
        // Clusters zero to three are near.
        for (std::uint32_t cell = 0; cell < 4; ++cell)
            EXPECT_EQ(grid[cell * 2 + 1], 1u) << cell;
        for (std::uint32_t cell = 4; cell < 8; ++cell)
            EXPECT_EQ(grid[cell * 2 + 1], 0u) << cell;
        for (std::uint32_t cell = 0; cell < 4; ++cell)
            EXPECT_EQ(grid[std::size_t{ cell } * 2], 0x80000001u) << cell;
        EXPECT_EQ(readArena(value, device.mLightCounter, sizeof(std::uint32_t)), (std::vector<std::uint32_t>{ 4u }));
    }

    TEST_F(MWRenderGpuSceneVk, switches_cluster_storage)
    {
        Device& value = shared();
        Scene scene(value);
        auto cluster = makeCluster(1.0, 1.f);
        cluster.mLights.resize(31, cluster.mLights.front());
        cluster.mLights[4].mDiffuse.r() = -1.f;
        for (const std::size_t count : { 31u, 32u, 31u })
        {
            SCOPED_TRACE(count);
            cluster.mLights.resize(count, cluster.mLights.front());
            const auto grid = runClusterCull(value, scene, cluster);
            for (std::size_t cell = 0; cell < 4; ++cell)
            {
                EXPECT_EQ(grid[cell * 2 + 1], count - 1);
                if (count == 31)
                    EXPECT_EQ(grid[cell * 2], 0xffffffefu);
                else
                    EXPECT_LT(grid[cell * 2], 0x80000000u);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, matches_classic_cluster_range)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageLightCluster]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageLightGrid]);
        const osg::ref_ptr<SceneUtil::LightManager> manager = new SceneUtil::LightManager(
            SceneUtil::LightSettings{
                .mMaximumLightDistance = 0.f, .mSupportsClustered = true, .mRequiresClustered = true },
            nullptr);
        manager->setDistantLightsEnabled(true);
        manager->setDistantLightRange(81920.f);
        struct Case
        {
            bool mReach;
            float mDistance;
            std::uint32_t mLights;
        };
        constexpr std::array cases{ Case{ false, 0.f, 1 }, Case{ true, 0.f, 2 }, Case{ false, 0.f, 1 },
            Case{ false, 4096.f, 1 }, Case{ true, 4096.f, 1 }, Case{ false, 20000.f, 2 }, Case{ true, 20000.f, 2 } };
        for (const Case& item : cases)
        {
            SCOPED_TRACE(testing::Message() << item.mReach << ',' << item.mDistance);
            manager->setVulkanReach(item.mReach);
            manager->processChangedSettings(1.f, item.mDistance, 0.85f);
            auto cluster = makeCluster(1.0, 128.f);
            cluster.mFar = manager->getClusterFar();
            cluster.mLights.front().mPosition.z() = -1024.f;
            cluster.mLights.push_back(cluster.mLights.front());
            cluster.mLights.back().mPosition.z() = -16000.f;
            const auto grid = runClusterCull(value, scene, cluster);
            ASSERT_EQ(grid.size(), 16u);
            for (std::uint32_t cell = 0; cell < 8; ++cell)
                EXPECT_EQ(grid[cell * 2 + 1], cell < 4 ? 0u : item.mLights) << cell;
            EXPECT_EQ(readArena(value, device.mLightCounter, sizeof(std::uint32_t)),
                (std::vector<std::uint32_t>{ 4u * item.mLights }));
        }
    }

    TEST_F(MWRenderGpuSceneVk, clamps_a_full_cluster)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        constexpr std::uint32_t perCluster = GpuSceneVkFixture::Device::sClusterLights;
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        // More lights than one cluster holds.
        cluster.mLights.front().mRadius = 1000.f;
        cluster.mLights.resize(perCluster + 8, cluster.mLights.front());

        const std::vector<std::uint32_t> grid = runClusterCull(value, scene, cluster);
        ASSERT_EQ(grid.size(), 16u);
        for (std::uint32_t cell = 0; cell < 8; ++cell)
            EXPECT_EQ(grid[cell * 2 + 1], perCluster) << cell;
        EXPECT_EQ(readArena(value, device.mLightCounter, sizeof(std::uint32_t)),
            (std::vector<std::uint32_t>{ 8u * perCluster }));
    }

    TEST_F(MWRenderGpuSceneVk, caps_far_clusters_by_rank)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        constexpr std::uint32_t cap = GpuSceneVkFixture::Device::sFarClusterLights;
        constexpr std::uint32_t count = cap + 8;
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1000.f);
        // Only the far slice, from 31.6, caps.
        cluster.mCapDepth = 20.f;
        cluster.mLights.front().mPosition = osg::Vec4f(0.f, 0.f, -10.f, 1.f);
        cluster.mLights.resize(count, cluster.mLights.front());
        // Light i's score scales with i + 1.
        for (std::uint32_t i = 0; i < count; ++i)
            cluster.mLights[i].mDiffuse = osg::Vec4f(osg::Vec3f(1.f, 1.f, 1.f) * static_cast<float>(i + 1), 1.f);

        const std::vector<std::uint32_t> grid = runClusterCull(value, scene, cluster);
        ASSERT_EQ(grid.size(), 16u);
        for (std::uint32_t cell = 0; cell < 4; ++cell)
            EXPECT_EQ(grid[cell * 2 + 1], count) << cell;
        const std::uint32_t listed = 4 * count + 4 * cap;
        ASSERT_EQ(
            readArena(value, device.mLightCounter, sizeof(std::uint32_t)), (std::vector<std::uint32_t>{ listed }));
        const std::vector<std::uint32_t> list = readArena(value, device.mClusterIndex, listed * sizeof(std::uint32_t));
        constexpr std::size_t words = sizeof(SceneUtil::PointLight) / sizeof(std::uint32_t);
        const std::vector<std::uint32_t> lights
            = readArena(value, device.mPointLight, (count + 4 * cap) * sizeof(SceneUtil::PointLight));
        // The first light past the cap sets the threshold.
        const float threshold = static_cast<float>(count - cap);
        std::uint32_t faded = 0;
        for (std::uint32_t cell = 4; cell < 8; ++cell)
        {
            ASSERT_EQ(grid[cell * 2 + 1], cap) << cell;
            for (std::uint32_t rank = 0; rank < cap; ++rank)
            {
                const std::uint32_t light = count - 1 - rank;
                const float ratio = std::log2(static_cast<float>(light + 1) / threshold)
                    / std::log2(GpuSceneVkFixture::Device::sFarClusterBand);
                const float t = std::clamp(ratio, 0.f, 1.f);
                const float weight = t * t * (3.f - 2.f * t);
                const std::uint32_t entry = list[grid[std::size_t{ cell } * 2] + rank];
                if (weight >= 1.f)
                {
                    EXPECT_EQ(entry, light) << cell << " " << rank;
                    continue;
                }
                ++faded;
                // Faded copies follow the lights, a cap per cluster.
                ASSERT_EQ(entry, count + (cell - 4) * cap + rank) << cell << " " << rank;
                float diffuse = 0.f;
                std::memcpy(&diffuse, &lights[entry * words + 4], sizeof(float));
                EXPECT_NEAR(diffuse, static_cast<float>(light + 1) * weight, 1e-3f) << cell << " " << rank;
            }
        }
        EXPECT_GT(faded, 0u);
    }

    /// Reversed depth the fixture's projection stores at this distance.
    float storedDepth(const osg::Matrixd& projection, double distance)
    {
        const osg::Vec4d clip = osg::Vec4d(0.0, 0.0, -distance, 1.0) * (projection * Clockwork::depthCorrection(true));
        return static_cast<float>(clip.z() / clip.w());
    }

    /// Depth: one tile at the wall, the rest sky.
    Vulkan::ImageHandle makeWallDepth(Device& value, float wall, VkSampleCountFlagBits samples)
    {
        constexpr std::uint32_t side = 64;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = side;
        options.mHeight = side;
        options.mSamples = samples;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "bound test depth");

        // Tile zero is the bottom left: rows 32 to 63.
        std::vector<float> texels(std::size_t{ side } * side, 0.f);
        for (std::uint32_t row = side / 2; row < side; ++row)
            for (std::uint32_t column = 0; column < side / 2; ++column)
                texels[row * side + column] = wall;
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = texels.size() * sizeof(float);
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        Vulkan::check(vmaCreateBuffer(value.mDevice->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped),
            "vmaCreateBuffer");
        std::memcpy(mapped.pMappedData, texels.data(), bufferInfo.size);
        Vulkan::check(vmaFlushAllocation(value.mDevice->allocator(), memory, 0, bufferInfo.size), "vmaFlushAllocation");

        value.mRing->begin(0);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_ASPECT_DEPTH_BIT);
        if (samples == VK_SAMPLE_COUNT_1_BIT)
        {
            VkBufferImageCopy region{};
            region.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
            region.imageExtent = { side, side, 1 };
            vkCmdCopyBufferToImage(commands, buffer, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
        else
        {
            // Every sample of every pixel at the wall.
            VkClearDepthStencilValue clear{};
            clear.depth = wall;
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(
                commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        }
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        vmaDestroyBuffer(value.mDevice->allocator(), buffer, memory);
        return depth;
    }

    /// Wall lamps enough for the cluster to take a box.
    constexpr std::uint32_t sCrowd = SceneUtil::sClusterBoundLights;

    /// Lights near a wall in tile zero's far slice.
    GpuSceneVkFixture::Cluster makeWallCluster(bool crowded = true)
    {
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        // The pass runs only past the classic cluster range.
        cluster.mCapDepth = 20.f;
        cluster.mLights.clear();
        const auto add = [&](const osg::Vec3f& position, float radius) {
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(position, 1.f);
            light.mRadius = radius;
            cluster.mLights.push_back(light);
        };
        // A wall lamp, one far behind, one on glass before.
        add({ -14.f, -14.f, -60.f }, 15.f);
        add({ -100.f, -100.f, -500.f }, 100.f);
        add({ -14.f, -14.f, -40.f }, 5.f);
        for (std::uint32_t i = 0; crowded && i < sCrowd; ++i)
            add({ -14.f, -14.f, -55.f }, 8.f);
        return cluster;
    }

    struct BoundRun
    {
        std::vector<SceneUtil::ClusterBound> mBounds;
        /// Groups the indirect dispatch ran, then the tiles.
        std::vector<std::uint32_t> mWork;
    };

    BoundRun runBound(Device& value, Scene& scene, const GpuSceneVkFixture::Cluster& cluster,
        const Vulkan::ImageHandle& depth, bool runs = true)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        value.mRing->begin(0);
        device.uploadClusters(cluster);
        device.mSetStale = true;
        device.bindFrame();
        device.cullClusters(cluster);
        EXPECT_EQ(scene.mScene->boundLights(depth, cluster.mProjection), runs);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::vector<std::uint32_t> words
            = readArena(value, device.mClusterBound, device.mBoundHead + 8 * sizeof(SceneUtil::ClusterBound));
        BoundRun result;
        result.mBounds.resize(8);
        const std::size_t head = static_cast<std::size_t>(device.mBoundHead) / sizeof(std::uint32_t);
        std::memcpy(static_cast<void*>(result.mBounds.data()), &words[head],
            result.mBounds.size() * sizeof(SceneUtil::ClusterBound));
        // The header, four tile hits, then the tile list.
        result.mWork = readArena(value, device.mBoundWork, 12 * sizeof(std::uint32_t));
        return result;
    }

    /// Wall samples in view space, placed as the pass does.
    std::vector<osg::Vec3f> wallSamples(const osg::Matrixd& projection, float wall)
    {
        const osg::Matrixd inverse = osg::Matrixd::inverse(projection * Clockwork::depthCorrection(true));
        std::vector<osg::Vec3f> samples;
        for (int row = 32; row < 64; ++row)
            for (int column = 0; column < 32; ++column)
            {
                const osg::Vec4d clip((column + 0.5) / 32.0 - 1.0, 1.0 - (row + 0.5) / 32.0, wall, 1.0);
                const osg::Vec4d view = clip * inverse;
                samples.emplace_back(static_cast<float>(view.x() / view.w()), static_cast<float>(view.y() / view.w()),
                    static_cast<float>(view.z() / view.w()));
            }
        return samples;
    }

    TEST_F(MWRenderGpuSceneVk, bounds_clusters_by_the_drawn_depth)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageLightBound]);
        const GpuSceneVkFixture::Cluster cluster = makeWallCluster();
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_1_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth);

        // Only tile zero is queued; the pass flags the frame.
        EXPECT_EQ(run.mWork[0], 1u);
        EXPECT_EQ(run.mWork[8], 0u);
        EXPECT_EQ(run.mBounds[0].mRan, 1u);
        const std::vector<osg::Vec3f> samples = wallSamples(cluster.mProjection, wall);
        const SceneUtil::ClusterBound expected = SceneUtil::boundSamples(samples);
        // Tile zero's far slice holds the wall; others hold nothing.
        const SceneUtil::ClusterBound& wallBound = run.mBounds[4];
        for (int axis = 0; axis < 3; ++axis)
        {
            EXPECT_NEAR(wallBound.mMin[axis], expected.mMin[axis], 1e-2f) << axis;
            EXPECT_NEAR(wallBound.mMax[axis], expected.mMax[axis], 1e-2f) << axis;
        }
        EXPECT_EQ(wallBound.mCount, sCrowd + 1);
        for (const std::size_t cell : { 0, 1, 2, 3, 5, 6, 7 })
            EXPECT_EQ(SceneUtil::lightsWalked(run.mBounds[cell], sCrowd + 3, samples.front()), sCrowd + 3) << cell;

        // The whole list stays; the lamps moved first.
        const std::vector<std::uint32_t> grid = readArena(value, device.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
        const std::uint32_t offset = grid[8];
        ASSERT_EQ(grid[9], sCrowd + 3);
        const std::vector<std::uint32_t> list
            = readArena(value, device.mClusterIndex, (std::size_t{ offset } + sCrowd + 3) * sizeof(std::uint32_t));
        std::vector<std::uint32_t> front(list.begin() + offset, list.begin() + offset + sCrowd + 1);
        std::vector<std::uint32_t> back(list.begin() + offset + sCrowd + 1, list.end());
        std::sort(front.begin(), front.end());
        std::sort(back.begin(), back.end());
        EXPECT_EQ(front.front(), 0u);
        EXPECT_EQ(front.back(), sCrowd + 2);
        EXPECT_EQ(back, (std::vector<std::uint32_t>{ 1u, 2u }));
        // Wall points walk the lamps; the glass walks all.
        EXPECT_EQ(SceneUtil::lightsWalked(wallBound, sCrowd + 3, samples.front()), sCrowd + 1);
        EXPECT_EQ(SceneUtil::lightsWalked(wallBound, sCrowd + 3, osg::Vec3f(-14.f, -14.f, -40.f)), sCrowd + 3);
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, queues_no_tile_for_short_lists)
    {
        Device& value = shared();

        Scene scene(value);
        const GpuSceneVkFixture::Cluster cluster = makeWallCluster(false);
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_1_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth);
        // Three lights: no group runs, the frame stays unflagged.
        EXPECT_EQ(run.mWork[0], 0u);
        EXPECT_NE(run.mBounds[0].mRan, 1u);
        const osg::Vec3f point = wallSamples(cluster.mProjection, wall).front();
        for (std::size_t cell = 0; cell < run.mBounds.size(); ++cell)
            EXPECT_EQ(SceneUtil::lightsWalked(run.mBounds[cell], sCrowd + 1, point), sCrowd + 1) << cell;
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, leaves_classic_range_lists_whole)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Cluster cluster = makeWallCluster();
        cluster.mCapDepth = std::numeric_limits<float>::max();
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_1_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth, false);
        EXPECT_NE(run.mBounds[0].mRan, 1u);
        // No record holds the wall; lookups walk whole lists.
        const osg::Vec3f point = wallSamples(cluster.mProjection, wall).front();
        for (std::size_t cell = 0; cell < run.mBounds.size(); ++cell)
            EXPECT_EQ(SceneUtil::lightsWalked(run.mBounds[cell], sCrowd + 3, point), sCrowd + 3) << cell;
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, bounds_clusters_by_every_sample)
    {
        Device& value = shared();
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
        if ((properties.limits.sampledImageDepthSampleCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
            GTEST_SKIP() << "No sampled 4x depth";

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const GpuSceneVkFixture::Device::Stage stage
            = device.depthStage(*scene.mScene, GpuSceneVkFixture::Device::StageLightBound, VK_SAMPLE_COUNT_4_BIT);
        ASSERT_TRUE(device.mRunnable[stage]);
        const GpuSceneVkFixture::Cluster cluster = makeWallCluster();
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_4_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth);

        // The wall fills the view; one cluster takes a box.
        const SceneUtil::ClusterBound& wallBound = run.mBounds[4];
        EXPECT_EQ(wallBound.mCount, sCrowd + 1);
        EXPECT_NEAR(wallBound.mMin.z(), -50.f * (1.f + SceneUtil::sClusterBoundMargin), 1e-2f);
        EXPECT_NEAR(wallBound.mMax.z(), -50.f * (1.f - SceneUtil::sClusterBoundMargin), 1e-2f);
        const osg::Vec3f point = wallSamples(cluster.mProjection, wall).front();
        for (const std::size_t cell : { 0, 1, 2, 3, 5, 6, 7 })
            EXPECT_EQ(SceneUtil::lightsWalked(run.mBounds[cell], sCrowd + 3, point), sCrowd + 3) << cell;
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_capped_wall_lamps)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        constexpr std::uint32_t cap = GpuSceneVkFixture::Device::sFarClusterLights;
        GpuSceneVkFixture::Cluster cluster = makeWallCluster(false);
        cluster.mLights.clear();
        // A dim wall lamp ranks last in the far cluster.
        SceneUtil::PointLight lamp{};
        lamp.mPosition = osg::Vec4f(-14.f, -14.f, -60.f, 1.f);
        lamp.mRadius = 15.f;
        lamp.mDiffuse = osg::Vec4f(0.1f, 0.1f, 0.1f, 1.f);
        cluster.mLights.push_back(lamp);
        // Bright lights behind the wall fill the cap.
        for (std::uint32_t i = 0; i < cap + 4; ++i)
        {
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(-150.f, -150.f, -500.f, 1.f);
            light.mRadius = 100.f;
            light.mDiffuse = osg::Vec4f(osg::Vec3f(10.f, 10.f, 10.f) * static_cast<float>(i + 1), 1.f);
            cluster.mLights.push_back(light);
        }
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_1_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth);

        const std::vector<std::uint32_t> grid = readArena(value, device.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
        const std::uint32_t offset = grid[8];
        ASSERT_EQ(grid[9], cap);
        const std::vector<std::uint32_t> list
            = readArena(value, device.mClusterIndex, (std::size_t{ offset } + cap) * sizeof(std::uint32_t));
        // The wall walks its lamp alone, at full weight.
        const SceneUtil::ClusterBound& wallBound = run.mBounds[4];
        EXPECT_EQ(wallBound.mCount, 1u);
        EXPECT_EQ(list[offset], 0u);
        const osg::Vec3f point = wallSamples(cluster.mProjection, wall).front();
        EXPECT_EQ(SceneUtil::lightsWalked(wallBound, cap, point), 1u);
        // Glass before the wall walks the whole capped list.
        EXPECT_EQ(SceneUtil::lightsWalked(wallBound, cap, osg::Vec3f(-14.f, -14.f, -40.f)), cap);
        std::vector<std::uint32_t> rest(list.begin() + offset + 1, list.end());
        std::sort(rest.begin(), rest.end());
        EXPECT_EQ(std::adjacent_find(rest.begin(), rest.end()), rest.end());
        EXPECT_GT(rest.front(), 0u);
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, lists_negative_lights_apart)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        constexpr std::uint32_t cap = GpuSceneVkFixture::Device::sFarClusterLights;
        GpuSceneVkFixture::Cluster cluster = makeWallCluster(false);
        cluster.mLights.clear();
        // A negative lamp, then a dim one, on the wall.
        SceneUtil::PointLight lamp{};
        lamp.mPosition = osg::Vec4f(-14.f, -14.f, -60.f, 1.f);
        lamp.mRadius = 15.f;
        lamp.mDiffuse = osg::Vec4f(-1.f, -1.f, -1.f, 1.f);
        cluster.mLights.push_back(lamp);
        lamp.mDiffuse = osg::Vec4f(0.1f, 0.1f, 0.1f, 1.f);
        cluster.mLights.push_back(lamp);
        // Bright lights behind the wall cap its cluster.
        for (std::uint32_t i = 0; i < cap + 4; ++i)
        {
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(-150.f, -150.f, -500.f, 1.f);
            light.mRadius = 100.f;
            light.mDiffuse = osg::Vec4f(osg::Vec3f(10.f, 10.f, 10.f) * static_cast<float>(i + 1), 1.f);
            cluster.mLights.push_back(light);
        }
        const float wall = storedDepth(cluster.mProjection, 50.0);
        const Vulkan::ImageHandle depth = makeWallDepth(value, wall, VK_SAMPLE_COUNT_1_BIT);
        const BoundRun run = runBound(value, scene, cluster, depth);

        // The cull's counter, then the negative lamp alone.
        const std::vector<std::uint32_t> counter = readArena(value, device.mLightCounter, 3 * sizeof(std::uint32_t));
        ASSERT_EQ(counter.size(), 3u);
        EXPECT_EQ(counter[1], 1u);
        EXPECT_EQ(counter[2], 0u);
        // Neither the cull nor the bound pass lists it.
        const std::vector<std::uint32_t> grid = readArena(value, device.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
        const std::vector<std::uint32_t> list
            = readArena(value, device.mClusterIndex, std::max(counter[0], 1u) * sizeof(std::uint32_t));
        std::uint32_t listed = 0;
        for (std::size_t cell = 0; cell < 8; ++cell)
            for (std::uint32_t i = 0; i < grid[cell * 2 + 1]; ++i, ++listed)
                EXPECT_NE(list[grid[cell * 2] + i], 0u) << cell << " " << i;
        EXPECT_GT(listed, cap);
        // The wall walks the dim lamp alone.
        EXPECT_EQ(run.mBounds[4].mCount, 1u);
        EXPECT_EQ(list[grid[8]], 1u);
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, empties_the_grid_without_lights)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        ASSERT_EQ(runClusterCull(value, scene, cluster)[1], 1u);

        cluster.mLights.clear();
        const std::vector<std::uint32_t> grid = runClusterCull(value, scene, cluster);
        ASSERT_EQ(grid.size(), 16u);
        for (std::uint32_t cell = 0; cell < 8; ++cell)
            EXPECT_EQ(grid[cell * 2 + 1], 0u) << cell;
    }

    /// The mask fixture's view matrix.
    osg::Matrixd maskView()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0, 0, 0), osg::Vec3d(0, 1, 0), osg::Vec3d(0, 0, 1));
    }

    /// One slot over half the frustum.
    SceneUtil::LocalShadowManager::SlotData maskSlot(int column, float left, float right)
    {
        constexpr float near = 1.f;
        constexpr float depth = 2000.f;
        constexpr float size = 512.f;
        const float width = size * static_cast<float>(Vulkan::Bindings::sShadowColumns);
        const float height = size * 5.f;
        osg::Matrixf toTexture = osg::Matrixf::scale(0.5f, -0.5f, 1.f) * osg::Matrixf::translate(0.5f, 0.5f, 0.f);
        toTexture(2, 2) = 0.5f;
        toTexture(3, 2) = 0.5f;
        const osg::Matrixf cell = osg::Matrixf::scale(size / width, size / height, 1.f)
            * osg::Matrixf::translate(static_cast<float>(column) * size / width, 0.f, 0.f);
        SceneUtil::LocalShadowManager::SlotData slot{};
        slot.mMatrix = osg::Matrixf(maskView())
            * osg::Matrixf::frustum(left * near, right * near, -10.f * near, 10.f * near, near, depth) * toTexture
            * cell;
        const float x = static_cast<float>(column) * size;
        slot.mRect = osg::Vec4f((x + 1.f) / width, 1.f / height, (x + size - 1.f) / width, (size - 1.f) / height);
        slot.mProjection = osg::Vec4f(depth / (depth - near), near * depth / (depth - near), 1.f, 1.f);
        // Reach and volume leave the planes deciding.
        slot.mAnchor = osg::Vec4f(0.f, 0.f, 0.f, 1e6f);
        slot.mVolume = osg::Vec4f(0.f, 0.f, 0.f, 1e6f);
        slot.mWeight = osg::Vec4f(1.f, 0.f, 0.f, 0.f);
        return slot;
    }

    std::vector<std::uint32_t> runSlotMask(
        Device& value, Scene& scene, const GpuSceneVkFixture::Cluster& cluster, float weight)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Clockwork::LocalShadowState local;
        local.mSlots[0] = maskSlot(0, -10.f, -0.2f);
        local.mSlots[1] = maskSlot(1, 0.2f, 10.f);
        local.mSlots[1].mWeight.x() = weight;
        local.mCount = 2;
        value.mRing->begin(0);
        scene.mScene->setLocalShadows(local);
        device.uploadClusters(cluster);
        device.mSetStale = true;
        device.bindFrame();
        device.barrier();
        device.cullClusters(cluster);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const VkDeviceSize head
            = VkDeviceSize{ Vulkan::Bindings::sShadowSlots } * SceneUtil::sSlotPlanes * sizeof(osg::Vec4f);
        const std::vector<std::uint32_t> grid = readArena(value, device.mSlotGrid, head + 8 * sizeof(std::uint32_t));
        return std::vector<std::uint32_t>(grid.end() - 8, grid.end());
    }

    TEST_F(MWRenderGpuSceneVk, masks_the_slots_a_cluster_misses)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSlotMask]);
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        cluster.mViewInverse = osg::Matrixd::inverse(maskView());

        const std::vector<std::uint32_t> grid = runSlotMask(value, scene, cluster, 1.f);
        ASSERT_EQ(grid.size(), 8u);
        for (std::uint32_t cell = 0; cell < 8; ++cell)
            // The left wedge takes the left column.
            EXPECT_EQ(grid[cell], (cell & 1) != 0 ? 1u : 2u) << cell;
    }

    TEST_F(MWRenderGpuSceneVk, masks_a_slot_without_weight)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        cluster.mViewInverse = osg::Matrixd::inverse(maskView());

        // A slot without weight leaves every cluster.
        const std::vector<std::uint32_t> grid = runSlotMask(value, scene, cluster, 0.f);
        ASSERT_EQ(grid.size(), 8u);
        for (std::uint32_t cell = 0; cell < 8; ++cell)
            EXPECT_EQ(grid[cell], (cell & 1) != 0 ? 3u : 2u) << cell;
    }

    TEST_F(MWRenderGpuSceneVk, clears_the_light_counter_per_frame)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const GpuSceneVkFixture::Cluster cluster = makeCluster(1.0, 1.f);
        runClusterCull(value, scene, cluster);
        runClusterCull(value, scene, cluster);
        EXPECT_EQ(readArena(value, device.mLightCounter, sizeof(std::uint32_t)), (std::vector<std::uint32_t>{ 4u }));
    }

    TEST_F(MWRenderGpuSceneVk, rebuilds_the_boxes_when_the_projection_moves)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const GpuSceneVkFixture::Cluster first = makeCluster(1.0, 1.f);
        ASSERT_EQ(runClusterCull(value, scene, first)[1], 1u);

        value.mRing->begin(0);
        device.zero(device.mCluster, 0, 8 * sizeof(SceneUtil::Cluster));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        // The same projection keeps the stale boxes.
        std::fill(device.mCpuClusters.begin(), device.mCpuClusters.end(), SceneUtil::Cluster{});
        EXPECT_EQ(runClusterCull(value, scene, first)[1], 0u);

        const GpuSceneVkFixture::Cluster moved = makeCluster(2.0, 2.f);
        EXPECT_EQ(runClusterCull(value, scene, moved)[1], 1u);
    }

    TEST_F(MWRenderGpuSceneVk, culls_the_reflection_lights_into_their_own_grid)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const GpuSceneVkFixture::Cluster main = makeCluster(1.0, 1.f);
        GpuSceneVkFixture::Cluster reflection = makeCluster(1.0, 1.f);
        // Only the far clusters hold the mirrored light.
        reflection.mLights.front().mPosition = osg::Vec4f(0.f, 0.f, -60.f, 1.f);
        reflection.mLights.push_back(reflection.mLights.front());

        value.mRing->begin(0);
        device.uploadClusters(main);
        device.mSetStale = true;
        device.bindFrame();
        device.cullClusters(main);
        device.cullReflectionLights(reflection, 0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        ASSERT_TRUE(device.mReflectionLights.mReady);

        const std::vector<std::uint32_t> mainGrid
            = readArena(value, device.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
        const std::vector<std::uint32_t> mirrored
            = readArena(value, device.mReflectionLights.mLightGrid, 8 * sizeof(SceneUtil::LightGrid));
        for (std::uint32_t cell = 0; cell < 4; ++cell)
        {
            EXPECT_EQ(mainGrid[cell * 2 + 1], 1u) << cell;
            EXPECT_EQ(mirrored[cell * 2 + 1], 0u) << cell;
        }
        for (std::uint32_t cell = 4; cell < 8; ++cell)
        {
            EXPECT_EQ(mainGrid[cell * 2 + 1], 0u) << cell;
            EXPECT_EQ(mirrored[cell * 2 + 1], 2u) << cell;
        }

        // Another projection cannot share the boxes.
        reflection.mProjection = osg::Matrixd::perspective(90.0, 1.0, 1.0, 100.0);
        value.mRing->begin(1);
        device.cullReflectionLights(reflection, 0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_FALSE(device.mReflectionLights.mReady);
    }

    /// Half the lit floor's side, four units a pixel.
    constexpr float sLampExtent = 256.f;
    constexpr std::uint32_t sLampWidth = 128;

    /// A 128 unit lamp 40 units over the floor's centre.
    SceneUtil::PointLight floorLamp(const osg::Vec4f& colour)
    {
        SceneUtil::PointLight light{};
        light.mPosition = osg::Vec4f(0.f, 0.f, 40.f, 1.f);
        light.mDiffuse = colour;
        light.mAmbient = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        // The fourth word holds the unmultiplied radius.
        light.mSpecular = osg::Vec4f(0.f, 0.f, 0.f, 128.f);
        light.mLinear = 3.f / 128.f;
        light.mRadius = 128.f * 1.75f;
        return light;
    }

    /// A white floor from above, lamps and ambient only.
    ShadowRender renderLampFloor(Device& value, const std::vector<SceneUtil::PointLight>& lamps,
        const osg::Vec4f& ambient = osg::Vec4f(0.2f, 0.2f, 0.2f, 1.f), Shader::ShaderManager::DefineMap defines = {},
        bool perPixel = true, float falloffCap = 4.f)
    {
        defines["physicalFalloff"] = "1";
        Scene scene(value, defines);
        scene.mScene->setMaterialValues({ falloffCap, 0.f, 0.f });
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, perPixel);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*program, 0.f, sLampExtent, nullptr, Mask_Static);
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        osg::Group* const shared = scene.mScene->getNode();
        shared->addChild(floor);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(shared);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setViewport(0, 0, sLampWidth, sLampWidth);
        view->setProjectionMatrixAsOrtho(-sLampExtent, sLampExtent, -sLampExtent, sLampExtent, 1.f, 4000.f);
        const osg::Matrixd eye
            = osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
        view->setViewMatrix(eye);
        view->setCullMask(Mask_Scene | Mask_Static);
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        constexpr unsigned int frame = 2;
        cullFrame(*root, *view, frame - 1);
        cullFrame(*root, *view, frame);
        scene.mScene->sealFrame(frame);

        GpuSceneVkFixture::Cluster cluster;
        cluster.mProjection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 4000.0);
        cluster.mViewInverse = osg::Matrixd::inverse(eye);
        cluster.mScreenRes = osg::Vec2f(static_cast<float>(sLampWidth), static_cast<float>(sLampWidth));
        cluster.mFar = 4000.f;
        cluster.mGrid = osg::Vec3i(1, 1, 1);
        cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
        cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
        for (SceneUtil::PointLight lamp : lamps)
        {
            const osg::Vec3f at = osg::Vec3f(lamp.mPosition.x(), lamp.mPosition.y(), lamp.mPosition.z()) * eye;
            lamp.mPosition = osg::Vec4f(at, 1.f);
            cluster.mLights.push_back(lamp);
        }
        EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, view->getCamera(), cluster));

        const DepthTargets targets = makeTargets(value, sLampWidth, sLampWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->setPrepassCamera(view->getCamera());
        constexpr std::size_t slot = 1;
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::DrawPass main = makeShadowPass(sLampWidth, sLampWidth);
        main.mScene.mSunAmbient = ambient;
        main.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
        main.mScene.mFar = 4000.f;
        main.mScene.mFogStart = 1.e6f;
        main.mScene.mFogEnd = 2.e6f;
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = view->getCamera();
        VkClearColorValue clear{};
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sLampWidth, sLampWidth }, clear, main, false, false);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = sLampWidth;
        result.mHeight = sLampWidth;
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mPixels = readLevel(value, next, targets.mColour, 0, sLampWidth * sLampWidth * 4);
        dropTargets(value, targets);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, shades_both_cluster_formats)
    {
        Device& value = shared();
        for (const bool perPixel : { false, true })
        {
            SCOPED_TRACE(perPixel);
            const SceneUtil::PointLight dark = floorLamp(osg::Vec4f(0.f, 0.f, 0.f, 1.f));
            std::vector<SceneUtil::PointLight> lights(31, dark);
            lights.front() = floorLamp(osg::Vec4f(0.2f, 0.1f, 0.05f, 1.f));
            lights.back() = floorLamp(osg::Vec4f(0.05f, 0.1f, 0.2f, 1.f));
            lights.front().mRadius = lights.back().mRadius = 4096.f;
            lights.front().mSpecular.w() = lights.back().mSpecular.w() = 4096.f;
            const osg::Vec4f ambient(0.2f, 0.2f, 0.2f, 1.f);
            const ShadowRender compact = renderLampFloor(value, lights, ambient, {}, perPixel);
            lights.push_back(dark);
            const ShadowRender ordinary = renderLampFloor(value, lights, ambient, {}, perPixel);
            ASSERT_EQ(compact.mPixels.size(), std::size_t{ sLampWidth } * sLampWidth * 4);
            ASSERT_EQ(ordinary.mPixels.size(), compact.mPixels.size());
            for (std::size_t i = 0; i < compact.mPixels.size(); ++i)
                ASSERT_LE(
                    std::abs(std::to_integer<int>(compact.mPixels[i]) - std::to_integer<int>(ordinary.mPixels[i])), 1)
                    << i;
            const ShadowRender unlit = renderLampFloor(value, {}, ambient, {}, perPixel);
            const std::size_t centre = (std::size_t{ sLampWidth } / 2 * sLampWidth + sLampWidth / 2) * 4;
            for (const std::size_t channel : { 0u, 2u })
                EXPECT_GT(std::to_integer<int>(compact.mPixels[centre + channel]),
                    std::to_integer<int>(unlit.mPixels[centre + channel]));
        }
    }

    /// A pixel's colour on the row through the lamp.
    std::array<int, 3> lampPixel(const ShadowRender& frame, std::size_t column)
    {
        const std::size_t index = (std::size_t{ sLampWidth } / 2 * sLampWidth + column) * 4;
        return { std::to_integer<int>(frame.mPixels[index]), std::to_integer<int>(frame.mPixels[index + 1]),
            std::to_integer<int>(frame.mPixels[index + 2]) };
    }

    float pixelLuminance(const std::array<int, 3>& pixel)
    {
        return 0.2126f * pixel[0] + 0.7152f * pixel[1] + 0.0722f * pixel[2];
    }

    /// Columns out from the lamp under half its own light.
    int darkenedReach(const ShadowRender& lit, const ShadowRender& darkened)
    {
        int reach = 0;
        for (std::size_t column = sLampWidth / 2; column < sLampWidth; ++column)
            if (pixelLuminance(lampPixel(darkened, column)) < 0.5f * pixelLuminance(lampPixel(lit, column)))
                reach = static_cast<int>(column - sLampWidth / 2);
        return reach;
    }

    TEST_F(MWRenderGpuSceneVk, darkens_a_warm_light_without_a_hue_shift)
    {
        Device& value = shared();

        const osg::Vec4f negative(-1.f, -1.f, -1.f, 1.f);
        const osg::Vec4f orange(0.65f, 0.37f, 0.11f, 1.f);
        const float luminance = 0.2126f * orange.r() + 0.7152f * orange.g() + 0.0722f * orange.b();
        const osg::Vec4f neutral(luminance, luminance, luminance, 1.f);
        const ShadowRender warm = renderLampFloor(value, { floorLamp(orange) });
        const ShadowRender warmDark = renderLampFloor(value, { floorLamp(orange), floorLamp(negative) });
        const ShadowRender grey = renderLampFloor(value, { floorLamp(neutral) });
        const ShadowRender greyDark = renderLampFloor(value, { floorLamp(neutral), floorLamp(negative) });
        for (const ShadowRender* frame : { &warm, &warmDark, &grey, &greyDark })
            ASSERT_EQ(frame->mPixels.size(), std::size_t{ sLampWidth } * sLampWidth * 4);
        // Past the lamps the floor shows the ambient.
        EXPECT_NEAR(lampPixel(warmDark, sLampWidth - 1)[0], 51, 2);

        int compared = 0;
        for (std::size_t column = sLampWidth / 2; column < sLampWidth; ++column)
        {
            SCOPED_TRACE(column);
            const std::array<int, 3> lit = lampPixel(warm, column);
            const std::array<int, 3> pixel = lampPixel(warmDark, column);
            // One level of rounding may leave red alone.
            EXPECT_FALSE(pixel[0] > 2 && pixel[1] == 0 && pixel[2] == 0);
            if (pixel[0] < 16 || std::max({ lit[0], lit[1], lit[2] }) >= 250)
                continue;
            ++compared;
            // The pool's hue lies between the lamp's and the floor's.
            const float green = static_cast<float>(pixel[1]) / pixel[0];
            const float blue = static_cast<float>(pixel[2]) / pixel[0];
            EXPECT_GE(green, orange.g() / orange.r() - 0.1f);
            EXPECT_LE(green, static_cast<float>(lit[1]) / lit[0] + 0.1f);
            EXPECT_GE(blue, orange.b() / orange.r() - 0.1f);
            EXPECT_LE(blue, static_cast<float>(lit[2]) / lit[0] + 0.1f);
        }
        EXPECT_GE(compared, 4);
        // Lamps of one luminance lose the same light.
        const int reach = darkenedReach(grey, greyDark);
        EXPECT_GT(reach, 8);
        EXPECT_NEAR(darkenedReach(warm, warmDark), reach, 2);
    }

    TEST_F(MWRenderGpuSceneVk, negative_lights_take_ambient)
    {
        Device& value = shared();

        // A cool ambient shows any hue shift.
        const osg::Vec4f ambient(0.1f, 0.2f, 0.3f, 1.f);
        const osg::Vec4f negative(-1.f, -1.f, -1.f, 1.f);
        const osg::Vec4f orange(0.65f, 0.37f, 0.11f, 1.f);
        const ShadowRender lit = renderLampFloor(value, { floorLamp(orange) }, ambient);
        const ShadowRender pool = renderLampFloor(value, { floorLamp(negative) }, ambient);
        const ShadowRender both = renderLampFloor(value, { floorLamp(orange), floorLamp(negative) }, ambient);
        for (const ShadowRender* frame : { &lit, &pool, &both })
            ASSERT_EQ(frame->mPixels.size(), std::size_t{ sLampWidth } * sLampWidth * 4);
        // Outside the lamps' radius the floor shows only ambient.
        const std::array<int, 3> flat = lampPixel(pool, sLampWidth - 1);
        EXPECT_NEAR(flat[2], 77, 2);

        int black = 0;
        int dimmed = 0;
        for (std::size_t column = sLampWidth / 2; column < sLampWidth; ++column)
        {
            SCOPED_TRACE(column);
            const std::array<int, 3> lamp = lampPixel(lit, column);
            const std::array<int, 3> shade = lampPixel(pool, column);
            const std::array<int, 3> pixel = lampPixel(both, column);
            if (std::max({ lamp[0], lamp[1], lamp[2] }) >= 250)
                continue;
            // The lamp's direct light still shows inside the pool.
            for (std::size_t channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(pixel[channel], lamp[channel] - flat[channel] + shade[channel], 3) << channel;
            if (std::max({ shade[0], shade[1], shade[2] }) <= 1)
                ++black;
            else if (shade[2] >= 16 && shade[2] < flat[2] - 4)
            {
                ++dimmed;
                // The ambient left keeps its hue.
                EXPECT_NEAR(static_cast<float>(shade[0]) / shade[2], static_cast<float>(flat[0]) / flat[2], 0.1f);
                EXPECT_NEAR(static_cast<float>(shade[1]) / shade[2], static_cast<float>(flat[1]) / flat[2], 0.1f);
            }
        }
        EXPECT_GE(black, 4);
        EXPECT_GE(dimmed, 4);
    }

    TEST_F(MWRenderGpuSceneVk, follows_the_falloff_cap)
    {
        Device& value = shared();

        // A dim lamp keeps the capped core below white.
        const osg::Vec4f grey(0.2f, 0.2f, 0.2f, 1.f);
        const osg::Vec4f black(0.f, 0.f, 0.f, 1.f);
        const ShadowRender full = renderLampFloor(value, { floorLamp(grey) }, black);
        const ShadowRender halved = renderLampFloor(value, { floorLamp(grey) }, black, {}, true, 2.f);
        for (const ShadowRender* frame : { &full, &halved })
            ASSERT_EQ(frame->mPixels.size(), std::size_t{ sLampWidth } * sLampWidth * 4);
        // Under the lamp the cap sets the brightness.
        const float core = pixelLuminance(lampPixel(full, sLampWidth / 2));
        EXPECT_NEAR(core, 0.8f * 255.f, 6.f);
        EXPECT_NEAR(pixelLuminance(lampPixel(halved, sLampWidth / 2)), core / 2.f, 3.f);
        // Past both cores the pool is the same.
        const std::size_t pool = sLampWidth / 2 + 24;
        EXPECT_GT(pixelLuminance(lampPixel(full, pool)), 8.f);
        EXPECT_NEAR(pixelLuminance(lampPixel(halved, pool)), pixelLuminance(lampPixel(full, pool)), 1.f);
    }
}
