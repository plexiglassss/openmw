#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/misc/osguservalues.hpp>
#include <components/nifosg/particle.hpp>
#include <components/sceneutil/material.hpp>
#include <components/settings/classic.hpp>
#include <components/settings/shading.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcache.hpp>
#include <components/terrain/terraindrawable.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Matrixf>
#include <osg/Program>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// The farthest of two reversed depths.
    float mergeDepth(float left, float right)
    {
        return std::min(left, right);
    }

    /// gpuscene_downsample.comp's reduction, on the host.
    std::vector<float> reduceLevel(
        const std::vector<float>& source, std::uint32_t sourceWidth, std::uint32_t sourceHeight)
    {
        const std::uint32_t width = std::max(sourceWidth / 2, 1u);
        const std::uint32_t height = std::max(sourceHeight / 2, 1u);
        std::vector<float> result(std::size_t{ width } * height, 1.f);
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 0; column < width; ++column)
            {
                const std::uint32_t spanX = column == width - 1 && (sourceWidth & 1) != 0 ? 2 : 1;
                const std::uint32_t spanY = row == height - 1 && (sourceHeight & 1) != 0 ? 2 : 1;
                float depth = 1.f;
                for (std::uint32_t y = 0; y <= spanY; ++y)
                    for (std::uint32_t x = 0; x <= spanX; ++x)
                    {
                        const std::uint32_t sampleX = std::min(column * 2 + x, sourceWidth - 1);
                        const std::uint32_t sampleY = std::min(row * 2 + y, sourceHeight - 1);
                        depth = mergeDepth(depth, source[std::size_t{ sampleY } * sourceWidth + sampleX]);
                    }
                result[std::size_t{ row } * width + column] = depth;
            }
        return result;
    }

    void uploadDepth(Device& value, const Vulkan::ImageHandle& depth, const std::vector<float>& pixels)
    {
        const VkDeviceSize bytes = pixels.size() * sizeof(float);
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        Vulkan::check(vmaCreateBuffer(value.mDevice->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped),
            "vmaCreateBuffer");
        std::memcpy(mapped.pMappedData, pixels.data(), bytes);
        Vulkan::check(vmaFlushAllocation(value.mDevice->allocator(), memory, 0, bytes), "vmaFlushAllocation");

        const VkCommandBuffer commands = value.mRing->commands();
        const VkImageAspectFlags aspects = Vulkan::depthAspects(depth.mFormat);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, aspects);
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
        region.imageExtent = { depth.mWidth, depth.mHeight, 1 };
        VkCopyBufferToImageInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
        copy.srcBuffer = buffer;
        copy.dstImage = depth.mImage;
        copy.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyBufferToImage(commands, &copy);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, aspects);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        vmaDestroyBuffer(value.mDevice->allocator(), buffer, memory);
    }

    constexpr std::uint32_t sOcclusionDepth = 64;

    /// One box in clip space.
    GpuSceneVkFixture::Instance makeClipBox(const osg::Vec3f& centre, float half, std::uint32_t batch)
    {
        GpuSceneVkFixture::Instance record{};
        record.mRows[0][0] = 1;
        record.mRows[1][1] = 1;
        record.mRows[2][2] = 1;
        record.mBounds[0] = centre.x();
        record.mBounds[1] = centre.y();
        record.mBounds[2] = centre.z();
        record.mBounds[3] = half;
        record.mMeta[0] = batch;
        record.mMeta[2] = 1;
        return record;
    }

    GpuSceneVkFixture::Occlusion makeClipOcclusion(const osg::Vec3f& centre, const osg::Vec3f& half)
    {
        GpuSceneVkFixture::Occlusion record{};
        for (int axis = 0; axis < 3; ++axis)
        {
            record.mMin[axis] = centre[axis] - half[axis];
            record.mMax[axis] = centre[axis] + half[axis];
        }
        return record;
    }

    /// The reversed depth the occlusion matrix carries.
    osg::Matrixd reversedDepth()
    {
        osg::Matrixd matrix;
        matrix(2, 2) = -0.5;
        matrix(3, 2) = 0.5;
        return matrix;
    }

    /// A view that tests through identity clip.
    GpuSceneVkFixture::View makeOcclusionView()
    {
        GpuSceneVkFixture::View view{};
        view.mMeta[1] = 1;
        // Nothing projects to the occluder size.
        view.mPixelSizeVector = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        const osg::Matrixf clip(reversedDepth());
        for (int column = 0; column < 4; ++column)
            view.mViewProj[column] = osg::Vec4f(clip(column, 0), clip(column, 1), clip(column, 2), clip(column, 3));
        return view;
    }

    /// One seeded frame over a known depth.
    std::uint32_t occludedCount(Device& value, Scene& scene, const std::vector<float>& pixels,
        const std::vector<osg::Vec3f>& centres, const osg::Vec3f& half, VkFormat format = VK_FORMAT_D32_SFLOAT,
        const osg::Matrixf* viewProj = nullptr)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = Vulkan::depthAspects(format);
        options.mWidth = sOcclusionDepth;
        options.mHeight = sOcclusionDepth;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "occlusion test depth");
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);

        std::vector<GpuSceneVkFixture::Instance> instances;
        std::vector<GpuSceneVkFixture::Occlusion> boxes;
        for (const osg::Vec3f& centre : centres)
        {
            instances.push_back(makeClipBox(centre, 0.3f, 0));
            boxes.push_back(makeClipOcclusion(centre, half));
        }
        std::vector<GpuSceneVkFixture::View> views{ makeOcclusionView() };
        if (viewProj != nullptr)
            for (int column = 0; column < 4; ++column)
                views[0].mViewProj[column] = osg::Vec4f(
                    (*viewProj)(column, 0), (*viewProj)(column, 1), (*viewProj)(column, 2), (*viewProj)(column, 3));
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        const std::uint32_t count = static_cast<std::uint32_t>(instances.size());

        scene.mScene->setOcclusionEnabled(true);
        scene.mScene->resizeDepthPyramid(depth);
        value.mRing->begin(1);
        device.prepareImages();
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = count;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        EXPECT_TRUE(device.grow(device.mVertex, 64));
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, boxes.data(), boxes.size() * sizeof(boxes[0]));
        EXPECT_TRUE(
            GpuSceneVkFixture::dispatch(*scene.mScene, views, count, placements, 0, GpuSceneVkFixture::Pass::Seed));
        EXPECT_TRUE(scene.mScene->buildPyramid(depth));
        scene.mScene->resolveOcclusion(true);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
        EXPECT_EQ(counts.size(), 1u);
        return counts.empty() ? 0 : counts[0];
    }

    /// Checks each pyramid level, read back or captured.
    void checkPyramid(
        std::uint32_t sourceWidth, std::uint32_t sourceHeight, std::size_t step, std::size_t period, bool capture)
    {
        Device& value = shared();

        // The engine compiles the reversed arm.
        Scene scene(value, { { "reverseZ", "1" } });
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = sourceWidth;
        options.mHeight = sourceHeight;
        const Vulkan::ImageHandle depth
            = Vulkan::createTarget(*value.mDevice, options, capture ? "pyramid capture depth" : "pyramid test depth");

        std::vector<float> pixels(std::size_t{ sourceWidth } * sourceHeight);
        for (std::size_t index = 0; index < pixels.size(); ++index)
            pixels[index] = static_cast<float>((index * step) % period) / static_cast<float>(period);
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);

        scene.mScene->resizeDepthPyramid(depth);
        if (capture)
        {
            // Only an armed build keeps its levels.
            EXPECT_TRUE(scene.mScene->takePyramid().empty());
            scene.mScene->wantPyramid();
        }
        value.mRing->begin(1);
        ASSERT_TRUE(scene.mScene->buildPyramid(depth));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<Clockwork::PyramidLevel> levels;
        if (capture)
        {
            scene.mScene->readPyramid();
            levels = scene.mScene->takePyramid();
            ASSERT_EQ(levels.size(), device.mPyramid.mLevels);
        }
        else
        {
            EXPECT_EQ(device.mPyramid.mWidth, sourceWidth / 2);
            EXPECT_EQ(device.mPyramid.mHeight, sourceHeight / 2);
            EXPECT_EQ(device.mPyramid.mLevels, 5u);
            EXPECT_EQ(device.mPyramidViews.size(), device.mPyramid.mLevels);
        }

        std::vector<float> expected = pixels;
        std::uint32_t width = sourceWidth;
        std::uint32_t height = sourceHeight;
        for (std::uint32_t level = 0; level < device.mPyramid.mLevels; ++level)
        {
            SCOPED_TRACE(level);
            expected = reduceLevel(expected, width, height);
            width = std::max(width / 2, 1u);
            height = std::max(height / 2, 1u);
            if (capture)
            {
                EXPECT_EQ(levels[level].mWidth, width);
                EXPECT_EQ(levels[level].mHeight, height);
            }
            const std::vector<std::byte> read = capture
                ? levels[level].mDepth
                : readLevel(
                    value, 0, device.mPyramid, level, static_cast<std::uint32_t>(expected.size() * sizeof(float)));
            ASSERT_EQ(read.size(), expected.size() * sizeof(float));
            std::vector<float> actual(expected.size());
            std::memcpy(actual.data(), read.data(), read.size());
            EXPECT_EQ(actual, expected);
        }
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_pyramid_for_a_capture)
    {
        checkPyramid(24, 16, 11, 97, true);
    }

    TEST_F(MWRenderGpuSceneVk, hides_boxes_behind_this_depth)
    {
        Device& value = shared();

        // The engine compiles the reversed arm.
        Scene scene(value, { { "reverseZ", "1" } });
        // A wall over the upper half.
        std::vector<float> pixels(std::size_t{ sOcclusionDepth } * sOcclusionDepth, 0.f);
        std::fill(pixels.begin(), pixels.begin() + pixels.size() / 2, 0.8f);

        const std::vector<osg::Vec3f> centres{
            osg::Vec3f(0.f, 0.5f, 0.5f),
            osg::Vec3f(0.f, -0.5f, 0.5f),
            osg::Vec3f(0.f, 0.5f, -0.8f),
        };
        // The wall hides the upper box.
        EXPECT_EQ(occludedCount(value, scene, pixels, centres, osg::Vec3f(0.3f, 0.2f, 0.1f)), 2u);
        // Seeded, tested and hidden.
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        EXPECT_EQ(device.mOccluded[0], 0u);
        EXPECT_EQ(device.mOccluded[1], 3u);
        EXPECT_EQ(device.mOccluded[2], 1u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_a_box_just_before_a_far_wall)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" } });
        constexpr double near = 1.0;
        constexpr double far = 81920.0;
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, 1.0, near, far);
        const osg::Matrixf viewProj(projection * reversedDepth());
        std::uint32_t visible = 0;
        for (const double distance : { 8192.0, 12288.0, 16384.0, 24576.0, 32768.0 })
        {
            SCOPED_TRACE(distance);
            // The wall's reversed depth, folded in double.
            const osg::Vec4d wall = osg::Vec4d(0.0, 0.0, -distance, 1.0) * projection;
            const float depth = static_cast<float>(1.0 - (wall.z() / wall.w() * 0.5 + 0.5));
            const std::vector<float> pixels(std::size_t{ sOcclusionDepth } * sOcclusionDepth, depth);
            // The box's front face stands two units before it.
            const osg::Vec3f centre(0.f, 0.f, static_cast<float>(-(distance - 2.5)));
            visible += occludedCount(
                value, scene, pixels, { centre }, osg::Vec3f(4.f, 4.f, 0.5f), VK_FORMAT_D32_SFLOAT, &viewProj);
            // Far behind it, the box hides.
            const osg::Vec3f behind(0.f, 0.f, static_cast<float>(-(distance * 1.1)));
            EXPECT_EQ(occludedCount(value, scene, pixels, { behind }, osg::Vec3f(4.f, 4.f, 0.5f), VK_FORMAT_D32_SFLOAT,
                          &viewProj),
                0u);
        }
        EXPECT_EQ(visible, 5u);
    }

    TEST_F(MWRenderGpuSceneVk, hides_boxes_behind_a_stencil_depth)
    {
        Device& value = shared();

        // The engine compiles the reversed arm.
        Scene scene(value, { { "reverseZ", "1" } });
        // A wall over the upper half.
        std::vector<float> pixels(std::size_t{ sOcclusionDepth } * sOcclusionDepth, 0.f);
        std::fill(pixels.begin(), pixels.begin() + pixels.size() / 2, 0.8f);

        const std::vector<osg::Vec3f> centres{
            osg::Vec3f(0.f, 0.5f, 0.5f),
            osg::Vec3f(0.f, -0.5f, 0.5f),
            osg::Vec3f(0.f, 0.5f, -0.8f),
        };
        // POTI scenes carry stencil here.
        EXPECT_EQ(
            occludedCount(value, scene, pixels, centres, osg::Vec3f(0.3f, 0.2f, 0.1f), VK_FORMAT_D32_SFLOAT_S8_UINT),
            2u);
        // GPU-assisted validation misreads this D32S8 upload (pRegions-07931).
    }

    TEST_F(MWRenderGpuSceneVk, keeps_boxes_seen_through_a_gap)
    {
        Device& value = shared();

        // The engine compiles the reversed arm.
        Scene scene(value, { { "reverseZ", "1" } });
        // A wall with one square hole.
        std::vector<float> pixels(std::size_t{ sOcclusionDepth } * sOcclusionDepth, 0.8f);
        for (std::uint32_t row = 24; row < 32; ++row)
            for (std::uint32_t column = 24; column < 32; ++column)
                pixels[std::size_t{ row } * sOcclusionDepth + column] = 0.f;

        const std::vector<osg::Vec3f> centres{
            osg::Vec3f(-0.13f, 0.13f, 0.5f),
            osg::Vec3f(0.13f, 0.13f, 0.5f),
        };
        EXPECT_EQ(occludedCount(value, scene, pixels, centres, osg::Vec3f(0.09f, 0.09f, 0.1f)), 1u);
    }

    /// A cascade whose casters sweep along clip z.
    GpuSceneVkFixture::View makeReceiverView(std::uint32_t cascade, float reaches, float margin)
    {
        GpuSceneVkFixture::View view{};
        view.mMeta[1] = 2u | (cascade << 2) | (8u << 8);
        const osg::Matrixf reach = osg::Matrixf::scale(reaches, reaches, 1.f);
        for (int column = 0; column < 4; ++column)
            view.mViewProj[column] = osg::Vec4f(reach(column, 0), reach(column, 1), reach(column, 2), reach(column, 3));
        view.mSweep = osg::Vec4f(0.f, 0.f, 1.f, 0.f);
        view.mReceivers = osg::Vec4f(1.e30f, 1.f, margin, margin);
        return view;
    }

    /// A wall over the left half, nothing behind the right.
    std::vector<float> leftWall()
    {
        std::vector<float> pixels(std::size_t{ sOcclusionDepth } * sOcclusionDepth, 0.f);
        for (std::uint32_t row = 0; row < sOcclusionDepth; ++row)
            std::fill_n(pixels.begin() + std::size_t{ row } * sOcclusionDepth, sOcclusionDepth / 2, 0.8f);
        return pixels;
    }

    /// Draw counts per view after one resolved frame.
    std::vector<std::uint32_t> drawnCasters(Device& value, Scene& scene, const std::vector<float>& pixels,
        const std::vector<GpuSceneVkFixture::View>& views, const std::vector<osg::Vec3f>& centres,
        const osg::Vec3f& half, float radius)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = sOcclusionDepth;
        options.mHeight = sOcclusionDepth;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "receiver test depth");
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);

        std::vector<GpuSceneVkFixture::Instance> instances;
        std::vector<GpuSceneVkFixture::Occlusion> boxes;
        for (const osg::Vec3f& centre : centres)
        {
            instances.push_back(makeClipBox(centre, radius, 0));
            boxes.push_back(makeClipOcclusion(centre, half));
        }
        std::vector<GpuSceneVkFixture::Placement> placements(views.size());
        for (GpuSceneVkFixture::Placement& placement : placements)
            placement.mMeta[0] = 1;
        const auto count = static_cast<std::uint32_t>(instances.size());
        scene.mScene->setOcclusionEnabled(true);
        scene.mScene->resizeDepthPyramid(depth);
        value.mRing->begin(1);
        device.prepareImages();
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = count;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        EXPECT_TRUE(device.grow(device.mVertex, 64));
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, boxes.data(), boxes.size() * sizeof(boxes[0]));
        EXPECT_TRUE(
            GpuSceneVkFixture::dispatch(*scene.mScene, views, count, placements, 0, GpuSceneVkFixture::Pass::Seed));
        EXPECT_TRUE(scene.mScene->buildPyramid(depth));
        scene.mScene->resolveOcclusion(true);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
        EXPECT_EQ(counts.size(), views.size());
        counts.resize(views.size());
        return counts;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_filtered_shadow_casters)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" } });
        const std::vector<osg::Vec3f> centres{
            osg::Vec3f(-0.6f, 0.f, -0.2f),
            osg::Vec3f(-0.1f, 0.f, -0.2f),
            osg::Vec3f(0.5f, 0.f, -0.2f),
        };
        std::vector<GpuSceneVkFixture::View> views{ makeOcclusionView() };
        // The main view's near and far planes end the sweep.
        views[0].mPlanes[0] = osg::Vec4f(0.f, 0.f, 1.f, 1.f);
        views[0].mPlanes[1] = osg::Vec4f(0.f, 0.f, -1.f, 1.f);
        views[0].mMeta[0] = 2;
        // Fine texels, coarse texels, fine with the fog's margin.
        views.push_back(makeReceiverView(0, 100.f, 0.f));
        views.push_back(makeReceiverView(1, 10.f, 0.f));
        views.push_back(makeReceiverView(2, 100.f, 0.1f));
        const std::vector<std::uint32_t> counts
            = drawnCasters(value, scene, leftWall(), views, centres, osg::Vec3f(0.05f, 0.05f, 0.1f), 0.3f);

        // The edge caster's filter reaches past the wall's edge.
        EXPECT_EQ(counts[1], 1u);
        EXPECT_EQ(counts[2], 2u);
        EXPECT_EQ(counts[3], 2u);
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        for (std::uint32_t cascade = 0; cascade < 3; ++cascade)
        {
            EXPECT_EQ(device.mOccluded[3 + cascade], 3u) << cascade;
            EXPECT_EQ(device.mOccluded[3 + Vulkan::Bindings::sShadowCascades + cascade], cascade == 0 ? 2u : 1u)
                << cascade;
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_casters_the_search_reaches)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" } });
        // Camera and cascade both span 128 units.
        constexpr float extent = 64.f;
        const osg::Matrixf scale = osg::Matrixf::scale(1.f / extent, 1.f / extent, 1.f / extent);
        const osg::Matrixf camera = scale * osg::Matrixf(reversedDepth());
        GpuSceneVkFixture::View main = makeOcclusionView();
        for (int column = 0; column < 4; ++column)
            main.mViewProj[column]
                = osg::Vec4f(camera(column, 0), camera(column, 1), camera(column, 2), camera(column, 3));
        main.mPlanes[0] = osg::Vec4f(0.f, 0.f, 1.f, extent);
        main.mPlanes[1] = osg::Vec4f(0.f, 0.f, -1.f, extent);
        main.mMeta[0] = 2;
        // Texels of an eighth of a unit; light along +z.
        GpuSceneVkFixture::Device::SunCaster caster;
        caster.mView = 1;
        caster.mClip = osg::Matrixd(scale);
        caster.mLight = osg::Vec3d(0.0, 0.0, 1.0);
        caster.mTexels = 1024.f;
        // Past the texel pad, past the reach, in the open.
        const std::vector<osg::Vec3f> centres{
            osg::Vec3f(-5.5f, 0.f, 0.f),
            osg::Vec3f(-30.f, 0.f, 0.f),
            osg::Vec3f(20.f, 0.f, 0.f),
        };
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCascadeNormalOffset = 0.f;
        std::array<std::uint32_t, 2> kept{};
        for (std::size_t softness = 0; softness < kept.size(); ++softness)
        {
            // The softness setting scales the world reach.
            device.mCascadeSoftness = static_cast<float>(softness);
            std::vector<GpuSceneVkFixture::View> views{ main, GpuSceneVkFixture::View{} };
            device.flagReceivers(views, std::span(&caster, 1), osg::Vec3d());
            kept[softness]
                = drawnCasters(value, scene, leftWall(), views, centres, osg::Vec3f(0.5f, 0.5f, 0.5f), 1.f)[1];
        }

        // Only the search's world reach keeps the edge caster.
        EXPECT_EQ(kept[1], 2u);
        EXPECT_EQ(kept[0], 1u);
    }

    TEST_F(MWRenderGpuSceneVk, builds_the_depth_pyramid)
    {
        checkPyramid(37, 23, 37, 101, false);
    }

    /// The water rectangle over this depth, plane in clip space.
    std::array<std::uint32_t, 4> boundWater(
        std::uint32_t width, std::uint32_t height, const std::vector<float>& pixels, const osg::Vec4f& plane)
    {
        Device& value = shared();
        Scene scene(value, { { "reverseZ", "1" } });
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = width;
        options.mHeight = height;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "water rectangle depth");
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);

        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        for (GpuSceneVkFixture::Arena& arena : device.mWaterRects)
            arena.mHost = true;
        scene.mScene->resizeDepthPyramid(depth);
        value.mRing->begin(1);
        EXPECT_TRUE(scene.mScene->buildPyramid(depth));
        EXPECT_TRUE(device.boundWater(plane));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::span<const std::uint32_t> bounds
            = mapArena<std::uint32_t>(value, device.mWaterRects[device.mSlotIndex], 0, 4);
        std::array<std::uint32_t, 4> result{};
        std::copy(bounds.begin(), bounds.end(), result.begin());
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
        return result;
    }

    /// Near occluders fill the left half; the right stays open.
    std::vector<float> halfOccluded(std::uint32_t width, std::uint32_t height)
    {
        std::vector<float> pixels(std::size_t{ width } * height, 0.1f);
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 0; column < width / 2; ++column)
                pixels[std::size_t{ row } * width + column] = 0.9f;
        return pixels;
    }

    TEST_F(MWRenderGpuSceneVk, clears_the_pyramid_once_hi_z_stops)
    {
        Device& value = shared();
        Scene scene(value, { { "reverseZ", "1" } });
        constexpr std::uint32_t size = 64;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "pyramid clear depth");
        value.mRing->begin(0);
        uploadDepth(value, depth, halfOccluded(size, size));

        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        scene.mScene->resizeDepthPyramid(depth);
        const auto record = [&](unsigned int frame, bool build) {
            value.mRing->begin(frame % 2);
            scene.mScene->recordFrame(frame, frame % 2, false);
            if (build)
            {
                EXPECT_TRUE(scene.mScene->buildPyramid(depth));
            }
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        };
        // The first frame clears the pyramid before binding it.
        record(1, false);
        EXPECT_TRUE(device.mPyramidClear);
        EXPECT_FALSE(device.mPyramidFresh);
        record(2, true);
        EXPECT_FALSE(device.mPyramidClear);
        // The next frame without Hi-Z zeroes it once.
        record(3, false);
        EXPECT_TRUE(device.mPyramidClear);
        record(4, false);
        EXPECT_TRUE(device.mPyramidClear);
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, bounds_the_water_the_occluders_leave)
    {
        // Level three of 128 pixels is eight tiles a side.
        constexpr std::uint32_t size = 128;
        const std::vector<float> pixels = halfOccluded(size, size);
        const auto step = [](float tiles) { return static_cast<std::uint32_t>(tiles / 8.f * 65535.f); };

        // Depth 0.5 everywhere: water shows on the open half only.
        const std::array<std::uint32_t, 4> flat = boundWater(size, size, pixels, osg::Vec4f(0.f, 0.f, 1.f, -0.5f));
        EXPECT_EQ(flat, (std::array<std::uint32_t, 4>{ step(3.f), 0, 65535, 65535 }));

        // Depth 0.25 + 0.4 y: tile rows 0-5 pass 0.1.
        const std::array<std::uint32_t, 4> sloped = boundWater(size, size, pixels, osg::Vec4f(0.f, -0.4f, 1.f, -0.25f));
        EXPECT_EQ(sloped, (std::array<std::uint32_t, 4>{ step(3.f), 0, 65535, step(7.f) + 1 }));

        // Water behind every occluder leaves the bounds empty.
        const std::array<std::uint32_t, 4> hidden = boundWater(size, size, pixels, osg::Vec4f(0.f, 0.f, 1.f, -0.05f));
        EXPECT_GT(hidden[0], hidden[2]);
        EXPECT_GT(hidden[1], hidden[3]);
    }

    /// The stamped depth of one reflection target.
    std::vector<float> stampDepth(std::uint32_t width, std::uint32_t height, const std::array<std::uint32_t, 4>& bounds)
    {
        Device& value = shared();
        Scene scene(value, { { "reverseZ", "1" } });
        constexpr VkFormat colourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        constexpr VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;
        EXPECT_TRUE(scene.mScene->prepareStamp(colourFormat, depthFormat));

        Vulkan::TargetOptions colourOptions;
        colourOptions.mFormat = colourFormat;
        colourOptions.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        colourOptions.mWidth = width;
        colourOptions.mHeight = height;
        const Vulkan::ImageHandle colour = Vulkan::createTarget(*value.mDevice, colourOptions, "stamp colour");
        Vulkan::TargetOptions depthOptions = colourOptions;
        depthOptions.mFormat = depthFormat;
        depthOptions.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        depthOptions.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, depthOptions, "stamp depth");

        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        value.mRing->begin(0);
        GpuSceneVkFixture::Arena& rect = device.mWaterRects[device.mSlotIndex];
        rect.mHost = true;
        EXPECT_TRUE(device.grow(rect, 16, 16, false));
        std::memcpy(rect.mMapped, bounds.data(), sizeof(bounds));
        Vulkan::check(
            vmaFlushAllocation(value.mDevice->allocator(), rect.mMemory, 0, sizeof(bounds)), "vmaFlushAllocation");
        device.mWaterFrame = GpuSceneVkFixture::dispatchFrame(*scene.mScene);

        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, colour.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_ASPECT_COLOR_BIT);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderingAttachmentInfo colourAttachment{};
        colourAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colourAttachment.imageView = colour.mView;
        colourAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colourAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colourAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depthAttachment{};
        depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAttachment.imageView = depth.mView;
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.clearValue.depthStencil.depth = 0;
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea = { { 0, 0 }, { width, height } };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colourAttachment;
        rendering.pDepthAttachment = &depthAttachment;
        value.mDevice->commands().beginRendering(commands, &rendering);
        scene.mScene->stampReflection(width, height);
        value.mDevice->commands().endRendering(commands);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const auto bytes = static_cast<std::uint32_t>(std::size_t{ width } * height * sizeof(float));
        const std::vector<std::byte> read = readLevel(
            value, 1, depth, 0, bytes, VK_IMAGE_ASPECT_DEPTH_BIT, 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        std::vector<float> result(std::size_t{ width } * height);
        std::memcpy(result.data(), read.data(), std::min(read.size(), result.size() * sizeof(float)));
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
        Vulkan::destroyTarget(*value.mDevice, colour);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, stamps_the_reflection_beyond_the_water_reach)
    {
        constexpr std::uint32_t width = 400;
        constexpr std::uint32_t height = 200;
        const auto step = [](float uv) { return static_cast<std::uint32_t>(uv * 65535.f); };
        // Kept: x 0.4-0.6, y 0.3-0.5, plus the reach.
        const std::vector<float> stamped
            = stampDepth(width, height, { step(0.4f), step(0.3f), step(0.6f), step(0.5f) });
        ASSERT_EQ(stamped.size(), std::size_t{ width } * height);
        const auto at = [&](float x, float y) {
            return stamped[static_cast<std::size_t>(y * height) * width + static_cast<std::size_t>(x * width)];
        };
        // Rows run down the target, as the rectangle's do.
        EXPECT_EQ(at(0.5f, 0.4f), 0.f);
        EXPECT_EQ(at(0.31f, 0.21f), 0.f);
        EXPECT_EQ(at(0.69f, 0.59f), 0.f);
        EXPECT_EQ(at(0.27f, 0.4f), 1.f);
        EXPECT_EQ(at(0.73f, 0.4f), 1.f);
        EXPECT_EQ(at(0.5f, 0.17f), 1.f);
        EXPECT_EQ(at(0.5f, 0.63f), 1.f);
        EXPECT_EQ(at(0.05f, 0.95f), 1.f);
        std::size_t kept = 0;
        for (const float value : stamped)
            kept += value == 0.f ? 1 : 0;
        // 0.41 by 0.42 of the target stays open.
        EXPECT_NEAR(static_cast<double>(kept) / stamped.size(), 0.41 * 0.42, 0.003);

        // No water: every texel takes the stamp.
        const std::vector<float> dry = stampDepth(width, height, { 0xffffffffu, 0xffffffffu, 0u, 0u });
        EXPECT_TRUE(std::all_of(dry.begin(), dry.end(), [](float value) { return value == 1.f; }));
    }

    /// Builds a pyramid of random or ramped depth; returns its hash.
    std::uint64_t checkPyramidBits(std::uint32_t sourceWidth, std::uint32_t sourceHeight, bool ramp = false)
    {
        Device& value = shared();
        Scene scene(value, { { "reverseZ", "1" } });
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = sourceWidth;
        options.mHeight = sourceHeight;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "pyramid bit depth");

        // Normal floats up to one, every mantissa bit live.
        std::mt19937 random(7);
        std::uniform_int_distribution<std::uint32_t> bits(0x00800000u, 0x3f800000u);
        std::vector<float> pixels(std::size_t{ sourceWidth } * sourceHeight);
        for (std::size_t index = 0; index < pixels.size(); ++index)
            pixels[index] = index % 61 == 0 ? 0.f : std::bit_cast<float>(bits(random));
        // Each footprint keeps its last texel, the smallest.
        if (ramp)
            for (std::size_t index = 0; index < pixels.size(); ++index)
                pixels[index] = 1.f - static_cast<float>(index) / static_cast<float>(pixels.size());
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);

        scene.mScene->resizeDepthPyramid(depth);
        scene.mScene->wantPyramid();
        value.mRing->begin(1);
        EXPECT_TRUE(scene.mScene->buildPyramid(depth));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        scene.mScene->readPyramid();

        const std::vector<Clockwork::PyramidLevel> levels = scene.mScene->takePyramid();
        EXPECT_EQ(levels.size(), 8u);
        std::vector<float> expected = pixels;
        std::uint32_t width = sourceWidth;
        std::uint32_t height = sourceHeight;
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (std::size_t level = 0; level < levels.size(); ++level)
        {
            SCOPED_TRACE(level);
            expected = reduceLevel(expected, width, height);
            width = std::max(width / 2, 1u);
            height = std::max(height / 2, 1u);
            const std::vector<std::byte>& actual = levels[level].mDepth;
            EXPECT_EQ(actual.size(), expected.size() * sizeof(float));
            if (actual.size() == expected.size() * sizeof(float))
            {
                EXPECT_EQ(std::memcmp(actual.data(), expected.data(), actual.size()), 0);
            }
            for (const std::byte byte : actual)
                hash = (hash ^ std::to_integer<std::uint64_t>(byte)) * 0x100000001b3ull;
        }
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
        return hash;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_every_pyramid_bit)
    {
        // Odd sizes on both axes; footprints cross tile edges.
        RecordProperty("pyramid_hash", std::format("{:016x}", checkPyramidBits(301, 203)));
    }

    TEST_F(MWRenderGpuSceneVk, keeps_pyramid_bits_across_tiles)
    {
        // Level zero footprints cross a tile edge.
        {
            SCOPED_TRACE("1025x129");
            checkPyramidBits(1025, 129);
        }
        {
            SCOPED_TRACE("1920x1080");
            checkPyramidBits(1920, 1080);
        }
        {
            SCOPED_TRACE("2560x1441");
            checkPyramidBits(2560, 1441);
        }
        // Deep footprints hold a zero; a ramp catches missed texels.
        for (const auto& [width, height] : std::array<std::pair<std::uint32_t, std::uint32_t>, 4>{
                 { { 301, 203 }, { 1025, 129 }, { 1920, 1080 }, { 2560, 1441 } } })
        {
            SCOPED_TRACE(std::format("ramp {}x{}", width, height));
            checkPyramidBits(width, height, true);
        }
    }

    /// A wall with a nearer step.
    std::vector<float> stepDepth(std::uint32_t width, std::uint32_t height, float wall, float step)
    {
        std::vector<float> pixels(std::size_t{ width } * height, wall);
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 0; column < width / 2; ++column)
                pixels[std::size_t{ row } * width + column] = step;
        return pixels;
    }

    /// Occlusion of one blurred texel.
    float occlusionAt(const std::vector<std::byte>& read, std::uint32_t width, std::uint32_t column, std::uint32_t row)
    {
        return static_cast<float>(std::to_integer<unsigned>(read[(std::size_t{ row } * width + column) * 4])) / 255.f;
    }

    Vulkan::ImageHandle makeAmbientDepth(Device& value, VkFormat format, std::uint32_t width, std::uint32_t height)
    {
        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = Vulkan::depthAspects(format);
        options.mWidth = width;
        options.mHeight = height;
        return Vulkan::createTarget(*value.mDevice, options, "occlusion test depth");
    }

    /// Stored depth of a view space distance.
    float storedFor(const osg::Matrixd& projection, float away)
    {
        const osg::Vec4f clip = osg::Vec4f(0.f, 0.f, -away, 1.f) * (projection * Clockwork::depthCorrection(true));
        return clip.z() / clip.w();
    }

    std::vector<std::byte> runAmbientPass(Device& value, Scene& scene, const Vulkan::ImageHandle& depth,
        const std::vector<float>& pixels,
        const osg::Matrixd& projection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 1000.0), const osg::Vec4f& sun = {})
    {
        value.mRing->begin(0);
        uploadDepth(value, depth, pixels);
        scene.mScene->resizeDepthPyramid(depth);
        scene.mScene->setAmbientOcclusion(true, 1.f);

        value.mRing->begin(1);
        const bool built = scene.mScene->buildAmbient(depth, projection, sun);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        if (!built)
            return {};

        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        return readLevel(
            value, 0, device.mAmbientBlur, 0, device.mAmbientBlur.mWidth * device.mAmbientBlur.mHeight * 4);
    }

    TEST_F(MWRenderGpuSceneVk, occludes_a_depth_step)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        constexpr std::uint32_t width = 128;
        constexpr std::uint32_t height = 64;
        const Vulkan::ImageHandle depth = makeAmbientDepth(value, VK_FORMAT_D32_SFLOAT, width, height);
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 1000.0);

        // A wall, its left half nearer.
        const std::vector<std::byte> read = runAmbientPass(
            value, scene, depth, stepDepth(width, height, storedFor(projection, 200.f), storedFor(projection, 164.f)));
        ASSERT_EQ(read.size(), std::size_t{ width / 2 } * (height / 2) * 4);

        // The far side darkens along the step.
        const float atStep = occlusionAt(read, width / 2, width / 4 + 1, height / 4);
        const float away = occlusionAt(read, width / 2, width / 2 - 2, height / 4);
        EXPECT_LT(atStep, 0.8f) << atStep;
        EXPECT_GT(away, 0.99f) << away;

        // Past the radius the half reads flat.
        float lowest = 1.f;
        for (std::uint32_t row = 2; row + 2 < height / 2; ++row)
            for (std::uint32_t column = width / 4 + 18; column + 2 < width / 2; ++column)
                lowest = std::min(lowest, occlusionAt(read, width / 2, column, row));
        EXPECT_GT(lowest, 0.99f) << lowest;

        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_occlusion_at_half)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" } });
        const Vulkan::ImageHandle depth = makeAmbientDepth(value, VK_FORMAT_D32_SFLOAT, 64, 48);
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        for (const std::uint32_t divisor : { 1u, 2u, 4u, 2u, 1u })
        {
            SCOPED_TRACE(divisor);
            scene.mScene->resizeDepthPyramid(depth, true, true, divisor);
            EXPECT_EQ(device.mAmbient.mWidth, 32u);
            EXPECT_EQ(device.mAmbient.mHeight, 24u);
            ASSERT_NE(device.mWorldSoft.mImage, VK_NULL_HANDLE);
            EXPECT_EQ(device.mWorldSoft.mWidth, 64u / std::max(divisor, 2u));
            EXPECT_EQ(device.mWorldSoft.mHeight, 48u / std::max(divisor, 2u));
            // Devices without the slot surface keep no shares.
            if (device.mSlotShares.mImage == VK_NULL_HANDLE)
                continue;
            EXPECT_EQ(device.mSlotShares.mWidth, 64u / divisor);
            EXPECT_EQ(device.mSlotShares.mHeight, 48u / divisor);
        }
        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    /// A ground plane below a level eye.
    std::vector<float> floorDepth(
        const osg::Matrixd& projection, std::uint32_t width, std::uint32_t height, float below)
    {
        double fovy = 0;
        double aspect = 0;
        double near = 0;
        double far = 0;
        projection.getPerspective(fovy, aspect, near, far);
        const float slope = static_cast<float>(std::tan(osg::DegreesToRadians(fovy) * 0.5));
        std::vector<float> pixels(std::size_t{ width } * height, 0.f);
        for (std::uint32_t row = 0; row < height; ++row)
        {
            // Rows run from the top under Vulkan.
            const float up = 1.f - 2.f * (static_cast<float>(row) + 0.5f) / static_cast<float>(height);
            if (up >= -0.05f)
                continue;
            const float away = below / (-up * slope);
            // Rows past the far plane stay cleared.
            if (away >= static_cast<float>(far))
                continue;
            for (std::uint32_t column = 0; column < width; ++column)
                pixels[std::size_t{ row } * width + column] = storedFor(projection, away);
        }
        return pixels;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_a_flat_floor_flat)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        constexpr std::uint32_t width = 256;
        constexpr std::uint32_t height = 128;
        const Vulkan::ImageHandle depth = makeAmbientDepth(value, VK_FORMAT_D32_SFLOAT, width, height);
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 1000.0);

        const std::vector<float> plane = floorDepth(projection, width, height, 64.f);
        // A depth image takes no other value.
        EXPECT_EQ(
            std::count_if(plane.begin(), plane.end(), [](float stored) { return stored < 0.f || stored > 1.f; }), 0);

        const std::vector<std::byte> read = runAmbientPass(value, scene, depth, plane);
        ASSERT_EQ(read.size(), std::size_t{ width / 2 } * (height / 2) * 4);

        // The noise floor of an unoccluded plane.
        float lowest = 1.f;
        for (std::uint32_t row = height / 4 + 4; row + 2 < height / 2; ++row)
            for (std::uint32_t column = 2; column + 2 < width / 2; ++column)
                lowest = std::min(lowest, occlusionAt(read, width / 2, column, row));
        EXPECT_GT(lowest, 0.9999f) << lowest;

        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    /// The sun contact share in blue.
    float contactAt(const std::vector<std::byte>& read, std::uint32_t width, std::uint32_t column, std::uint32_t row)
    {
        return static_cast<float>(std::to_integer<unsigned>(read[(std::size_t{ row } * width + column) * 4 + 2]))
            / 255.f;
    }

    TEST_F(MWRenderGpuSceneVk, contact_shades_box_base)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" }, { "sunContact", "1" } });
        constexpr std::uint32_t width = 512;
        constexpr std::uint32_t height = 256;
        const Vulkan::ImageHandle depth = makeAmbientDepth(value, VK_FORMAT_D32_SFLOAT, width, height);
        // Square pixels, as the frame's projection keeps them.
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, 2.0, 1.0, 1000.0);

        // A box face 160 units away stands on the floor.
        constexpr float eyeHeight = 64.f;
        constexpr float boxAway = 160.f;
        constexpr float boxHeight = 48.f;
        constexpr std::uint32_t boxFirst = 200;
        constexpr std::uint32_t boxLast = 312;
        std::vector<float> pixels = floorDepth(projection, width, height, eyeHeight);
        const float slope = static_cast<float>(std::tan(osg::DegreesToRadians(30.0)));
        for (std::uint32_t row = 0; row < height; ++row)
        {
            const float up = 1.f - 2.f * (static_cast<float>(row) + 0.5f) / static_cast<float>(height);
            const float rise = up * slope * boxAway + eyeHeight;
            if (rise < 0.f || rise > boxHeight)
                continue;
            for (std::uint32_t column = boxFirst; column < boxLast; ++column)
                pixels[std::size_t{ row } * width + column] = storedFor(projection, boxAway);
        }

        // The sun stands behind the box, half way up.
        osg::Vec3f toSun(0.f, 1.f, -1.f);
        toSun.normalize();
        const std::vector<std::byte> read
            = runAmbientPass(value, scene, depth, pixels, projection, osg::Vec4f(toSun, 1.f));
        ASSERT_EQ(read.size(), std::size_t{ width / 2 } * (height / 2) * 4);

        // Floor about six units in front of the box.
        const std::uint32_t row = 110;
        const float shaded = contactAt(read, width / 2, (boxFirst + boxLast) / 4, row);
        EXPECT_LT(shaded, 0.5f) << shaded;
        // Open floor clear of the box, then the box.
        const float open = contactAt(read, width / 2, 20, row);
        EXPECT_GT(open, 0.99f) << open;
        const float face = contactAt(read, width / 2, (boxFirst + boxLast) / 4, 100);
        EXPECT_GT(face, 0.99f) << face;

        // No sun leaves every share open.
        float lowest = 1.f;
        const std::vector<std::byte> dark = runAmbientPass(value, scene, depth, pixels, projection);
        for (std::uint32_t texel = 0; texel < dark.size() / 4; ++texel)
            lowest = std::min(lowest, contactAt(dark, width / 2, texel % (width / 2), texel / (width / 2)));
        EXPECT_GT(lowest, 0.99f) << lowest;

        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    TEST_F(MWRenderGpuSceneVk, occludes_a_depth_stencil_scene)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        constexpr std::uint32_t width = 128;
        constexpr std::uint32_t height = 64;
        const Vulkan::ImageHandle depth = makeAmbientDepth(value, VK_FORMAT_D32_SFLOAT_S8_UINT, width, height);
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 1000.0);

        const std::vector<std::byte> read = runAmbientPass(
            value, scene, depth, stepDepth(width, height, storedFor(projection, 200.f), storedFor(projection, 164.f)));
        ASSERT_EQ(read.size(), std::size_t{ width / 2 } * (height / 2) * 4);
        EXPECT_LT(occlusionAt(read, width / 2, width / 4 + 1, height / 4), 0.8f);
        EXPECT_GT(occlusionAt(read, width / 2, width / 2 - 2, height / 4), 0.99f);

        value.mDevice->waitIdle();
        Vulkan::destroyTarget(*value.mDevice, depth);
    }

    constexpr std::uint32_t sTerrainWidth = 128;

    osg::ref_ptr<osg::Program> makeTerrainProgram(Scene& scene, bool normals = false)
    {
        const std::vector<TestingOpenMW::ShaderTemplate>& templates = TestingOpenMW::shaderTemplates();
        const auto terrain = std::find_if(templates.begin(), templates.end(),
            [](const TestingOpenMW::ShaderTemplate& entry) { return entry.mVertex == "terrain.vert"; });
        if (terrain == templates.end())
            return nullptr;
        Shader::ShaderManager::DefineMap defines = terrain->mDefines;
        defines["normalMap"] = "0";
        if (normals)
            defines["disableNormals"] = "0";
        return scene.mShaders.getProgram("terrain", defines, nullptr, {}, terrain->mCapabilities);
    }

    /// One layer as Terrain::createPasses states it.
    osg::ref_ptr<osg::StateSet> makeTerrainLayer(osg::Program& program, bool first, unsigned char coverage)
    {
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setRenderBinDetails(first ? 0 : 1, "RenderBin");
        state->setAttributeAndModes(
            new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, first ? osg::BlendFunc::ZERO : osg::BlendFunc::ONE),
            osg::StateAttribute::ON);
        state->setAttributeAndModes(
            new osg::Depth(first ? osg::Depth::LEQUAL : osg::Depth::EQUAL), osg::StateAttribute::ON);
        state->setTextureAttribute(0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 })));
        state->addUniform(new osg::Uniform("diffuseMap", 0));
        state->setTextureAttribute(1, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, coverage })));
        state->addUniform(new osg::Uniform("blendMap", 1));
        state->addUniform(new osg::Uniform("colorMode", 2));
        state->setAttributeAndModes(&program, osg::StateAttribute::ON);
        return state;
    }

    /// A flat two-layer chunk; the first layer covers it.
    osg::ref_ptr<Terrain::TerrainDrawable> makeTerrainChunk(osg::Program& program, float extent)
    {
        osg::ref_ptr<Terrain::TerrainDrawable> terrain = new Terrain::TerrainDrawable;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec2Array> uvs = new osg::Vec2Array;
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array;
        for (const osg::Vec2f corner :
            { osg::Vec2f(-1.f, -1.f), osg::Vec2f(1.f, -1.f), osg::Vec2f(1.f, 1.f), osg::Vec2f(-1.f, 1.f) })
        {
            vertices->push_back(osg::Vec3f(corner * extent, 0.f));
            normals->push_back(osg::Vec3f(0.f, 0.f, 1.f));
            uvs->push_back((corner + osg::Vec2f(1.f, 1.f)) * 0.5f);
            colours->push_back(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        }
        terrain->setVertexArray(vertices);
        terrain->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        terrain->setTexCoordArray(0, uvs, osg::Array::BIND_PER_VERTEX);
        terrain->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<osg::DrawElementsUShort> triangles = new osg::DrawElementsUShort(GL_TRIANGLES);
        constexpr std::array<unsigned short, 6> indices{ 0, 1, 2, 0, 2, 3 };
        for (const unsigned short index : indices)
            triangles->push_back(index);
        terrain->addPrimitiveSet(triangles);
        terrain->setPasses({ makeTerrainLayer(program, true, 255), makeTerrainLayer(program, false, 0) });
        return terrain;
    }

    struct TerrainPairRead
    {
        bool mDisable = false;
        bool mDropEarly = false;
        bool mDropLate = false;
        std::vector<std::byte> mNormals;
        std::vector<std::byte> mDepth;
    };

    /// Prepass, occlusion, then main pass, as frames run.
    std::vector<std::byte> renderTerrainFrame(Device& value, Scene& scene, osg::Node& root, osgUtil::SceneView& view,
        bool sunlit = false, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
        const Clockwork::SceneState* atmosphere = nullptr, const osg::Matrixf* roof = nullptr,
        TerrainPairRead* pair = nullptr)
    {
        constexpr unsigned int frame = 1;
        constexpr std::size_t slot = 1;
        scene.mScene->setPrepassCamera(view.getCamera());
        cullFrame(root, view, frame - 1);
        cullFrame(root, view, frame);
        scene.mScene->sealFrame(frame);

        const DepthTargets targets = makeTargets(value, sTerrainWidth, sTerrainWidth, VK_FORMAT_D32_SFLOAT,
            pair != nullptr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM);
        Vulkan::ImageHandle normals;
        if (pair != nullptr)
        {
            Vulkan::TargetOptions options;
            options.mWidth = sTerrainWidth;
            options.mHeight = sTerrainWidth;
            options.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            options.mUsage
                = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            normals = Vulkan::createTarget(*value.mDevice, options, "terrain pair normals");
        }
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        scene.mScene->setAmbientOcclusion(true, 1.f);
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        if (pair != nullptr)
        {
            auto& device = GpuSceneVkFixture::device(*scene.mScene);
            EXPECT_EQ(std::count(device.mTerrainPairs.begin(), device.mTerrainPairs.end(), true), 2);
            // Build-mode fixtures start with cold pipeline readiness.
            device.mTerrainPairReady = !pair->mDisable;
        }
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass pass;
        // Ambient alone lights the ground white.
        pass.mScene.mSunPosition = { 0.f, 0.f, 1.f, 0.f };
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
        if (sunlit)
        {
            // A low sun shows tilted normals.
            pass.mScene.mSunPosition = { 0.8f, 0.f, 0.6f, 0.f };
            pass.mScene.mSunAmbient = { 0.2f, 0.2f, 0.2f, 1.f };
            pass.mScene.mSunDiffuse = { 0.8f, 0.8f, 0.8f, 1.f };
            pass.mScene.mSunSpecular = { 1.f, 1.f, 1.f, 1.f };
        }
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 100000.f;
        pass.mScene.mFogEnd = 200000.f;
        pass.mScene.mUnderwaterFogStart = pass.mScene.mFogStart;
        pass.mScene.mUnderwaterFogEnd = pass.mScene.mFogEnd;
        if (atmosphere != nullptr)
            pass.mScene = *atmosphere;
        if (roof != nullptr)
        {
            pass.mDepthSpace = *roof;
            pass.mHasDepthSpace = true;
        }
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 10000.f;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = sTerrainWidth;
        pass.mHeight = sTerrainWidth;
        pass.mCamera = view.getCamera();
        const VkExtent2D size{ sTerrainWidth, sTerrainWidth };
        pass.mPhase = Clockwork::DrawPhase::Prepass;
        Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth, size, pass, true);
        EXPECT_TRUE(scene.mScene->buildAmbient(targets.mDepth, view.getProjectionMatrix()));
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
        {
            sampled = makeSampledTargets(value, targets, samples);
            const Vulkan::ImageHandle* const colour
                = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 ? &sampled.mColour : nullptr;
            Clockwork::drawPrepass(
                value.mDevice->commands(), commands, *scene.mScene, sampled.mDepth, size, pass, true, colour);
        }
        if (pair != nullptr && pair->mDropEarly)
            GpuSceneVkFixture::device(*scene.mScene).dropTerrainPair();
        pass.mPhase = Clockwork::DrawPhase::All;
        VkClearColorValue clear{};
        const Clockwork::MainSamples drawn = sampled.samples(true);
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, size, clear, pass, false, true, nullptr,
            pair != nullptr ? &normals : nullptr, samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr);
        if (pair != nullptr)
        {
            Clockwork::drawPostDepth(value.mDevice->commands(), commands, *scene.mScene, targets.mOpaque, pass);
            EXPECT_EQ(GpuSceneVkFixture::device(*scene.mScene).mTerrainPairReady, !pair->mDisable && !pair->mDropEarly);
        }
        if (pair != nullptr && pair->mDropLate)
            GpuSceneVkFixture::device(*scene.mScene).dropTerrainPair();
        if (pair != nullptr)
            imageBarrier(commands, normals.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::byte> pixels = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0,
            sTerrainWidth * sTerrainWidth * (pair != nullptr ? 8 : 4));
        if (pair != nullptr)
        {
            pair->mNormals
                = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, normals, 0, sTerrainWidth * sTerrainWidth * 8);
            pair->mDepth = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mDepth, 0,
                sTerrainWidth * sTerrainWidth * 4, VK_IMAGE_ASPECT_DEPTH_BIT, 0,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            Vulkan::destroyTarget(*value.mDevice, normals);
        }
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);
        return pixels;
    }

    float redAt(const std::vector<std::byte>& pixels, std::uint32_t column, std::uint32_t row)
    {
        return std::to_integer<int>(pixels[(std::size_t{ row } * sTerrainWidth + column) * 4]) / 255.f;
    }

    struct TerrainFixture
    {
        osg::ref_ptr<Terrain::TerrainDrawable> mTerrain;
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    /// The ground from above and to the south.
    TerrainFixture makeTerrainFixture(Scene& scene, osg::Program& program)
    {
        TerrainFixture result;
        result.mTerrain = makeTerrainChunk(program, 4000.f);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createTerrainChunk(*result.mTerrain, osg::Vec3d(), false);
        EXPECT_NE(chunk, nullptr);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(scene.mScene->getNode());
        result.mRoot->addChild(chunk);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sTerrainWidth, sTerrainWidth);
        result.mView->setProjectionMatrixAsPerspective(60.0, 1.0, 1.0, 10000.0);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., -200., 160.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 0., 1.)));
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// Red at a world point, rows from the top.
    float redAtWorld(const std::vector<std::byte>& pixels, osgUtil::SceneView& view, const osg::Vec3d& point)
    {
        const osg::Vec3d ndc = point * view.getViewMatrix() * view.getProjectionMatrix();
        const auto column = static_cast<std::uint32_t>((ndc.x() * 0.5 + 0.5) * sTerrainWidth);
        const auto row = static_cast<std::uint32_t>((0.5 - ndc.y() * 0.5) * sTerrainWidth);
        return redAt(pixels, std::min(column, sTerrainWidth - 1), std::min(row, sTerrainWidth - 1));
    }

    /// Recompiles the chunk's terrain twin with one source edit.
    void editTerrainTwin(Scene& scene, osg::Program& program, const TerrainFixture& fixture, const std::string& from,
        const std::string& to)
    {
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        const auto instanced = scene.mShaders.getInstancedProgram(
            program, GpuScene::sMaterialMode, false, SceneUtil::sharesFirstUv(*fixture.mTerrain));
        ASSERT_NE(instanced, nullptr);
        const auto original = device.twin(*scene.mScene, *instanced);
        ASSERT_NE(original, nullptr);
        auto source = scene.mShaders.getSpirvSource(*original, Shader::SpirvStage::Fragment);
        ASSERT_TRUE(source.has_value());
        const std::size_t at = source->find(from);
        ASSERT_NE(at, std::string::npos);
        source->replace(at, from.size(), to);
        const auto code
            = scene.mShaders.compileSpirv(Shader::SpirvStage::Fragment, original->mTarget, *source, "terrain-edit");
        ASSERT_TRUE(code.has_value());
        auto edited = std::make_shared<Shader::SpirvProgram>(*original);
        edited->mFragment = *code;
        edited->mFragmentHash = Shader::makeSpirvKey(
            Shader::SpirvStage::Fragment, original->mTarget, *source, Shader::getSpirvCompilerVersion())
                                    .mHash;
        unsigned int replaced = 0;
        for (auto& [key, twin] : device.mTwins)
            if (twin == original)
            {
                twin = edited;
                ++replaced;
            }
        ASSERT_GT(replaced, 0u);
    }

    /// Lit, foggy weather with surface strength and no cover.
    Clockwork::SceneState terrainWeather(bool wet)
    {
        Clockwork::SceneState atmosphere;
        atmosphere.mSunPosition = { 0.8f, 0.f, 0.6f, 0.f };
        atmosphere.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        atmosphere.mSunDiffuse = { 0.4f, 0.4f, 0.4f, 1.f };
        atmosphere.mSunSpecular = { 0.4f, 0.4f, 0.4f, 1.f };
        atmosphere.mFogColour = { 0.2f, 0.4f, 0.6f, 1.f };
        atmosphere.mFogEnd = 1000.f;
        atmosphere.mAerial = { 0.2f, 0.15f, 0.1f, 1.f };
        atmosphere.mSkyBlendingStart = 10000.f;
        atmosphere.mWeather.mSurfaceStrength = 1.f;
        atmosphere.mWeather.mSkyLight = { 0.2f, 0.3f, 0.4f };
        atmosphere.mWeather.mSkyVisibility = 0.5f;
        if (wet)
        {
            atmosphere.mWeather.mSurface.mWet = 1.f;
            atmosphere.mWeather.mRainNow = 0.4f;
        }
        return atmosphere;
    }

    TEST_F(MWRenderGpuSceneVk, preserves_paired_terrain_layers)
    {
        Device& value = shared();
        enum Arm
        {
            Candidate,
            Reference,
            Marked,
            EarlyDrop,
            LateDrop,
            Wet,
            WetReference,
            Count
        };
        std::array<std::vector<std::byte>, Count> pixels;
        std::array<TerrainPairRead, Count> reads;
        for (unsigned int arm = 0; arm < Count; ++arm)
        {
            SCOPED_TRACE(arm);
            Scene scene(value,
                { { "forcePPL", "1" }, { "surfaceWeather", "1" }, { "ambientOcclusion", "1" }, { "skyLight", "1" },
                    { "skyVisibility", "1" }, { "aerialPerspective", "1" } });
            auto program = makeTerrainProgram(scene, true);
            ASSERT_NE(program, nullptr);
            TerrainFixture fixture = makeTerrainFixture(scene, *program);
            std::array<osg::ref_ptr<osg::StateSet>, 2> layers;
            constexpr std::array<std::array<unsigned char, 3>, 2> weights{ { { 0, 64, 153 }, { 192, 191, 102 } } };
            for (std::size_t layer = 0; layer < layers.size(); ++layer)
            {
                layers[layer] = makeTerrainLayer(*program, layer == 0, 255);
                auto coverage = makePixels(512, 1, GL_RGBA, std::vector<unsigned char>(std::size_t{ 512 } * 4, 255));
                for (int column = 0; column < coverage->s(); ++column)
                    coverage->data(column, 0)[3] = weights[layer][column % 3];
                if (layer == 1)
                    layers[layer]->addUniform(new osg::Uniform(
                        "texMat1", osg::Matrixf::scale(2.f, 1.f, 1.f) * osg::Matrixf::translate(-0.5f, 0.f, 0.f)));
                layers[layer]->setTextureAttribute(1, makeTexture(coverage));
                layers[layer]->setTextureAttribute(0,
                    makeTexture(makePixels(1, 1, GL_RGBA,
                        layer == 0 ? std::vector<unsigned char>{ 180, 40, 20, 255 }
                                   : std::vector<unsigned char>{ 20, 100, 210, 255 })));
            }
            fixture.mTerrain->setPasses({ layers[0], layers[1] });
            fixture.mRoot->removeChildren(1, fixture.mRoot->getNumChildren() - 1);
            auto chunk = scene.mScene->createTerrainChunk(*fixture.mTerrain, osg::Vec3d(), false);
            ASSERT_NE(chunk, nullptr);
            fixture.mRoot->addChild(chunk);
            const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
            ASSERT_EQ(std::count_if(buckets.begin(), buckets.end(), [](const auto& b) { return b.mTerrainPair; }), 2);
            if (arm == Marked || arm == EarlyDrop || arm == LateDrop)
            {
                ASSERT_NO_FATAL_FAILURE(editTerrainTwin(scene, *program, fixture, "osg_FragColor.a = total;",
                    "osg_FragColor.a = total;\nosg_FragColor.rgb = vec3(1.0, 0.0, 1.0);\n"));
            }
            const Clockwork::SceneState atmosphere = terrainWeather(arm == Wet || arm == WetReference);
            const osg::Matrixf roof = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
            reads[arm].mDisable = arm == Reference || arm == WetReference;
            reads[arm].mDropEarly = arm == EarlyDrop;
            reads[arm].mDropLate = arm == LateDrop;
            pixels[arm] = renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView, false, VK_SAMPLE_COUNT_1_BIT,
                &atmosphere, &roof, &reads[arm]);
            ASSERT_EQ(pixels[arm].size(), std::size_t{ sTerrainWidth } * sTerrainWidth * 8);
            ASSERT_EQ(reads[arm].mNormals.size(), pixels[arm].size());
            if (arm == Candidate)
            {
                osg::Vec3d normal = osg::Matrixd::transform3x3(osg::Vec3d(0., 0., 1.), fixture.mView->getViewMatrix());
                normal.normalize();
                const std::size_t centre = (std::size_t{ sTerrainWidth / 2 } * sTerrainWidth + sTerrainWidth / 2) * 8;
                for (unsigned int channel = 0; channel < 3; ++channel)
                {
                    std::uint16_t half;
                    std::memcpy(&half, reads[arm].mNormals.data() + centre + channel * sizeof(half), sizeof(half));
                    EXPECT_NEAR(halfToFloat(half), normal[channel] * 0.5 + 0.5, 0.001) << channel;
                }
            }
        }
        const auto sample = [&](unsigned int arm, std::size_t word) {
            std::uint16_t half;
            std::memcpy(&half, pixels[arm].data() + word * 2, sizeof(half));
            return halfToFloat(half);
        };
        float marked = 0.f;
        float wet = 0.f;
        float alpha = 0.f;
        std::array<float, Count> error{};
        for (std::size_t word = 0; word < pixels[Candidate].size() / 2; ++word)
        {
            for (const unsigned int arm : { Candidate, EarlyDrop, LateDrop, Wet })
                error[arm] = std::max(
                    error[arm], std::abs(sample(arm, word) - sample(arm == Wet ? WetReference : Reference, word)));
            marked = std::max(marked, std::abs(sample(Marked, word) - sample(Reference, word)));
            wet = std::max(wet, std::abs(sample(Wet, word) - sample(Reference, word)));
            if (word % 4 == 3)
                alpha = std::max(alpha, sample(Candidate, word));
        }
        for (const unsigned int arm : { Candidate, EarlyDrop, LateDrop, Wet })
        {
            EXPECT_LE(error[arm], 0.004f) << arm;
            EXPECT_EQ(reads[arm].mNormals, reads[arm == Wet ? WetReference : Reference].mNormals) << arm;
            EXPECT_EQ(reads[arm].mDepth, reads[Reference].mDepth) << arm;
        }
        EXPECT_GT(marked, 0.1f);
        EXPECT_GT(wet, 0.01f);
        EXPECT_GT(alpha, 1.9f);
    }

    TEST_F(MWRenderGpuSceneVk, skips_blank_terrain_quads)
    {
        Device& value = shared();
        enum Arm
        {
            Skipped,
            Full,
            Witness,
            Count
        };
        // Arms per pairing: as built, skip removed, skip marked.
        std::array<std::array<std::vector<std::byte>, Count>, 2> pixels;
        std::array<std::array<TerrainPairRead, Count>, 2> reads;
        const std::string skip = "if (quadAll(pairDry && blank))\n    {\n        osg_FragColor = vec4(0.0);";
        for (const bool paired : { true, false })
            for (unsigned int arm = 0; arm < Count; ++arm)
            {
                SCOPED_TRACE(std::format("paired {} arm {}", paired, arm));
                Scene scene(value,
                    { { "forcePPL", "1" }, { "surfaceWeather", "1" }, { "ambientOcclusion", "1" }, { "skyLight", "1" },
                        { "skyVisibility", "1" }, { "aerialPerspective", "1" } });
                auto program = makeTerrainProgram(scene, true);
                ASSERT_NE(program, nullptr);
                TerrainFixture fixture = makeTerrainFixture(scene, *program);
                // Bare left columns on the base and the third layer.
                constexpr std::array<unsigned char, 3> weights{ 200, 128, 160 };
                constexpr std::array<int, 3> bare{ 250, 0, 256 };
                Terrain::TerrainDrawable::PassVector layers;
                for (std::size_t layer = 0; layer < weights.size(); ++layer)
                {
                    auto state = makeTerrainLayer(*program, layer == 0, 255);
                    auto coverage
                        = makePixels(512, 1, GL_RGBA, std::vector<unsigned char>(std::size_t{ 512 } * 4, 255));
                    for (int column = 0; column < coverage->s(); ++column)
                        coverage->data(column, 0)[3] = column < bare[layer] ? 0 : weights[layer];
                    state->setTextureAttribute(1, makeTexture(coverage));
                    state->setTextureAttribute(0,
                        makeTexture(makePixels(1, 1, GL_RGBA,
                            { static_cast<unsigned char>(60 + 70 * layer), 90,
                                static_cast<unsigned char>(200 - 60 * layer), 255 })));
                    layers.push_back(state);
                }
                fixture.mTerrain->setPasses(layers);
                fixture.mRoot->removeChildren(1, fixture.mRoot->getNumChildren() - 1);
                auto chunk = scene.mScene->createTerrainChunk(*fixture.mTerrain, osg::Vec3d(), false);
                ASSERT_NE(chunk, nullptr);
                fixture.mRoot->addChild(chunk);
                if (arm == Full)
                {
                    ASSERT_NO_FATAL_FAILURE(editTerrainTwin(
                        scene, *program, fixture, skip, "if (false)\n    {\n        osg_FragColor = vec4(0.0);"));
                }
                else if (arm == Witness)
                {
                    ASSERT_NO_FATAL_FAILURE(editTerrainTwin(scene, *program, fixture, skip,
                        "if (quadAll(pairDry && blank))\n    {\n        osg_FragColor = vec4(1.0, 0.0, 1.0, 1.0);"));
                }
                const Clockwork::SceneState atmosphere = terrainWeather(false);
                const osg::Matrixf roof = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
                reads[paired][arm].mDisable = !paired;
                pixels[paired][arm] = renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView, false,
                    VK_SAMPLE_COUNT_1_BIT, &atmosphere, &roof, &reads[paired][arm]);
                ASSERT_EQ(pixels[paired][arm].size(), std::size_t{ sTerrainWidth } * sTerrainWidth * 8);
            }
        constexpr std::size_t area = std::size_t{ sTerrainWidth } * sTerrainWidth;
        // Pixels whose bytes differ.
        const auto differ = [&](const std::vector<std::byte>& a, const std::vector<std::byte>& b) {
            const std::size_t stride = a.size() / area;
            std::size_t count = 0;
            for (std::size_t pixel = 0; pixel < area; ++pixel)
                count += std::memcmp(a.data() + pixel * stride, b.data() + pixel * stride, stride) != 0;
            return count;
        };
        for (const bool paired : { true, false })
        {
            SCOPED_TRACE(paired);
            EXPECT_EQ(differ(pixels[paired][Skipped], pixels[paired][Full]), 0u);
            EXPECT_EQ(differ(reads[paired][Skipped].mNormals, reads[paired][Full].mNormals), 0u);
            EXPECT_EQ(differ(reads[paired][Skipped].mDepth, reads[paired][Full].mDepth), 0u);
            // Marked quads show where the skip ran.
            EXPECT_GT(differ(pixels[paired][Witness], pixels[paired][Skipped]), area / 4);
        }
    }

    TEST_F(MWRenderGpuSceneVk, lights_open_terrain_layers_evenly)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        osg::ref_ptr<osg::Program> program = makeTerrainProgram(scene);
        ASSERT_NE(program, nullptr);
        TerrainFixture fixture = makeTerrainFixture(scene, *program);

        const std::vector<std::byte> pixels = renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView);
        ASSERT_EQ(pixels.size(), std::size_t{ sTerrainWidth } * sTerrainWidth * 4);
        // Open ground reads none; the border texels bleed a row.
        const float centre = redAt(pixels, sTerrainWidth / 2, sTerrainWidth / 2);
        EXPECT_GT(centre, 0.9f) << centre;
        float lowest = 1.f;
        for (std::uint32_t row = 4; row + 4 < sTerrainWidth; ++row)
            for (std::uint32_t column = 4; column + 4 < sTerrainWidth; ++column)
                lowest = std::min(lowest, redAt(pixels, column, row));
        EXPECT_GE(lowest, 0.95f * centre) << lowest;
    }

    TEST_F(MWRenderGpuSceneVk, darkens_terrain_at_a_wall)
    {
        Device& value = shared();

        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        osg::ref_ptr<osg::Program> program = makeTerrainProgram(scene);
        osg::ref_ptr<osg::Program> walls = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        ASSERT_NE(walls, nullptr);
        TerrainFixture fixture = makeTerrainFixture(scene, *program);
        // A wall standing on the ground across the view.
        osg::ref_ptr<osg::Group> wall = makeQuadNode(*walls, osg::Vec3f(-100.f, 0.f, 0.f), osg::Vec3f(200.f, 0.f, 0.f),
            osg::Vec3f(0.f, 0.f, 200.f), nullptr, Mask_Static);
        scene.mScene->capture(*wall, GpuProducer::Animation, Mask_Static);
        scene.mScene->getNode()->addChild(wall);

        const std::vector<std::byte> pixels = renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView);
        ASSERT_EQ(pixels.size(), std::size_t{ sTerrainWidth } * sTerrainWidth * 4);
        // Both layers read the map the prepass depth builds.
        const float open = redAtWorld(pixels, *fixture.mView, osg::Vec3d(0., -120., 0.));
        const float foot = redAtWorld(pixels, *fixture.mView, osg::Vec3d(0., -6., 0.));
        EXPECT_GT(open, 0.9f) << open;
        EXPECT_LT(foot, 0.85f * open) << foot;
    }

    /// Open floor and wall foot reads of a mirror floor.
    std::pair<float, float> mirrorFloorReads(Device& value, bool glow)
    {
        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["envMap"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = "1";
        osg::ref_ptr<osg::Program> mirror
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        osg::ref_ptr<osg::Program> walls = makeReceiverProgram(scene, false);
        if (mirror == nullptr || walls == nullptr)
        {
            ADD_FAILURE() << "no program";
            return { 0.f, 0.f };
        }
        // A dark floor shows its environment map alone.
        osg::ref_ptr<osg::Group> floor = makeQuadNode(*mirror, osg::Vec3f(-400.f, -400.f, 0.f),
            osg::Vec3f(800.f, 0.f, 0.f), osg::Vec3f(0.f, 800.f, 0.f), nullptr, Mask_Static);
        osg::StateSet* state = floor->getChild(0)->getOrCreateStateSet();
        auto* material = static_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
        if (material == nullptr)
        {
            ADD_FAILURE() << "no material";
            return { 0.f, 0.f };
        }
        material->setAmbient({ 0.f, 0.f, 0.f, 1.f });
        material->setStateSet(state);
        state->setTextureAttributeAndModes(1, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 })));
        state->addUniform(new osg::Uniform("envMap", 1));
        state->addUniform(new osg::Uniform("envMapColor", osg::Vec4f(0.5f, 0.5f, 0.5f, 1.f)));
        if (glow)
            state->setUserValue(Misc::OsgUserValues::sGlow, true);
        osg::ref_ptr<osg::Group> wall = makeQuadNode(*walls, osg::Vec3f(-100.f, 0.f, 0.f), osg::Vec3f(200.f, 0.f, 0.f),
            osg::Vec3f(0.f, 0.f, 200.f), nullptr, Mask_Static);
        for (osg::Group* node : { floor.get(), wall.get() })
        {
            scene.mScene->capture(*node, GpuProducer::Animation, Mask_Static);
            scene.mScene->getNode()->addChild(node);
        }
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setViewport(0, 0, sTerrainWidth, sTerrainWidth);
        view->setProjectionMatrixAsPerspective(60.0, 1.0, 1.0, 10000.0);
        view->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., -200., 160.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 0., 1.)));
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        const std::vector<std::byte> pixels = renderTerrainFrame(value, scene, *root, *view);
        if (pixels.size() != std::size_t{ sTerrainWidth } * sTerrainWidth * 4)
        {
            ADD_FAILURE() << "no frame";
            return { 0.f, 0.f };
        }
        return { redAtWorld(pixels, *view, osg::Vec3d(0., -120., 0.)),
            redAtWorld(pixels, *view, osg::Vec3d(0., -4., 0.)) };
    }

    TEST_F(MWRenderGpuSceneVk, dims_reflections_at_walls)
    {
        Device& value = shared();

        const auto [open, foot] = mirrorFloorReads(value, false);
        // Open floor keeps its mirror; the crease loses it.
        EXPECT_NEAR(open, 0.5f, 0.03f) << open;
        EXPECT_LT(foot, 0.95f * open) << foot;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_glows_at_walls)
    {
        Device& value = shared();

        const auto [open, foot] = mirrorFloorReads(value, true);
        // A glow is no reflection: the crease keeps it.
        EXPECT_NEAR(open, 0.5f, 0.03f) << open;
        EXPECT_NEAR(foot, open, 0.01f) << foot;
    }

    /// Lit ground from a layered or a composite terrain program.
    std::vector<std::byte> renderDetailTerrain(Device& value, bool layered, float fadeEnd)
    {
        Scene scene(value, { { "reverseZ", "1" }, { "ambientOcclusion", "1" } });
        const std::vector<TestingOpenMW::ShaderTemplate>& templates = TestingOpenMW::shaderTemplates();
        const auto entry = std::find_if(templates.begin(), templates.end(),
            [](const TestingOpenMW::ShaderTemplate& item) { return item.mVertex == "terrain.vert"; });
        if (entry == templates.end())
            return {};
        Shader::ShaderManager::DefineMap defines = entry->mDefines;
        defines["normalMap"] = layered ? "1" : "0";
        defines["specularMap"] = layered ? "1" : "0";
        defines["forcePPL"] = "1";
        defines["detailFade"] = layered && fadeEnd > 0.f ? "1" : "0";
        defines["detailFadeStart"] = std::to_string(fadeEnd / 2.f);
        defines["detailFadeEnd"] = std::to_string(fadeEnd);
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("terrain", defines, nullptr, {}, entry->mCapabilities);
        if (program == nullptr)
            return {};
        TerrainFixture fixture = makeTerrainFixture(scene, *program);
        if (layered)
        {
            // A normal map tilted hard toward the sun.
            osg::ref_ptr<osg::Texture2D> normals = makeTexture(makePixels(1, 1, GL_RGBA, { 230, 128, 200, 255 }));
            for (const osg::ref_ptr<osg::StateSet>& pass : fixture.mTerrain->getPasses())
            {
                pass->setTextureAttribute(2, normals);
                pass->addUniform(new osg::Uniform("normalMap", 2));
            }
        }
        return renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView, true);
    }

    float largestRedGap(const std::vector<std::byte>& left, const std::vector<std::byte>& right)
    {
        float gap = 0.f;
        for (std::uint32_t row = 4; row + 4 < sTerrainWidth; ++row)
            for (std::uint32_t column = 4; column + 4 < sTerrainWidth; ++column)
                gap = std::max(gap, std::abs(redAt(left, column, row) - redAt(right, column, row)));
        return gap;
    }

    TEST_F(MWRenderGpuSceneVk, preserves_zero_weight_terrain)
    {
        Device& value = shared();
        Clockwork::SceneState atmosphere;
        atmosphere.mSunPosition = { 0.8f, 0.f, 0.6f, 0.f };
        atmosphere.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        atmosphere.mSunDiffuse = { 0.4f, 0.4f, 0.4f, 1.f };
        atmosphere.mSunSpecular = { 0.4f, 0.4f, 0.4f, 1.f };
        atmosphere.mFogColour = { 0.2f, 0.4f, 0.6f, 1.f };
        atmosphere.mFogEnd = 1000.f;
        atmosphere.mAerial = { 0.2f, 0.15f, 0.1f, 1.f };
        atmosphere.mSkyBlendingStart = 10000.f;
        atmosphere.mWeather.mSkyLight = { 0.2f, 0.3f, 0.4f };
        atmosphere.mWeather.mSkyVisibility = 0.5f;
        atmosphere.mWeather.mSkyColour = { 0.3f, 0.5f, 0.7f, 1.f };
        atmosphere.mWeather.mSurfaceStrength = 1.f;
        atmosphere.mWeather.mSurface.mWet = 1.f;
        atmosphere.mWeather.mRainNow = 0.4f;
        const osg::Matrixf roof = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
        enum Arm
        {
            Candidate,
            Reference,
            Marked,
            Clear,
            Dry,
            Unoccluded,
            WetFilm,
            Count
        };
        std::array<std::vector<std::byte>, Count> pixels;
        for (unsigned int arm = 0; arm < Count; ++arm)
        {
            SCOPED_TRACE(arm);
            Scene scene(value,
                { { "forcePPL", "1" }, { "ambientOcclusion", arm == Unoccluded ? "0" : "1" }, { "skyLight", "1" },
                    { "skyVisibility", "1" }, { "surfaceWeather", "1" }, { "aerialPerspective", "1" },
                    { "volumetricFog", "1" }, { "fogLights", "1" }, { "skyBlending", "0" } });
            auto program = makeTerrainProgram(scene);
            auto walls = makeReceiverProgram(scene, false);
            ASSERT_NE(program, nullptr);
            ASSERT_NE(walls, nullptr);
            TerrainFixture fixture = makeTerrainFixture(scene, *program);
            auto layer = makeTerrainLayer(*program, true, 255);
            auto coverage = makePixels(512, 1, GL_RGBA, std::vector<unsigned char>(std::size_t{ 512 } * 4, 255));
            constexpr std::array<unsigned char, 3> weights{ 0, 64, 255 };
            for (int column = 0; column < coverage->s(); ++column)
                coverage->data(column, 0)[3] = weights[column % weights.size()];
            layer->setTextureAttribute(1, makeTexture(coverage));
            fixture.mTerrain->setPasses({ layer });
            fixture.mRoot->removeChildren(1, fixture.mRoot->getNumChildren() - 1);
            fixture.mRoot->addChild(scene.mScene->createTerrainChunk(*fixture.mTerrain, osg::Vec3d(), false));
            auto wall = makeQuadNode(*walls, osg::Vec3f(-100.f, 0.f, 0.f), osg::Vec3f(200.f, 0.f, 0.f),
                osg::Vec3f(0.f, 0.f, 200.f), nullptr, Mask_Static);
            scene.mScene->capture(*wall, GpuProducer::Animation, Mask_Static);
            scene.mScene->getNode()->addChild(wall);

            if (arm != Candidate)
            {
                auto& device = GpuSceneVkFixture::device(*scene.mScene);
                const auto instanced = scene.mShaders.getInstancedProgram(
                    *program, GpuScene::sMaterialMode, false, SceneUtil::sharesFirstUv(*fixture.mTerrain));
                ASSERT_NE(instanced, nullptr);
                const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
                ASSERT_TRUE(std::any_of(
                    buckets.begin(), buckets.end(), [&](const auto& bucket) { return bucket.mProgram == instanced; }));
                const auto original = device.twin(*scene.mScene, *instanced);
                ASSERT_NE(original, nullptr);
                auto source = scene.mShaders.getSpirvSource(*original, Shader::SpirvStage::Fragment);
                ASSERT_TRUE(source.has_value());
                const std::size_t main = source->find("void main()");
                ASSERT_NE(main, std::string::npos);
                ASSERT_NE(source->find("applyShadowDebugOverlay();", main), std::string::npos);
                const std::string guard = "if (contributes)";
                unsigned int guards = 0;
                for (std::size_t at = source->find(guard, main); at < source->find("applyShadowDebugOverlay();", main);
                     at = source->find(guard, at + 1))
                {
                    source->replace(at, guard.size(), "if (true)");
                    ++guards;
                }
                ASSERT_EQ(guards, 2u);
                if (arm == Marked)
                    source->insert(
                        source->find("applyShadowDebugOverlay();", main), "osg_FragColor.rgb = vec3(0.0, 1.0, 0.0);\n");
                if (arm == WetFilm)
                    source->insert(source->find("applyShadowDebugOverlay();", main),
                        "osg_FragColor.rgb = vec3(water.wet, "
                        "10.0 * surfaceReflection(passViewPos, viewNormal, water).r, 0.0);\n");
                const auto code = scene.mShaders.compileSpirv(
                    Shader::SpirvStage::Fragment, original->mTarget, *source, "terrain-colour-reference");
                ASSERT_TRUE(code.has_value());
                auto reference = std::make_shared<Shader::SpirvProgram>(*original);
                reference->mFragment = *code;
                reference->mFragmentHash = Shader::makeSpirvKey(
                    Shader::SpirvStage::Fragment, original->mTarget, *source, Shader::getSpirvCompilerVersion())
                                               .mHash;
                unsigned int replaced = 0;
                for (auto& [key, twin] : device.mTwins)
                    if (twin == original)
                    {
                        twin = reference;
                        ++replaced;
                    }
                ASSERT_GT(replaced, 0u);
            }
            auto state = atmosphere;
            if (arm == Clear)
            {
                state.mAerial.w() = -1.f;
                state.mFogStart = 100000.f;
                state.mFogEnd = 200000.f;
            }
            if (arm == Dry)
                state.mWeather.mSurfaceStrength = 0.f;
            pixels[arm] = renderTerrainFrame(
                value, scene, *fixture.mRoot, *fixture.mView, false, VK_SAMPLE_COUNT_1_BIT, &state, &roof);
            ASSERT_EQ(pixels[arm].size(), std::size_t{ sTerrainWidth } * sTerrainWidth * 4);
        }
        std::array<std::size_t, 3> seen{};
        int largest = 0;
        for (std::size_t index = 0; index < pixels[Candidate].size(); ++index)
        {
            largest = std::max(largest,
                std::abs(
                    std::to_integer<int>(pixels[Candidate][index]) - std::to_integer<int>(pixels[Reference][index])));
            if (index % 4 == 3)
            {
                const int alpha = std::to_integer<int>(pixels[Candidate][index]);
                ++seen[alpha == 0 ? 0 : (alpha == 255 ? 2 : 1)];
            }
        }
        EXPECT_LE(largest, 1);
        for (const std::size_t count : seen)
            EXPECT_GT(count, 100u);
        float wet = 0.f;
        float reflected = 0.f;
        for (std::uint32_t row = sTerrainWidth / 2 + 2; row + 4 < sTerrainWidth; ++row)
            for (std::uint32_t column = 4; column + 4 < sTerrainWidth; ++column)
            {
                wet = std::max(wet, redAt(pixels[WetFilm], column, row));
                const auto green = pixels[WetFilm][(std::size_t{ row } * sTerrainWidth + column) * 4 + 1];
                reflected = std::max(reflected, std::to_integer<int>(green) / 255.f);
            }
        EXPECT_GT(wet, 0.9f);
        EXPECT_GT(reflected, 0.01f);
        for (const unsigned int arm : { Marked, Clear, Dry, Unoccluded })
        {
            SCOPED_TRACE(arm);
            float gap = 0.f;
            for (std::uint32_t row = sTerrainWidth / 2 + 2; row + 4 < sTerrainWidth; ++row)
                for (std::uint32_t column = 4; column + 4 < sTerrainWidth; ++column)
                    gap = std::max(
                        gap, std::abs(redAt(pixels[Reference], column, row) - redAt(pixels[arm], column, row)));
            EXPECT_GT(gap, arm == Marked ? 0.1f : 1.f / 255.f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, fades_terrain_detail_to_the_composite)
    {
        Device& value = shared();

        const std::vector<std::byte> composite = renderDetailTerrain(value, false, 0.f);
        const std::vector<std::byte> detailed = renderDetailTerrain(value, true, 0.f);
        // Every visible ground point lies past 170 units.
        const std::vector<std::byte> faded = renderDetailTerrain(value, true, 100.f);
        const std::size_t size = std::size_t{ sTerrainWidth } * sTerrainWidth * 4;
        ASSERT_EQ(composite.size(), size);
        ASSERT_EQ(detailed.size(), size);
        ASSERT_EQ(faded.size(), size);
        const float detailGap = largestRedGap(detailed, composite);
        const float fadedGap = largestRedGap(faded, composite);
        EXPECT_GT(detailGap, 0.1f) << detailGap;
        EXPECT_LE(fadedGap, 2.f / 255.f) << fadedGap;
    }

    TEST_F(MWRenderGpuSceneVk, respects_cutout_particle_depth)
    {
        Device& value = shared();

        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            for (const unsigned int layers : { 1u, 14u })
            {
                SCOPED_TRACE(layers);
                SCOPED_TRACE(samples);
                Scene scene(value, { { "forcePPL", "1" } });
                auto program = makeTerrainProgram(scene);
                ASSERT_NE(program, nullptr);
                TerrainFixture fixture = makeTerrainFixture(scene, *program);
                Terrain::TerrainDrawable::PassVector passes{ makeTerrainLayer(*program, true, layers == 1 ? 255 : 0) };
                while (passes.size() < layers)
                    passes.push_back(makeTerrainLayer(*program, false, passes.size() + 1 == layers ? 255 : 0));
                fixture.mTerrain->setPasses(passes);
                fixture.mRoot->removeChildren(1, fixture.mRoot->getNumChildren() - 1);
                fixture.mRoot->addChild(scene.mScene->createTerrainChunk(*fixture.mTerrain, osg::Vec3d(), false));

                TestingOpenMW::ShaderTemplate shader = TestingOpenMW::shaderTemplates().front();
                shader.mDefines["particle"] = "1";
                shader.mDefines["diffuseMap"] = "0";
                shader.mDefines["disableNormals"] = "1";
                shader.mDefines["softParticles"] = "0";
                shader.mDefines["particleOcclusion"] = "0";
                shader.mDefines["exponentialFog"] = "0";
                shader.mDefines["radialFog"] = "0";
                shader.mDefines["skyBlending"] = "0";
                shader.mDefines["useTreeAnim"] = "0";
                shader.mDefines["alphaToCoverage"] = "0";
                auto particleProgram
                    = scene.mShaders.getProgram("objects", shader.mDefines, nullptr, {}, shader.mCapabilities);
                ASSERT_NE(particleProgram, nullptr);
                osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
                particles->setCullingActive(false);
                auto& particle = particles->getDefaultParticleTemplate();
                particle.setLifeTime(100.f);
                particle.setSizeRange(osgParticle::rangef(15.f, 15.f));
                particle.setColorRange(
                    osgParticle::rangev4(osg::Vec4f(1.f, 0.f, 0.f, 1.f), osg::Vec4f(1.f, 0.f, 0.f, 1.f)));
                particle.setAlphaRange(osgParticle::rangef(1.f, 1.f));
                for (const osg::Vec3f position : { osg::Vec3f(-45.f, 0.f, 40.f), osg::Vec3f(45.f, 0.f, -40.f) })
                    particles->createParticle(nullptr)->setPosition(position);
                osg::NodeVisitor visitor;
                particles->update(0.0, visitor);
                auto* state = particles->getOrCreateStateSet();
                osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
                material->setVertexColorMode(SceneUtil::VertexColorModes::AmbientAndDiffuse);
                state->setAttributeAndModes(material, osg::StateAttribute::ON);
                material->setStateSet(state);
                state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
                state->setAttributeAndModes(particleProgram, osg::StateAttribute::ON);
                state->setAttributeAndModes(
                    new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false), osg::StateAttribute::ON);
                state->setAttributeAndModes(
                    new osg::AlphaFunc(osg::AlphaFunc::GREATER, 40.f / 255.f), osg::StateAttribute::ON);
                state->setMode(GL_BLEND, osg::StateAttribute::OFF);
                state->addUniform(new osg::Uniform("alphaRef", 40.f / 255.f));
                state->addUniform(new osg::Uniform("alpha", 1.f));
                state->addUniform(new osg::Uniform("actorFade", 1.f));
                scene.mScene->capture(*particles, GpuProducer::Animation);
                fixture.mRoot->addChild(particles);
                const auto pixels = renderTerrainFrame(value, scene, *fixture.mRoot, *fixture.mView, false, samples);
                const auto green = [&](const osg::Vec3d& point) {
                    const osg::Vec3d ndc
                        = point * fixture.mView->getViewMatrix() * fixture.mView->getProjectionMatrix();
                    const auto column = static_cast<unsigned int>((ndc.x() * 0.5 + 0.5) * sTerrainWidth);
                    const auto row = static_cast<unsigned int>((0.5 - ndc.y() * 0.5) * sTerrainWidth);
                    return std::to_integer<int>(pixels[(row * sTerrainWidth + column) * 4 + 1]);
                };
                EXPECT_LT(green(osg::Vec3d(-45.f, 0.f, 40.f)), 10);
                EXPECT_GT(green(osg::Vec3d(45.f, 0.f, -40.f)), 240);
            }
    }

    TEST_F(MWRenderGpuSceneVk, draws_every_terrain_layer_before_the_resolve)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeTerrainProgram(scene);
        ASSERT_NE(program, nullptr);
        // Vanilla chunks reach fourteen layers, past the special bins.
        constexpr std::size_t layers = 14;
        osg::ref_ptr<Terrain::TerrainDrawable> terrain = makeTerrainChunk(*program, 4000.f);
        Terrain::TerrainDrawable::PassVector passes{ makeTerrainLayer(*program, true, 255) };
        while (passes.size() < layers)
            passes.push_back(makeTerrainLayer(*program, false, 0));
        terrain->setPasses(passes);
        // Blended objects own the depth sorted bin first.
        osg::ref_ptr<osg::StateSet> blended = makeBin(RenderBin_DepthSorted, "DepthSortedBin", true);
        const GpuScene::Id sorted = GpuSceneVkFixture::bucket(*scene.mScene, *blended, *program);
        ASSERT_EQ(GpuSceneVkFixture::buckets(*scene.mScene)[sorted].mOrder, GpuSceneVkFixture::BinOrder::Depth);
        const std::size_t first = GpuSceneVkFixture::bucketCount(*scene.mScene);
        ASSERT_NE(scene.mScene->createTerrainChunk(*terrain, osg::Vec3d(), false), nullptr);

        std::vector<GpuSceneVkFixture::Bucket>& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
        ASSERT_EQ(buckets.size(), first + layers);
        for (std::size_t layer = 0; layer < layers; ++layer)
        {
            GpuSceneVkFixture::Bucket& bucket = buckets[first + layer];
            EXPECT_EQ(bucket.mOrder, GpuSceneVkFixture::BinOrder::State) << layer;
            bucket.mCommandOffset = static_cast<std::uint32_t>(layer);
            bucket.mCommandCount = 1;
        }
        GpuSceneVkFixture::device(*scene.mScene).mCommandCount = static_cast<std::uint32_t>(layers);

        // Every layer reaches the opaque copy, once.
        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::BeforeResolve);
        for (std::size_t layer = 0; layer < layers; ++layer)
            EXPECT_EQ(std::count_if(ranges.begin(), ranges.end(),
                          [&](const GpuSceneVkFixture::Range& range) { return range.mBucket == first + layer; }),
                1)
                << layer;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::AfterResolve);
        EXPECT_TRUE(ranges.empty()) << ranges.size();
    }

    TEST_F(MWRenderGpuSceneVk, keeps_queued_occlusion_policy)
    {
        for (const auto group :
            { &Settings::ClassicGroups::mWater, &Settings::ClassicGroups::mWeather, &Settings::ClassicGroups::mLighting,
                &Settings::ClassicGroups::mShadows, &Settings::ClassicGroups::mParticles })
        {
            Settings::ClassicGroups classic{ true, true, true, true, true };
            std::deque<Clockwork::FramePacket> queued;
            queued.emplace_back(classic);
            classic.*group = false;
            queued.emplace_back(classic);
            classic.*group = true;
            queued.emplace_back(classic);
            for (const bool expected : { true, false, true })
            {
                EXPECT_EQ(queued.front().mClassicOcclusion, expected);
                queued.pop_front();
            }
        }
        Clockwork::OcclusionPolicy policy;
        const unsigned before = policy.epoch();
        policy.reset();
        EXPECT_TRUE(policy.enabled());
        EXPECT_NE(policy.epoch(), before);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_early_depth_consumers)
    {
        const Clockwork::FramePacket classic(Settings::ClassicGroups{ true, true, true, true, true });
        Settings::EffectiveShading shading;
        EXPECT_FALSE(classic.depthPrepass(true, false, shading));
        EXPECT_TRUE(classic.depthPrepass(true, true, shading));
        EXPECT_FALSE(classic.depthPrepass(false, true, shading));
        for (const auto group :
            { &Settings::ClassicGroups::mWater, &Settings::ClassicGroups::mWeather, &Settings::ClassicGroups::mLighting,
                &Settings::ClassicGroups::mShadows, &Settings::ClassicGroups::mParticles })
        {
            Settings::ClassicGroups groups{ true, true, true, true, true };
            groups.*group = false;
            const Clockwork::FramePacket upgraded(groups);
            EXPECT_TRUE(upgraded.depthPrepass(true, false, shading));
            EXPECT_FALSE(upgraded.depthPrepass(false, false, shading));
            EXPECT_FALSE(classic.depthPrepass(true, false, shading));
        }
        Clockwork::FramePacket packet = classic;
        packet.mScene.mWireframe = true;
        EXPECT_FALSE(packet.depthPrepass(true, false, shading));
        packet.mScene.mWireframeDepth = true;
        EXPECT_TRUE(packet.depthPrepass(true, false, shading));
        packet = classic;
        packet.mReflectionView = 0;
        EXPECT_TRUE(packet.depthPrepass(true, false, shading));
        packet = classic;
        packet.mSlotSurface = true;
        EXPECT_TRUE(packet.depthPrepass(true, false, shading));
        packet = classic;
        packet.mSlotViews.push_back(0);
        EXPECT_TRUE(packet.depthPrepass(true, false, shading));
        packet = classic;
        packet.mLocal.mCount = 1;
        EXPECT_TRUE(packet.depthPrepass(true, false, shading));
        shading.mAmbientOcclusion = true;
        EXPECT_TRUE(classic.depthPrepass(true, false, shading));
        shading = {};
        shading.mIndirectLight = 0.5f;
        EXPECT_TRUE(classic.depthPrepass(true, false, shading));
        shading = {};
        shading.mLocalWorldShadows = true;
        EXPECT_TRUE(classic.depthPrepass(true, false, shading));
        shading = {};
        shading.mSunBlockers = true;
        EXPECT_FALSE(classic.depthPrepass(true, false, shading));
    }

    /// A scene costed per vertex and fragment, in milliseconds.
    struct OcclusionScene
    {
        double mPyramid = 1;
        double mVertex = 1e-6;
        double mFragment = 1e-6;
        double mVertices = 1e6;
        double mHiddenVertices = 0;
        double mFragments = 1e6;
        double mOverdraw = 1;
        /// Measured off cost over the modelled one.
        double mOffScale = 1;
        /// Hi-Z frames' sun shadow maps; casters tested and hidden.
        double mShadow = 0;
        double mCasters = 0;
        double mCastersHidden = 0;
        /// Measured off shadow cost over the modelled one.
        double mShadowScale = 1;

        double shadow(bool seeded) const
        {
            if (seeded)
                return mShadow;
            return mShadow * (1 + mCastersHidden / std::max(mCasters, 1.)) * mShadowScale;
        }

        double cost(bool seeded) const
        {
            if (seeded)
                return mPyramid + 2 * mVertex * mVertices + mFragment * mFragments + shadow(true);
            return mVertex * (mVertices + mHiddenVertices) + mFragment * mFragments * mOverdraw + shadow(false);
        }

        Clockwork::OcclusionSample sample(bool seeded) const
        {
            Clockwork::OcclusionSample sample;
            sample.mSeeded = seeded;
            sample.mScreen = mFragments;
            if (seeded)
            {
                sample.mPyramid = mPyramid * 1e-3;
                sample.mPrepass = mVertex * mVertices * 1e-3;
                sample.mOpaque = (mVertex * mVertices + mFragment * mFragments) * 1e-3;
                sample.mPrepassVertices = mVertices;
                sample.mPrepassSamples = mFragments * mOverdraw;
                sample.mVertices = mVertices;
                sample.mFragments = mFragments;
                sample.mSamples = mFragments;
                sample.mHidden = mHiddenVertices / 100;
                sample.mDrawn = mVertices / 100;
                sample.mShadow = mShadow * 1e-3;
                sample.mCasters = mCasters;
                sample.mCastersHidden = mCastersHidden;
                return sample;
            }
            sample.mOpaque = (cost(false) - shadow(false)) * mOffScale * 1e-3;
            sample.mShadow = shadow(false) * mOffScale * 1e-3;
            sample.mVertices = mVertices + mHiddenVertices;
            sample.mFragments = mFragments * mOverdraw;
            sample.mSamples = mFragments * mOverdraw;
            return sample;
        }
    };

    // Shapes of the R9's B04 and B03 frames.
    const OcclusionScene sB04{ 4.4, 0.9e-6, 1.2e-6, 10e6, 0.4e6, 3e6, 1.3 };
    const OcclusionScene sB03{ 1.2, 0.3e-6, 1e-6, 3e6, 15e6, 2e6, 2.5 };

    /// Hi-Z wins only through the casters it hides.
    OcclusionScene shadowed()
    {
        OcclusionScene scene{ 0.6, 0.3e-6, 0.3e-6, 1e6, 0.1e6, 4e6, 1.2 };
        scene.mShadow = 1.5;
        scene.mCasters = 2900;
        scene.mCastersHidden = 1400;
        return scene;
    }

    /// Frames whose counted samples land two frames late.
    struct OcclusionRun
    {
        Clockwork::OcclusionPolicy mPolicy;
        std::deque<std::tuple<unsigned, bool, bool>> mFlight;
        std::vector<bool> mModes;

        void run(unsigned frames, const OcclusionScene& scene, bool deliver = true)
        {
            for (unsigned i = 0; i < frames; ++i)
            {
                const bool mode = mPolicy.next();
                mModes.push_back(mode);
                mFlight.emplace_back(mPolicy.epoch(), mode, mPolicy.counting());
                if (mFlight.size() <= 2)
                    continue;
                const auto [epoch, seeded, counted] = mFlight.front();
                mFlight.pop_front();
                if (counted && deliver)
                    mPolicy.observe(epoch, scene.sample(seeded));
            }
        }

        std::size_t count(bool mode, std::size_t first = 0) const
        {
            return static_cast<std::size_t>(std::count(mModes.begin() + first, mModes.end(), mode));
        }

        /// First frame from which the mode holds.
        std::size_t settled(bool mode) const
        {
            std::size_t frame = mModes.size();
            while (frame > 0 && mModes[frame - 1] == mode)
                --frame;
            return frame;
        }
    };

    TEST_F(MWRenderGpuSceneVk, predicts_each_hi_z_mode_from_the_other)
    {
        for (const OcclusionScene& scene : { sB04, sB03, shadowed() })
        {
            const Clockwork::OcclusionSample on = scene.sample(true);
            const Clockwork::OcclusionTerms terms = Clockwork::OcclusionPolicy::terms(on);
            const Clockwork::OcclusionCosts fromOn = Clockwork::OcclusionPolicy::costs(on, terms);
            EXPECT_NEAR(fromOn.mOn * 1e3, scene.cost(true), 1e-9);
            EXPECT_NEAR(fromOn.mOff * 1e3, scene.cost(false), 1e-9);
            const Clockwork::OcclusionCosts fromOff = Clockwork::OcclusionPolicy::costs(scene.sample(false), terms);
            EXPECT_NEAR(fromOff.mOn * 1e3, scene.cost(true), 1e-9);
            EXPECT_NEAR(fromOff.mOff * 1e3, scene.cost(false), 1e-9);
        }
        EXPECT_LT(sB04.cost(false), sB04.cost(true));
        EXPECT_LT(sB03.cost(true), sB03.cost(false));
    }

    TEST_F(MWRenderGpuSceneVk, counts_the_sun_shadow_pass)
    {
        const OcclusionScene scene = shadowed();
        OcclusionScene unshadowed = scene;
        unshadowed.mShadow = 0;
        // Only the hidden casters favour Hi-Z.
        EXPECT_LT(unshadowed.cost(false), unshadowed.cost(true));
        EXPECT_LT(scene.cost(true), scene.cost(false));
        const Clockwork::OcclusionSample on = scene.sample(true);
        const Clockwork::OcclusionTerms terms = Clockwork::OcclusionPolicy::terms(on);
        EXPECT_NEAR(terms.mCasters, 1400. / 2900., 1e-12);
        const Clockwork::OcclusionCosts fromOn = Clockwork::OcclusionPolicy::costs(on, terms);
        const Clockwork::OcclusionCosts fromOnBare = Clockwork::OcclusionPolicy::costs(unshadowed.sample(true), terms);
        EXPECT_NEAR((fromOn.mOn - fromOnBare.mOn) * 1e3, 1.5, 1e-9);
        EXPECT_NEAR((fromOn.mOff - fromOnBare.mOff) * 1e3, 1.5 * (1 + 1400. / 2900.), 1e-9);
        const Clockwork::OcclusionCosts fromOff = Clockwork::OcclusionPolicy::costs(scene.sample(false), terms);
        const Clockwork::OcclusionCosts fromOffBare
            = Clockwork::OcclusionPolicy::costs(unshadowed.sample(false), terms);
        EXPECT_NEAR((fromOff.mOff - fromOffBare.mOff) * 1e3, scene.shadow(false), 1e-9);
        EXPECT_NEAR((fromOff.mOn - fromOffBare.mOn) * 1e3, 1.5, 1e-9);
    }

    /// Scales the geometry, as turning toward more of it does.
    OcclusionScene scaled(OcclusionScene scene, double factor)
    {
        scene.mVertices *= factor;
        scene.mHiddenVertices *= factor;
        scene.mFragments *= factor;
        return scene;
    }

    using Policy = Clockwork::OcclusionPolicy;

    TEST_F(MWRenderGpuSceneVk, switches_off_where_hi_z_hides_little)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB04);
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_TRUE(run.mPolicy.held());
        EXPECT_GE(run.settled(false), Policy::sWarm);
        EXPECT_LE(run.settled(false), 5 * Policy::sStride);
        const std::size_t first = run.mModes.size();
        // A settled choice runs no Hi-Z frame again.
        run.run(Policy::sProbeGap * 32, sB04);
        EXPECT_EQ(run.count(true, first), 0u);
        EXPECT_EQ(run.mPolicy.trials(), 1u);
        EXPECT_EQ(run.mPolicy.probes(), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_hi_z_where_it_hides_most)
    {
        OcclusionRun run;
        run.run(Policy::sProbeGap * 32, sB03);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(false), 0u);
        EXPECT_EQ(run.mPolicy.trials(), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_each_mode_while_turning)
    {
        for (const OcclusionScene& scene : { sB04, sB03 })
        {
            OcclusionRun run;
            run.run(Policy::sFresh, scene);
            const bool mode = run.mPolicy.enabled();
            const unsigned trials = run.mPolicy.trials();
            const std::size_t first = run.mModes.size();
            // Costs swing by half either way while the camera turns.
            for (unsigned step = 0; step < 1024; ++step)
                run.run(Policy::sStride, scaled(scene, 1 + 0.5 * std::sin(step * 0.05)));
            EXPECT_EQ(run.count(!mode, first), 0u);
            EXPECT_EQ(run.mPolicy.trials(), trials);
            EXPECT_EQ(run.mPolicy.probes(), 0u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, turns_into_another_scene_once)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB04);
        ASSERT_FALSE(run.mPolicy.enabled());
        const std::size_t first = run.mModes.size();
        // The off model notices stale terms and probes once.
        run.run(Policy::sProbeGap * 4, sB03);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.mPolicy.trials(), 2u);
        EXPECT_EQ(run.mPolicy.probes(), 1u);
        EXPECT_LE(run.count(false, first), Policy::sProbeGap + 64);
    }

    TEST_F(MWRenderGpuSceneVk, ignores_warm_up_frames)
    {
        // Hi-Z frames cost three times more while drivers warm up.
        OcclusionScene warm = sB03;
        warm.mPyramid = sB03.cost(true) * 3 - (sB03.cost(true) - sB03.mPyramid);
        OcclusionRun run;
        run.run(Policy::sWarm + 8, warm);
        run.run(Policy::sProbeGap * 4, sB03);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(false), 0u);
        EXPECT_EQ(run.mPolicy.trials(), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, ignores_single_slow_samples)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB03);
        OcclusionScene slow = sB03;
        slow.mPyramid = sB03.cost(true) * 4;
        for (unsigned i = 0; i < 64; ++i)
        {
            run.run(Policy::sStride * 3, sB03);
            run.run(Policy::sStride, slow);
        }
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(false), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, switches_within_frames_of_view_jumps)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB04);
        ASSERT_FALSE(run.mPolicy.enabled());
        run.mPolicy.reset();
        std::size_t first = run.mModes.size();
        run.run(Policy::sFresh, sB03);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_LE(run.settled(true) - first, 6 * Policy::sStride);
        run.mPolicy.reset();
        first = run.mModes.size();
        run.run(Policy::sFresh, sB04);
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_LE(run.settled(false) - first, 5 * Policy::sStride);
    }

    TEST_F(MWRenderGpuSceneVk, confirms_a_winning_hi_z_switch)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB04);
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_TRUE(run.mPolicy.held());
        EXPECT_GT(run.mPolicy.measured(true), run.mPolicy.measured(false));
        EXPECT_NEAR(run.mPolicy.measured(false) * 1e3, sB04.cost(false), 1e-9);
    }

    TEST_F(MWRenderGpuSceneVk, confirms_cheaper_unsettled_trials)
    {
        OcclusionRun run;
        while (run.mPolicy.enabled() && run.mModes.size() < Policy::sFresh)
            run.run(1, sB04);
        ASSERT_FALSE(run.mPolicy.enabled());
        // Off frames swing by a quarter while they warm up.
        OcclusionScene warm = sB04;
        warm.mOffScale = 1.25;
        for (unsigned i = 0; i < Policy::sTrial / Policy::sEarly; ++i)
        {
            run.run(Policy::sEarly, i % 2 == 0 ? warm : sB04);
            if (run.mPolicy.held())
                break;
        }
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_TRUE(run.mPolicy.held());
        EXPECT_EQ(run.mPolicy.reverts(), 0u);
        EXPECT_LE(run.mModes.size(), 5 * Policy::sStride + 16);
    }

    TEST_F(MWRenderGpuSceneVk, reverts_a_losing_hi_z_switch)
    {
        // The model predicts off cheaper; off measures dearer.
        OcclusionScene wrong = sB04;
        wrong.mOffScale = sB04.cost(true) / sB04.cost(false) * 1.5;
        OcclusionRun run;
        run.run(Policy::sProbeGap * 4, wrong);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_TRUE(run.mPolicy.held());
        EXPECT_EQ(run.mPolicy.trials(), 1u);
        EXPECT_EQ(run.mPolicy.reverts(), 1u);
        EXPECT_LE(run.count(false), 20u);
        // The measured scale keeps moving views from trying again.
        for (unsigned step = 0; step < 1024; ++step)
            run.run(Policy::sStride, scaled(wrong, 1 + 0.5 * std::sin(step * 0.05)));
        EXPECT_EQ(run.mPolicy.trials(), 1u);
        // A view jump clears the hold.
        run.mPolicy.reset();
        EXPECT_FALSE(run.mPolicy.held());
        const std::size_t first = run.mModes.size();
        run.run(Policy::sFresh, sB04);
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_LE(run.settled(false) - first, 5 * Policy::sStride);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_hi_z_for_hidden_casters)
    {
        const OcclusionScene scene = shadowed();
        OcclusionRun run;
        run.run(Policy::sProbeGap * 4, scene);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(false), 0u);
        EXPECT_EQ(run.mPolicy.trials(), 0u);
        // Without the shadow pass the same frames switch off.
        OcclusionScene unshadowed = scene;
        unshadowed.mShadow = 0;
        OcclusionRun bare;
        bare.run(Policy::sFresh, unshadowed);
        EXPECT_FALSE(bare.mPolicy.enabled());
    }

    TEST_F(MWRenderGpuSceneVk, settles_trials_on_shadowed_totals)
    {
        // Hi-Z hides no casters; off saves main pass work.
        OcclusionScene scene = sB04;
        scene.mShadow = 3;
        scene.mCasters = 300;
        OcclusionRun kept;
        kept.run(Policy::sFresh, scene);
        EXPECT_FALSE(kept.mPolicy.enabled());
        EXPECT_TRUE(kept.mPolicy.held());
        EXPECT_EQ(kept.mPolicy.reverts(), 0u);
        EXPECT_NEAR(kept.mPolicy.measured(false) * 1e3, scene.cost(false), 1e-9);
        // Off shadows cost more than the main pass saves.
        const double saved = sB04.cost(true) - sB04.cost(false);
        scene.mShadowScale = 1 + 1.5 * saved / scene.mShadow;
        ASSERT_LT(scene.cost(true), scene.cost(false));
        ASSERT_LT(scene.cost(false) - scene.shadow(false), scene.cost(true) - scene.shadow(true));
        OcclusionRun reverted;
        reverted.run(Policy::sProbeGap * 4, scene);
        EXPECT_TRUE(reverted.mPolicy.enabled());
        EXPECT_TRUE(reverted.mPolicy.held());
        EXPECT_EQ(reverted.mPolicy.trials(), 1u);
        EXPECT_EQ(reverted.mPolicy.reverts(), 1u);
        EXPECT_LE(reverted.count(false), 20u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_hi_z_through_cost_ties)
    {
        OcclusionScene tie = sB04;
        tie.mPyramid = sB04.cost(false) - (sB04.cost(true) - sB04.mPyramid) + 0.5;
        OcclusionRun run;
        run.run(Policy::sProbeGap, tie);
        EXPECT_TRUE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(false), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_hi_z_off_without_statistics)
    {
        Policy policy;
        policy.setSupported(false);
        for (unsigned i = 0; i < Policy::sProbeGap * 2; ++i)
        {
            EXPECT_FALSE(policy.next());
            EXPECT_FALSE(policy.counting());
            EXPECT_EQ(policy.observe(policy.epoch(), sB03.sample(true)), Policy::Event::None);
        }
        policy.restart();
        EXPECT_FALSE(policy.next());
        EXPECT_FALSE(policy.enabled());
        EXPECT_EQ(policy.probes(), 0u);
        EXPECT_EQ(policy.trials(), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, rejects_stale_and_invalid_samples)
    {
        Policy policy;
        const unsigned stale = policy.epoch();
        policy.reset();
        Clockwork::OcclusionSample broken = sB04.sample(true);
        broken.mPrepass = std::nan("");
        Clockwork::OcclusionSample negative = sB04.sample(true);
        negative.mVertices = -1;
        for (unsigned i = 0; i < 64; ++i)
        {
            policy.next();
            EXPECT_EQ(policy.observe(stale, sB04.sample(true)), Policy::Event::None);
            EXPECT_EQ(policy.observe(policy.epoch(), broken), Policy::Event::None);
            EXPECT_EQ(policy.observe(policy.epoch(), negative), Policy::Event::None);
        }
        EXPECT_TRUE(policy.enabled());
        EXPECT_EQ(policy.last().mOn, 0.);
        EXPECT_EQ(policy.last().mOff, 0.);
    }

    TEST_F(MWRenderGpuSceneVk, retries_lost_hi_z_probes)
    {
        OcclusionRun run;
        run.run(Policy::sFresh, sB04);
        ASSERT_FALSE(run.mPolicy.enabled());
        run.mPolicy.reset();
        const std::size_t first = run.mModes.size();
        // A teleport's off frames probe for terms; lost probes retry.
        run.run(Policy::sFresh, sB03, false);
        EXPECT_FALSE(run.mPolicy.enabled());
        EXPECT_EQ(run.count(true, first), Policy::sFresh / Policy::sWarm);
        run.run(Policy::sProbeGap * 2, sB03, false);
        EXPECT_EQ(run.count(true, first), Policy::sFresh / Policy::sWarm + 2);
    }

    TEST_F(MWRenderGpuSceneVk, seeds_the_cull_and_drops_it_next_frame)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, 0.f, 0.5f);
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(source, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        scene.mScene->setOcclusionEnabled(true);

        const auto record = [&](unsigned int frame, std::size_t slot, bool allow = true) {
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot, allow);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        };
        // The main camera's cull asks for occlusion.
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        record(0, 0);
        EXPECT_TRUE(scene.mScene->occlusionSeeded());

        // A frame culling nothing resolves nothing.
        record(1, 1);
        EXPECT_FALSE(scene.mScene->occlusionSeeded());

        cullFrame(*root, *view, 2);
        scene.mScene->sealFrame(2);
        record(2, 0, false);
        EXPECT_FALSE(scene.mScene->occlusionSeeded());
        cullFrame(*root, *view, 3);
        scene.mScene->sealFrame(3);
        record(3, 1);
        EXPECT_TRUE(scene.mScene->occlusionSeeded());
        scene.mScene->setOcclusionEnabled(false);
        cullFrame(*root, *view, 4);
        scene.mScene->sealFrame(4);
        record(4, 0);
        EXPECT_FALSE(scene.mScene->occlusionSeeded());
    }

    /// The light the receiver scene's cascade draws along.
    osg::Vec3d receiverLight()
    {
        return osg::Vec3d(1., 1., -1.) / std::sqrt(3.);
    }

    constexpr std::uint32_t sReceiverWidth = 128;

    struct ReceiverFrame
    {
        ShadowRender mRender;
        std::uint32_t mTested = 0;
        std::uint32_t mHidden = 0;
        std::vector<std::byte> mDepth;
        osg::Matrixd mViewProj;
    };

    /// A wall hides the floor behind it; four plates cast.
    std::vector<ReceiverFrame> renderReceiverScene(Device& value, std::span<const bool> modes, bool coupled = false)
    {
        CasterScene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        EXPECT_NE(program, nullptr);
        osg::Group* const shared = scene.mScene->getNode();
        const auto add = [&](const osg::Vec3f& corner, const osg::Vec3f& across, const osg::Vec3f& along,
                             unsigned int mask) {
            osg::ref_ptr<osg::Group> node = makeQuadNode(*program, corner, across, along, nullptr, mask);
            // Static chunks take the cull, as a town's do.
            std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*node, ~0u, false);
            ASSERT_NE(source, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            shared->addChild(
                scene.mScene->createChunk(std::move(instances), node->getBound(), false, GpuProducer::Animation, mask));
        };
        add(osg::Vec3f(-60.f, -60.f, 0.f), osg::Vec3f(120.f, 0.f, 0.f), osg::Vec3f(0.f, 120.f, 0.f), Mask_Static);
        add(osg::Vec3f(-60.f, 10.f, 0.f), osg::Vec3f(120.f, 0.f, 0.f), osg::Vec3f(0.f, 0.f, 60.f), Mask_Static);
        // Behind the wall, behind the camera, open, beside the view.
        for (const osg::Vec3f& centre : { osg::Vec3f(-10.f, 25.f, 4.f), osg::Vec3f(-22.f, -55.f, 22.f),
                 osg::Vec3f(10.f, -15.f, 4.f), osg::Vec3f(-28.5f, -27.f, 12.f) })
            add(centre - osg::Vec3f(2.f, 2.f, 0.f), osg::Vec3f(4.f, 0.f, 0.f), osg::Vec3f(0.f, 4.f, 0.f), Mask_Object);

        osg::ref_ptr<osg::Camera> cascade = makeShadowCamera(0, static_cast<int>(sCascadeWidth));
        cascade->setViewMatrix(osg::Matrixd::lookAt(-receiverLight() * 150., osg::Vec3d(), osg::Vec3d(0., 0., 1.)));
        cascade->setProjectionMatrixAsOrtho(-80., 80., -80., 80., 1., 300.);
        cascade->setCullingMode(cascade->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        cascade->addChild(shared);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(shared);
        root->addChild(cascade);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setViewport(0, 0, static_cast<int>(sReceiverWidth), static_cast<int>(sReceiverWidth));
        view->setProjectionMatrixAsPerspective(60., 1., 1., 300.);
        const osg::Vec3d eye(0., -45., 6.);
        view->setViewMatrix(osg::Matrixd::lookAt(eye, eye + osg::Vec3d(0., 1., -0.18), osg::Vec3d(0., 0., 1.)));
        view->setCullMask(Mask_Scene | Mask_Static | Mask_Object | Mask_RenderToTexture);
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        std::vector<ReceiverFrame> results;
        scene.mScene->setPrepassCamera(view->getCamera());
        scene.mScene->setOcclusionEnabled(true);
        cullFrame(*root, *view, 0);
        const Vulkan::ImageHandle map = makeCascadeTarget(value);
        const DepthTargets targets = makeTargets(value, sReceiverWidth, sReceiverWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        Clockwork::SunCascadeState stored;
        stored.mDepth[0] = map.mView;
        scene.mScene->setSunCascades(stored);
        unsigned frame = 0;
        for (const bool occlusion : modes)
        {
            ++frame;
            const unsigned slot = frame % Vulkan::sFramesInFlight;
            ReceiverFrame result;
            result.mViewProj = view->getViewMatrix() * view->getProjectionMatrix();
            cullFrame(*root, *view, frame);
            const std::optional<ShadowViews> views = captureShadowViews(*view, *cascade);
            EXPECT_TRUE(views.has_value());
            if (!views.has_value())
                break;
            scene.mScene->sealFrame(frame);
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot, occlusion);
            const VkCommandBuffer commands = value.mRing->commands();
            const VkExtent2D size{ sReceiverWidth, sReceiverWidth };

            // Prepass and pyramid first, as frames run.
            Clockwork::DrawPass main = makeShadowPass(sReceiverWidth, sReceiverWidth);
            main.mColourFormat = targets.mColour.mFormat;
            main.mDepthFormat = targets.mDepth.mFormat;
            main.mCamera = views->mMain.mCamera.get();
            main.mScene.mFar = 300.f;
            main.mScene.mFogStart = 2400.f;
            main.mScene.mFogEnd = 4800.f;
            EXPECT_EQ(scene.mScene->occlusionSeeded(), occlusion);
            if (occlusion)
            {
                main.mPhase = Clockwork::DrawPhase::PrepassSeed;
                Clockwork::drawPrepass(
                    value.mDevice->commands(), commands, *scene.mScene, targets.mDepth, size, main, true);
                scene.mScene->resolveOcclusion(scene.mScene->buildPyramid(targets.mDepth));
            }
            const Clockwork::FramePacket packet(Settings::ClassicGroups{ true, true, true, true, true });
            const bool rest = !coupled || packet.depthPrepass(true, scene.mScene->occlusionSeeded(), {});
            EXPECT_EQ(rest, !coupled || occlusion);
            if (rest)
            {
                main.mPhase = Clockwork::DrawPhase::Prepass;
                Clockwork::drawPrepass(
                    value.mDevice->commands(), commands, *scene.mScene, targets.mDepth, size, main, !occlusion);
            }
            main.mPhase = Clockwork::DrawPhase::All;

            Clockwork::DrawPass cast = makeShadowPass(map.mWidth, map.mHeight);
            cast.mDepthFormat = map.mFormat;
            cast.mCamera = views->mCascade.mCamera.get();
            cast.mShadowMap = 0;
            cast.mProjection = views->mCascade.mProjection;
            cast.mCasting = Clockwork::ShadowCasting{ 1.1f, 4.f, false };
            Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), map, cast, false, 1.f);

            main.mShadows[0] = Clockwork::shadowSpace(views->mMain, views->mCascade);
            main.mShadows[0].mImage = map.mView;
            main.mShadowDistance = 1.e6f;
            main.mShadowFade = 1.e6f;
            main.mScene.mWeather.mSunSoft = scene.mSunSoft;
            VkClearColorValue clear{};
            clear.float32[3] = 0.73f;
            Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
                targets.mDepth, targets.mOpaque, size, clear, main, false, occlusion || rest);
            imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            result.mRender.mWidth = sReceiverWidth;
            result.mRender.mHeight = sReceiverWidth;
            result.mRender.mPixels = readLevel(
                value, (frame + 1) % Vulkan::sFramesInFlight, targets.mColour, 0, sReceiverWidth * sReceiverWidth * 4);
            if (coupled)
                result.mDepth = readLevel(value, (frame + 1) % Vulkan::sFramesInFlight, targets.mOpaque, 0,
                    sReceiverWidth * sReceiverWidth * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
            std::vector<std::uint32_t> counts;
            GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            device.readCounts(counts);
            value.mDevice->waitIdle();
            result.mTested = device.mOccluded[3];
            result.mHidden = device.mOccluded[3 + Vulkan::Bindings::sShadowCascades];
            results.push_back(std::move(result));
        }
        dropTargets(value, targets);
        Vulkan::destroyTarget(*value.mDevice, map);
        return results;
    }

    /// The main pass's red at a world point.
    float shadeAtWorld(const ReceiverFrame& frame, const osg::Vec3d& point)
    {
        const osg::Vec3d ndc = point * frame.mViewProj;
        EXPECT_LT(std::abs(ndc.x()), 1.) << point.x() << ',' << point.y();
        EXPECT_LT(std::abs(ndc.y()), 1.) << point.x() << ',' << point.y();
        return shade(frame.mRender, static_cast<float>(ndc.x() * 0.5 + 0.5), static_cast<float>(0.5 - ndc.y() * 0.5));
    }

    TEST_F(MWRenderGpuSceneVk, preserves_unprepassed_receivers)
    {
        Device& value = shared();
        constexpr std::array modes{ true, false, true };
        const std::vector<ReceiverFrame> frames = renderReceiverScene(value, modes, true);
        ASSERT_EQ(frames.size(), modes.size());
        ASSERT_EQ(frames.front().mDepth.size(), sReceiverWidth * sReceiverWidth * 4);
        for (unsigned i = 0; i < frames.size(); ++i)
        {
            EXPECT_EQ(frames[i].mTested, modes[i] ? 6u : 0u);
            EXPECT_EQ(frames[i].mRender.mPixels, frames.front().mRender.mPixels);
            EXPECT_EQ(frames[i].mDepth, frames.front().mDepth);
            EXPECT_GT(shadeAtWorld(frames[i], osg::Vec3d(-5., -20., 0.)), 0.7f);
            EXPECT_LT(shadeAtWorld(frames[i], osg::Vec3d(0., -33., 0.)), 0.3f);
            EXPECT_LT(shadeAtWorld(frames[i], osg::Vec3d(14., -11., 0.)), 0.3f);
            EXPECT_LT(shadeAtWorld(frames[i], osg::Vec3d(-16.5, -15., 0.)), 0.3f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, culls_hidden_shadow_casters)
    {
        Device& value = shared();

        constexpr std::array modes{ true, false, true };
        const std::vector<ReceiverFrame> frames = renderReceiverScene(value, modes);
        ASSERT_EQ(frames.size(), modes.size());
        for (unsigned i = 0; i < frames.size(); ++i)
        {
            EXPECT_EQ(frames[i].mTested, modes[i] ? 6u : 0u);
            if (modes[i])
            {
                EXPECT_EQ(frames[i].mHidden, 1u);
            }
            EXPECT_EQ(frames[i].mRender.mPixels, frames.front().mRender.mPixels);
        }

        for (const ReceiverFrame* frame : { &frames[0], &frames[1], &frames[2] })
        {
            // Lit floor, then three shadows that must stay.
            EXPECT_GT(shadeAtWorld(*frame, osg::Vec3d(-5., -20., 0.)), 0.7f);
            EXPECT_LT(shadeAtWorld(*frame, osg::Vec3d(0., -33., 0.)), 0.3f);
            EXPECT_LT(shadeAtWorld(*frame, osg::Vec3d(14., -11., 0.)), 0.3f);
            EXPECT_LT(shadeAtWorld(*frame, osg::Vec3d(-16.5, -15., 0.)), 0.3f);
        }
    }
}
