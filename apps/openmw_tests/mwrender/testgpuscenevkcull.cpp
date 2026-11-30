#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/chunkfades.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/gpuscenevk.hpp>

#include <components/diagnostics/tracerecorder.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/frame.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/Depth>
#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Matrixf>
#include <osg/PolygonOffset>
#include <osg/Program>
#include <osg/observer_ptr>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::uint32_t sBoxes = 12;

    using Item = GpuSceneVkFixture::Item;

    std::vector<std::pair<std::uint32_t, std::uint8_t>> signature(const std::vector<Item>& items)
    {
        std::vector<std::pair<std::uint32_t, std::uint8_t>> result;
        result.reserve(items.size());
        for (const Item& item : items)
            result.emplace_back(item.mCommand, static_cast<std::uint8_t>(item.mSide));
        return result;
    }

    bool splitItems(std::vector<Item>& items)
    {
        const auto surface = std::find_if(items.begin(), items.end(),
            [](const Item& item) { return item.mSide == GpuSceneVkFixture::WaterSide::Surface; });
        if (surface == items.end())
            return false;
        const float height = surface->mLow;
        const int bin = surface->mBin;
        const bool nested = surface->mNested;
        const bool below = height > 0.f;
        std::vector<Item> farHalves;
        for (Item& item : items)
        {
            if (item.mSide == GpuSceneVkFixture::WaterSide::Surface || item.mBin != bin || item.mNested != nested)
                continue;
            const bool beyond = below ? item.mLow > height : item.mHigh < height;
            const bool eyeSide = below ? item.mHigh < height : item.mLow > height;
            item.mSide = beyond ? GpuSceneVkFixture::WaterSide::Far : GpuSceneVkFixture::WaterSide::Near;
            // A draw crossing the surface also draws its far half.
            item.mCrossing = !beyond && !eyeSide;
            if (item.mCrossing)
            {
                farHalves.push_back(item);
                farHalves.back().mSide = GpuSceneVkFixture::WaterSide::Far;
            }
        }
        items.insert(items.end(), farHalves.begin(), farHalves.end());
        return true;
    }

    GpuSceneVkFixture::Instance makeBox(float x, std::uint32_t batch)
    {
        GpuSceneVkFixture::Instance record{};
        record.mRows[0][0] = 1;
        record.mRows[1][1] = 1;
        record.mRows[2][2] = 1;
        record.mRows[0][3] = x;
        record.mBounds[0] = x;
        record.mBounds[3] = 1;
        record.mMeta[0] = batch;
        record.mMeta[2] = 1;
        return record;
    }

    /// Six boxes sit inside the slab.
    GpuSceneVkFixture::View makeView()
    {
        GpuSceneVkFixture::View view{};
        view.mPlanes[0] = osg::Vec4f(1, 0, 0, 2);
        view.mPlanes[1] = osg::Vec4f(-1, 0, 0, 26);
        view.mPlanes[2] = osg::Vec4f(0, 1, 0, 1000);
        view.mPlanes[3] = osg::Vec4f(0, -1, 0, 1000);
        view.mPlanes[4] = osg::Vec4f(0, 0, 1, 1000);
        view.mPlanes[5] = osg::Vec4f(0, 0, -1, 1000);
        view.mMeta[0] = 6;
        return view;
    }

    /// Fills the arenas the cull reads.
    void seed(GpuSceneVkFixture::Device& device, std::uint32_t boxes, bool ordered = false)
    {
        std::vector<GpuSceneVkFixture::Instance> instances;
        instances.reserve(boxes);
        for (std::uint32_t box = 0; box < boxes; ++box)
            instances.push_back(makeBox(static_cast<float>(box) * 5.f, 0));
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, ordered ? 1u : 0u, 0, { 0, 0 } };

        device.mBatchCount = 1;
        device.mSlotCount = boxes;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        ASSERT_TRUE(device.grow(device.mVertex, 64));
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, nullptr, 0);
    }

    TEST_F(MWRenderGpuSceneVk, compiles_the_compute_pipelines)
    {
        Device& value = shared();

        const Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using Stage = GpuSceneVkFixture::Device::Stage;
        // Nine passes, slots included, build at first use.
        EXPECT_EQ(device.mPipelineCount, Stage::StageDownsampleSamples - 9);
        EXPECT_TRUE(scene.mScene->isSupported());
        // A multisampled depth builds its readers' twins.
        for (const Stage stage :
            { Stage::StageDownsample, Stage::StageAmbient, Stage::StageSun, Stage::StageLightBound })
            EXPECT_TRUE(device.mRunnable[device.depthStage(*scene.mScene, stage, VK_SAMPLE_COUNT_4_BIT)]);
        EXPECT_EQ(device.mPipelineCount, Stage::StageCount - 9);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_records_an_arena_grew_past)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<std::uint32_t> words(4096);
        for (std::size_t word = 0; word < words.size(); ++word)
            words[word] = static_cast<std::uint32_t>(word);

        value.mRing->begin(0);
        ASSERT_TRUE(device.grow(device.mHit, words.size() * sizeof(std::uint32_t) / 2));
        device.upload(device.mHit, 0, words.data(), words.size() * sizeof(std::uint32_t) / 2);
        const VkDeviceSize first = device.mHit.mCapacity;
        ASSERT_TRUE(device.grow(device.mHit, first * 4));
        EXPECT_GT(device.mHit.mCapacity, first);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> read(words.size() / 2);
        ASSERT_NE(device.mHit.mMapped, nullptr);
        std::memcpy(read.data(), device.mHit.mMapped, read.size() * sizeof(std::uint32_t));
        EXPECT_EQ(read, std::vector<std::uint32_t>(words.begin(), words.begin() + read.size()));
    }

    TEST_F(MWRenderGpuSceneVk, clamps_storage_arenas)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
        EXPECT_EQ(device.mStorageLimit, properties.limits.maxStorageBufferRange);

        constexpr VkDeviceSize limit = VkDeviceSize{ 96 } * 1024;
        constexpr VkDeviceSize initial = VkDeviceSize{ 64 } * 1024;
        constexpr VkDeviceSize required = VkDeviceSize{ 80 } * 1024;
        device.mStorageLimit = limit;
        std::vector<std::uint32_t> words(static_cast<std::size_t>(initial / sizeof(std::uint32_t)));
        for (std::size_t word = 0; word < words.size(); ++word)
            words[word] = static_cast<std::uint32_t>(word);

        value.mRing->begin(0);
        ASSERT_TRUE(device.grow(device.mHit, initial));
        EXPECT_EQ(device.mHit.mCapacity, initial);
        device.upload(device.mHit, 0, words.data(), static_cast<std::size_t>(initial));
        ASSERT_TRUE(device.grow(device.mHit, required));
        EXPECT_EQ(device.mHit.mCapacity, limit);

        const VkBuffer buffer = device.mHit.mBuffer;
        const VmaAllocation memory = device.mHit.mMemory;
        void* const mapped = device.mHit.mMapped;
        EXPECT_FALSE(device.grow(device.mHit, limit + 1));
        EXPECT_EQ(device.mHit.mBuffer, buffer);
        EXPECT_EQ(device.mHit.mMemory, memory);
        EXPECT_EQ(device.mHit.mMapped, mapped);
        EXPECT_EQ(device.mHit.mCapacity, limit);

        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        Vulkan::check(vmaInvalidateAllocation(value.mDevice->allocator(), device.mHit.mMemory, 0, initial),
            "vmaInvalidateAllocation");
        std::vector<std::uint32_t> read(words.size());
        ASSERT_NE(device.mHit.mMapped, nullptr);
        std::memcpy(read.data(), device.mHit.mMapped, static_cast<std::size_t>(initial));
        EXPECT_EQ(read, words);
    }

    TEST_F(MWRenderGpuSceneVk, drops_night_children_by_day)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // The night child of a three-child switch.
        constexpr unsigned int night = 1;
        std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(5.f, 0), makeBox(10.f, 0) };
        // Modes occupy flag bits two to four.
        instances[1].mMeta[0] |= GpuScene::switchModes(3, night) << (24 + 2);
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        GpuSceneVkFixture::Record record;
        record.mPlanes = { osg::Vec4f(1, 0, 0, 2), osg::Vec4f(-1, 0, 0, 26), osg::Vec4f(0, 1, 0, 1000),
            osg::Vec4f(0, -1, 0, 1000), osg::Vec4f(0, 0, 1, 1000), osg::Vec4f(0, 0, -1, 1000) };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        const auto visible = [&](unsigned int mode) {
            scene.mScene->setNightDayMode(mode);
            const std::vector<GpuSceneVkFixture::View> views{ GpuSceneVkFixture::view(*scene.mScene, record) };
            device.mBatchCount = 1;
            device.mSlotCount = static_cast<std::uint32_t>(instances.size());
            device.mCommandCount = 1;
            device.mViewCapacity = 0;
            value.mRing->begin(0);
            device.prepareImages();
            device.grow(device.mVertex, 64);
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, &batch, sizeof(batch));
            device.stream(device.mOcclusion, nullptr, 0);
            EXPECT_TRUE(GpuSceneVkFixture::dispatch(
                *scene.mScene, views, static_cast<std::uint32_t>(instances.size()), placements));
            device.copyCounts(1);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            return counts.empty() ? 0u : counts[0];
        };

        EXPECT_EQ(visible(0), 1u);
        EXPECT_EQ(visible(night), 2u);
    }

    TEST_F(MWRenderGpuSceneVk, culls_six_of_twelve_boxes)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const std::vector<GpuSceneVkFixture::View> views{ makeView() };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        value.mRing->begin(0);
        device.prepareImages();
        seed(device, sBoxes);
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, sBoxes, placements));
        device.copyCounts(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), 1u);
        EXPECT_EQ(counts[0], 6u);
    }

    TEST_F(MWRenderGpuSceneVk, counts_only_live_buckets)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const std::vector<GpuSceneVkFixture::View> views{ makeView() };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        // One single-command bucket per box.
        const std::array<GpuSceneVkFixture::Batch, 2> batches{ GpuSceneVkFixture::Batch{
                                                                   0, 3, 0, 0, 0, 0, 0, { 0, 1 } },
            GpuSceneVkFixture::Batch{ 0, 3, 0, 1, 1, 0, 0, { 1, 1 } } };
        device.mCommand.mHost = true;

        const auto counts = [&](float first, float second) {
            const std::array<GpuSceneVkFixture::Instance, 2> instances{ makeBox(first, 0), makeBox(second, 1) };
            device.mBatchCount = 2;
            device.mSlotCount = 2;
            device.mCommandCount = 2;
            device.mBucketCount = 2;
            device.mViewCapacity = 0;
            value.mRing->begin(0);
            device.prepareImages();
            device.grow(device.mVertex, 64);
            device.stream(device.mInstance, instances.data(), sizeof(instances));
            device.stream(device.mBatch, batches.data(), sizeof(batches));
            device.stream(device.mOcclusion, nullptr, 0);
            EXPECT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, 2, placements));
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::array<std::uint32_t, 4> result{};
            const std::span<const VkDrawIndexedIndirectCommand> commands
                = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand, 0, device.gate(2, 0));
            for (std::uint32_t bucket = 0; bucket < 2; ++bucket)
            {
                result[bucket] = commands[bucket].instanceCount;
                result[2 + bucket] = commands[device.gate(1, bucket)].indexCount;
                // The plain cull leaves the split row at zero.
                EXPECT_EQ(commands[device.gate(0, bucket)].indexCount, 0u);
            }
            return result;
        };

        EXPECT_EQ(counts(5.f, 100.f), (std::array<std::uint32_t, 4>{ 1, 0, 1, 0 }));
        EXPECT_EQ(counts(100.f, 10.f), (std::array<std::uint32_t, 4>{ 0, 1, 0, 1 }));
        EXPECT_EQ(counts(100.f, 100.f), (std::array<std::uint32_t, 4>{ 0, 0, 0, 0 }));
    }

    TEST_F(MWRenderGpuSceneVk, packs_live_commands_in_order)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // The pack itself runs wherever the stage does.
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageCompact]);
        device.mPacks = true;
        const std::vector<GpuSceneVkFixture::View> views{ makeView() };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        // Bucket zero holds four commands, bucket one six hundred.
        constexpr std::uint32_t few = 4;
        constexpr std::uint32_t boxes = few + 600;
        const std::array<std::array<std::uint32_t, 2>, 2> spans{ { { 0, few }, { few, boxes - few } } };
        const auto live = [](std::uint32_t box) { return box < few ? box % 2 == 1 : (box - few) % 3 == 0; };
        std::vector<GpuSceneVkFixture::Instance> instances(boxes);
        std::vector<GpuSceneVkFixture::Batch> batches(boxes);
        for (std::uint32_t box = 0; box < boxes; ++box)
        {
            const std::uint32_t bucket = box < few ? 0 : 1;
            instances[box] = makeBox(live(box) ? 5.f : 100.f, box);
            batches[box] = GpuSceneVkFixture::Batch{ box * 3, 3, 0, box, box, 0, 0, { bucket, spans[bucket][1] } };
        }
        device.mCommand.mHost = true;
        device.mBatchCount = boxes;
        device.mSlotCount = boxes;
        device.mCommandCount = boxes;
        device.mBucketCount = 2;
        device.mViewCapacity = 0;
        value.mRing->begin(0);
        device.prepareImages();
        device.grow(device.mVertex, 64);
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, batches.data(), batches.size() * sizeof(batches[0]));
        device.stream(device.mBucketSpan, spans.data(), sizeof(spans));
        device.stream(device.mOcclusion, nullptr, 0);
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
        EXPECT_TRUE(device.mPackCurrent);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::span<const VkDrawIndexedIndirectCommand> commands = mapArena<VkDrawIndexedIndirectCommand>(
            value, device.mCommand, 0, std::size_t{ device.mCompactCommand } + boxes);
        for (std::uint32_t bucket = 0; bucket < 2; ++bucket)
        {
            std::vector<std::uint32_t> expected;
            for (std::uint32_t box = spans[bucket][0]; box < spans[bucket][0] + spans[bucket][1]; ++box)
                if (live(box))
                    expected.push_back(box * 3);
            const std::uint32_t count = commands[device.gate(1, bucket)].indexCount;
            ASSERT_EQ(count, expected.size()) << bucket;
            std::vector<std::uint32_t> packed;
            for (std::uint32_t entry = 0; entry < count; ++entry)
            {
                const VkDrawIndexedIndirectCommand& command
                    = commands[device.mCompactCommand + spans[bucket][0] + entry];
                EXPECT_EQ(command.instanceCount, 1u);
                packed.push_back(command.firstIndex);
            }
            EXPECT_EQ(packed, expected) << bucket;
        }
    }

    TEST_F(MWRenderGpuSceneVk, names_why_the_cull_dropped)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        GpuSceneVkFixture::View view = makeView();
        // One pixel of radius keeps the small box out.
        view.mPixelSizeVector = osg::Vec4f(0, 0, 0, 1);
        view.mParams = osg::Vec4f(10.f, 0, 0, 0);
        const std::vector<GpuSceneVkFixture::View> views{ view };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        constexpr std::uint32_t boxes = 3;
        std::vector<GpuSceneVkFixture::Instance> instances{
            makeBox(5.f, 0),
            makeBox(1000.f, 0),
            makeBox(10.f, 0),
        };
        // Flag one for small-feature culling.
        instances[2].mMeta[0] |= 1u << 24;
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = boxes;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        ASSERT_TRUE(device.grow(device.mVertex, 64));

        value.mRing->begin(0);
        device.prepareImages();
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, nullptr, 0);
        // An older frame's count, as the record thread holds.
        device.mCounts = { boxes };
        ASSERT_TRUE(GpuSceneVkFixture::dispatchTables(*scene.mScene, views, boxes, placements));
        device.copyCounts(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        scene.mScene->readTables();

        const std::vector<std::uint32_t> reasons = GpuSceneVkFixture::reasons(*scene.mScene);
        ASSERT_GE(reasons.size(), boxes);
        EXPECT_EQ(reasons[0], 0u) << "visible";
        EXPECT_EQ(reasons[1], 1u) << "frustum";
        EXPECT_EQ(reasons[2], 2u) << "small feature";
        EXPECT_EQ(device.mCounts, std::vector<std::uint32_t>{ 1u }) << "count of the tables' frame";

        const std::vector<std::uint32_t> rows = GpuSceneVkFixture::rows(*scene.mScene);
        ASSERT_EQ(rows.size(), std::size_t{ boxes } * GpuSceneVkFixture::Device::sCaptureRowWords);
        // Row zero carries the batch and the bounds.
        EXPECT_EQ(rows[0] & 0xffffffu, 0u);
        EXPECT_EQ(std::bit_cast<float>(rows[8]), 5.f);
        EXPECT_EQ(std::bit_cast<float>(rows[11]), 1.f);
    }

    TEST_F(MWRenderGpuSceneVk, dissolves_statics_near_their_limits)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        GpuSceneVkFixture::View view = makeView();
        view.mPlanes[1] = osg::Vec4f(-1, 0, 0, 100000);
        view.mViewPoint = osg::Vec4f(0, 0, 0, 1);
        // Small features stop below 0.6 of their radius.
        view.mPixelSizeVector = osg::Vec4f(0, 0, 0, 1);
        view.mParams = osg::Vec4f(0.6f, 0, 0, 0);
        view.mFade = osg::Vec4f(100.f, 0, 0, 0);
        const std::vector<GpuSceneVkFixture::View> views{ view };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        std::vector<GpuSceneVkFixture::Instance> instances{
            makeBox(5.f, 0),
            makeBox(96.f, 0),
            makeBox(150.f, 0),
            makeBox(96.f, 0),
            makeBox(50.f, 0),
            makeBox(50.f, 0),
            makeBox(20.f, 0),
        };
        // The record's fade flag, as makeRecord sets for placed statics.
        for (GpuSceneVkFixture::Instance& instance : instances)
            instance.mMaterial[1] = 1;
        // The fourth keeps no fade.
        instances[3].mMaterial[1] = 0;
        // Two LOD children meet at 52 units.
        for (const std::size_t child : { 4, 5 })
        {
            instances[child].mMeta[0] |= 2u << 24;
            instances[child].mLod[0] = 50.f;
        }
        const float switchAt = 52.f;
        const float farthest = 1.0e9f;
        instances[4].mLod[3] = 0.f;
        std::memcpy(&instances[4].mMeta[3], &switchAt, sizeof(float));
        instances[5].mLod[3] = switchAt;
        std::memcpy(&instances[5].mMeta[3], &farthest, sizeof(float));
        // The last is a small feature past its threshold.
        instances[6].mMeta[0] |= 1u << 24;

        const auto boxes = static_cast<std::uint32_t>(instances.size());
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = boxes;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        device.mVisible.mHost = true;
        device.mCount.mHost = true;
        ASSERT_TRUE(device.grow(device.mVertex, 64));

        value.mRing->begin(0);
        device.prepareImages();
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, nullptr, 0);
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
        device.copyCounts(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), 1u);
        ASSERT_NE(device.mVisible.mMapped, nullptr);
        const std::span<const std::uint32_t> visible = mapArena<std::uint32_t>(value, device.mVisible, 0, counts[0]);
        std::map<std::uint32_t, std::uint32_t> faded;
        for (const std::uint32_t entry : visible)
            faded[entry & 0xffffffu] = entry >> 24;
        // Past the reach the box is gone; the rest draw.
        EXPECT_EQ(counts[0], boxes - 1);
        EXPECT_FALSE(faded.contains(2));
        // Well inside, or without the flag, a static draws whole.
        EXPECT_EQ(faded[0], 0u);
        EXPECT_EQ(faded[3], 0u);
        // Half the last tenth of the reach is half faded.
        EXPECT_EQ(faded[1], 64u);
        // The children cross over with complementary orders.
        EXPECT_EQ(faded[4] & 128u, 0u);
        EXPECT_EQ(faded[5] & 128u, 128u);
        EXPECT_EQ((faded[4] & 127u) + (faded[5] & 127u), 127u);
        EXPECT_GT(faded[4] & 127u, 0u);
        // A small feature grows in past its threshold.
        EXPECT_EQ(faded[6], 42u);
    }

    TEST_F(MWRenderGpuSceneVk, crossfades_swapped_chunks_without_gaps)
    {
        Device& value = shared();

        for (const bool reversed : { false, true })
        {
            SCOPED_TRACE(reversed);
            Scene scene(value);
            GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            GpuSceneVkFixture::View view = makeView();
            view.mViewPoint = osg::Vec4f(0, 0, 0, 1);
            const std::vector<GpuSceneVkFixture::View> views{ view };

            // Chunk zero swaps out for chunk one, mid-fade.
            MWRender::ChunkFades fades;
            const MWRender::ChunkFades::Key outgoing{ 0, 1 };
            const MWRender::ChunkFades::Key incoming{ 1, 1 };
            const std::vector<MWRender::ChunkFades::Key> before{ outgoing };
            const std::vector<MWRender::ChunkFades::Key> after{ incoming };
            const auto visible = [](const MWRender::ChunkFades::Key&) { return true; };
            fades.advance(0.0, before, visible, visible);
            fades.advance(1.0, after, visible, visible);
            double now = 1.0 + MWRender::ChunkFades::sDuration * 0.4;
            if (reversed)
            {
                fades.advance(now, before, visible, visible);
                now += MWRender::ChunkFades::sDuration * 0.2;
            }
            std::vector<GpuSceneVkFixture::Placement> placements(2);
            for (std::size_t chunk = 0; chunk < placements.size(); ++chunk)
            {
                placements[chunk].mMeta[0] = 1;
                placements[chunk].mOffset.w() = fades.transparency(chunk == 0 ? outgoing : incoming, now);
            }

            // The same static in both chunks.
            std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(10.f, 0), makeBox(10.f, 0) };
            instances[1].mMeta[1] = 1;
            for (GpuSceneVkFixture::Instance& instance : instances)
                instance.mMaterial[1] = 1;
            const auto boxes = static_cast<std::uint32_t>(instances.size());
            const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
            device.mBatchCount = 1;
            device.mSlotCount = boxes;
            device.mCommandCount = 1;
            device.mViewCapacity = 0;
            device.mVisible.mHost = true;
            device.mCount.mHost = true;
            ASSERT_TRUE(device.grow(device.mVertex, 64));

            value.mRing->begin(0);
            device.prepareImages();
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, &batch, sizeof(batch));
            device.stream(device.mOcclusion, nullptr, 0);
            ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
            device.copyCounts(1);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            ASSERT_EQ(counts.size(), 1u);
            ASSERT_EQ(counts[0], 2u);
            ASSERT_NE(device.mVisible.mMapped, nullptr);
            const std::span<const std::uint32_t> visibleEntries
                = mapArena<std::uint32_t>(value, device.mVisible, 0, counts[0]);
            std::map<std::uint32_t, std::uint32_t> faded;
            for (const std::uint32_t entry : visibleEntries)
                faded[entry & 0xffffffu] = entry >> 24;
            ASSERT_EQ(faded.size(), 2u);
            // The incoming chunk takes the inverted ranks.
            EXPECT_EQ(faded[0] & 128u, reversed ? 128u : 0u);
            EXPECT_EQ(faded[1] & 128u, reversed ? 0u : 128u);
            EXPECT_GT(faded[0] & 127u, 0u);
            EXPECT_GT(faded[1] & 127u, 0u);
            // Each pixel of the Bayer tile keeps exactly one.
            const std::array<float, 16> bayer{ 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
            const auto discards = [](float rank, std::uint32_t bits) {
                if ((bits & 128u) != 0)
                    rank = 15.f - rank;
                return (rank + 0.5f) / 16.f >= 1.f - static_cast<float>(bits & 127u) / 127.f;
            };
            int fromOutgoing = 0;
            for (const float rank : bayer)
            {
                const bool kept0 = !discards(rank, faded[0]);
                const bool kept1 = !discards(rank, faded[1]);
                EXPECT_NE(kept0, kept1) << rank;
                fromOutgoing += kept0 ? 1 : 0;
            }
            // The original chunk keeps most pixels in both directions.
            EXPECT_GT(fromOutgoing, 8);
            EXPECT_LT(fromOutgoing, 16);
        }
    }

    TEST_F(MWRenderGpuSceneVk, crossfades_chunks_in_sun_casters)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // Chunk zero retires for chunk one, mid-fade.
        MWRender::ChunkFades& fades = GpuSceneVkFixture::fades(*scene.mScene);
        const std::vector<MWRender::ChunkFades::Key> before{ { 0, 1 } };
        const std::vector<MWRender::ChunkFades::Key> after{ { 1, 1 } };
        const auto visible = [](const MWRender::ChunkFades::Key&) { return true; };
        fades.advance(0.0, before, visible, visible);
        fades.advance(1.0, after, visible, visible);
        GpuSceneVkFixture::fadeTime(*scene.mScene) = 1.0 + MWRender::ChunkFades::sDuration * 0.4;
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(2);
        for (GpuSceneVkFixture::Chunk& chunk : chunks)
            chunk.mGeneration = 1;

        GpuSceneVkFixture::Record main;
        main.mCrossfades = true;
        GpuSceneVkFixture::Record cascade;
        cascade.mShadow = true;
        cascade.mCascade = 0;
        cascade.mCrossfades = true;
        GpuSceneVkFixture::Record face;
        face.mShadow = true;
        face.mWorldFace = true;
        for (GpuSceneVkFixture::Record* record : { &main, &cascade, &face })
        {
            record->mChunks.push_back({ 0, osg::Vec3f(), 0, 1, 0 });
            record->mChunks.push_back({ 1, osg::Vec3f(), 1, 1, 0 });
        }

        // The same static in both chunks.
        std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(10.f, 0), makeBox(10.f, 0) };
        instances[1].mMeta[1] = 1;
        for (GpuSceneVkFixture::Instance& instance : instances)
            instance.mMaterial[1] = 1;
        const auto boxes = static_cast<std::uint32_t>(instances.size());
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = boxes;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        device.mVisible.mHost = true;
        device.mCount.mHost = true;
        ASSERT_TRUE(device.grow(device.mVertex, 64));
        const std::vector<GpuSceneVkFixture::View> views{ makeView() };

        unsigned int frame = 0;
        const auto bytes = [&](GpuSceneVkFixture::Record& record) {
            std::vector<GpuSceneVkFixture::Placement> placements(2);
            std::vector<GpuSceneVkFixture::Item> items;
            GpuSceneVkFixture::chunks(*scene.mScene, record, placements, osg::Vec4f(0, 0, 1, 0), 0, items, true);
            const bool swapping = std::any_of(placements.begin(), placements.end(),
                [](const auto& placement) { return placement.mOffset.w() != 0.f; });
            EXPECT_EQ(record.mChunkSwaps, swapping);
            record.mChunkSwaps = !swapping;
            GpuSceneVkFixture::chunks(*scene.mScene, record, placements, osg::Vec4f(0, 0, 1, 0), 0, items, true);
            EXPECT_EQ(record.mChunkSwaps, swapping);
            std::map<std::uint32_t, std::uint32_t> faded;
            value.mRing->begin(frame++);
            device.prepareImages();
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, &batch, sizeof(batch));
            device.stream(device.mOcclusion, nullptr, 0);
            EXPECT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
            device.copyCounts(1);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            if (counts.size() != 1 || device.mVisible.mMapped == nullptr)
                return faded;
            for (const std::uint32_t entry : mapArena<std::uint32_t>(value, device.mVisible, 0, counts[0]))
                faded[entry & 0xffffffu] = entry >> 24;
            return faded;
        };

        const std::map<std::uint32_t, std::uint32_t> seen = bytes(main);
        ASSERT_EQ(seen.size(), 2u);
        EXPECT_GT(seen.at(0) & 127u, 0u);
        EXPECT_EQ(seen.at(1) & 128u, 128u);
        // A cascade dithers its casters with the main view's bytes.
        EXPECT_EQ(bytes(cascade), seen);
        // World shadow faces keep their residents whole.
        const std::map<std::uint32_t, std::uint32_t> whole{ { 0, 0 }, { 1, 0 } };
        EXPECT_EQ(bytes(face), whole);
        // After a jump no chunk fades.
        fades.reset();
        EXPECT_EQ(bytes(main), whole);
        EXPECT_EQ(bytes(cascade), whole);
    }

    TEST_F(MWRenderGpuSceneVk, fades_ordered_statics)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCount.mHost = true;
        device.mVisible.mHost = true;
        device.mCommand.mHost = true;
        const std::vector<GpuSceneVkFixture::View> views{ makeView() };
        // A retiring chunk, two fifths faded.
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        placements[0].mOffset.w() = 51.f / 127.f;
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        items[0].push_back({ 0, 0, 0 });

        value.mRing->begin(0);
        device.prepareImages();
        seed(device, sBoxes, true);
        ASSERT_TRUE(device.resizeViews(1, sBoxes, 1));
        ASSERT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, sBoxes, placements, 1));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_NE(device.mCommand.mMapped, nullptr);
        ASSERT_NE(device.mVisible.mMapped, nullptr);
        const std::span<const VkDrawIndexedIndirectCommand> commands
            = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand, device.mOrderedCommand, 1);
        const std::span<const std::uint32_t> identities
            = mapArena<std::uint32_t>(value, device.mVisible, device.mOrderedVisible, 1);
        EXPECT_EQ(commands[0].instanceCount, 1u);
        // The blended draw reads its fade above the index.
        EXPECT_EQ(identities[0] & 0xffffffu, 0u);
        EXPECT_EQ(identities[0] >> 24, 51u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_paged_statics_within_their_reach)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        GpuSceneVkFixture::View view = makeView();
        view.mPlanes[1] = osg::Vec4f(-1, 0, 0, 100000);
        view.mViewPoint = osg::Vec4f(0, 0, 0, 1);
        const std::vector<GpuSceneVkFixture::View> views{ view };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        // Paging's size rule as a reach of 100 units.
        std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(50.f, 0), makeBox(90.f, 0), makeBox(110.f, 0) };
        const float reach = 100.f;
        for (GpuSceneVkFixture::Instance& instance : instances)
        {
            instance.mMaterial[1] = 1 | 2;
            std::memcpy(&instance.mMaterial[3], &reach, sizeof(float));
        }
        const auto boxes = static_cast<std::uint32_t>(instances.size());
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = boxes;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        device.mVisible.mHost = true;
        device.mCount.mHost = true;
        ASSERT_TRUE(device.grow(device.mVertex, 64));

        value.mRing->begin(0);
        device.prepareImages();
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, nullptr, 0);
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
        device.copyCounts(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), 1u);
        const std::span<const std::uint32_t> visible = mapArena<std::uint32_t>(value, device.mVisible, 0, counts[0]);
        std::map<std::uint32_t, std::uint32_t> faded;
        for (const std::uint32_t entry : visible)
            faded[entry & 0xffffffu] = entry >> 24;
        // Past its reach it is gone; near it, it fades.
        EXPECT_EQ(counts[0], 2u);
        EXPECT_FALSE(faded.contains(2));
        EXPECT_EQ(faded[0], 0u);
        EXPECT_EQ(faded[1], 71u);
    }

    TEST_F(MWRenderGpuSceneVk, fades_in_births_and_night_day_switches)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        constexpr unsigned int night = 1;
        GpuSceneVkFixture::Record record;
        record.mPlanes = { osg::Vec4f(1, 0, 0, 2), osg::Vec4f(-1, 0, 0, 100), osg::Vec4f(0, 1, 0, 1000),
            osg::Vec4f(0, -1, 0, 1000), osg::Vec4f(0, 0, 1, 1000), osg::Vec4f(0, 0, -1, 1000) };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;

        // A loaded object, then the day and night children.
        std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(5.f, 0), makeBox(10.f, 0), makeBox(15.f, 0),
            makeBox(20.f, 0), makeBox(25.f, 1) };
        advanceFadeFrames(*scene.mScene, 1.f);
        const float born = scene.mScene->fadeClock();
        instances[1].mMaterial[1] = 1 | 4;
        std::memcpy(&instances[1].mMaterial[3], &born, sizeof(float));
        instances[2].mMeta[0] |= GpuScene::switchModes(3, 0) << (24 + 2);
        instances[3].mMeta[0] |= GpuScene::switchModes(3, night) << (24 + 2);
        scene.mScene->setNightDayMode(night);
        // The second batch's bucket left its pipeline hold.
        const std::array<GpuSceneVkFixture::Batch, 2> batches{ GpuSceneVkFixture::Batch{
                                                                   0, 3, 0, 0, 0, 0, 0, { 0, 0 } },
            GpuSceneVkFixture::Batch{ 0, 3, 0, 4, 1, 0, std::bit_cast<std::uint32_t>(born), { 0, 0 } } };

        const auto sample = [&](float dt, bool shadow = false, bool face = false) {
            advanceFadeFrames(*scene.mScene, dt);
            record.mShadow = shadow;
            record.mWorldFace = face;
            const std::vector<GpuSceneVkFixture::View> views{ GpuSceneVkFixture::view(*scene.mScene, record) };
            device.mBatchCount = 2;
            device.mSlotCount = 5;
            device.mCommandCount = 2;
            device.mViewCapacity = 0;
            device.mVisible.mHost = true;
            device.mCount.mHost = true;
            value.mRing->begin(0);
            device.prepareImages();
            device.grow(device.mVertex, 64);
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, batches.data(), sizeof(batches));
            device.stream(device.mOcclusion, nullptr, 0);
            EXPECT_TRUE(GpuSceneVkFixture::dispatch(
                *scene.mScene, views, static_cast<std::uint32_t>(instances.size()), placements));
            device.copyCounts(1);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            std::map<std::uint32_t, std::uint32_t> faded;
            if (counts.size() != 2)
                return faded;
            for (const std::uint32_t first : { 0u, 4u })
            {
                const std::uint32_t count = counts[first == 0 ? 0 : 1];
                for (const std::uint32_t entry : mapArena<std::uint32_t>(value, device.mVisible, first, count))
                    faded[entry & 0xffffffu] = entry >> 24;
            }
            return faded;
        };

        // A quarter of the way the births show a quarter.
        std::map<std::uint32_t, std::uint32_t> faded = sample(0.075f);
        EXPECT_EQ(faded[0], 0u);
        EXPECT_EQ(faded[1], 95u);
        EXPECT_EQ(faded[4], 95u);
        // The children cross over with complementary orders.
        EXPECT_EQ(faded[2], 32u);
        EXPECT_EQ(faded[3], 95u | 128u);

        // Shadow faces may cache, so casters cast whole.
        for (const bool face : { false, true })
        {
            faded = sample(0.f, !face, face);
            EXPECT_EQ(faded[1], 0u) << face;
            EXPECT_EQ(faded[4], 0u) << face;
            EXPECT_FALSE(faded.contains(2)) << face;
            EXPECT_EQ(faded[3], 0u) << face;
        }

        faded = sample(0.15f);
        EXPECT_EQ(faded[1], 32u);
        EXPECT_EQ(faded[4], 32u);
        EXPECT_EQ(faded[2], 95u);
        EXPECT_EQ(faded[3], 32u | 128u);

        // Later the day child is gone and the rest whole.
        faded = sample(1.f);
        EXPECT_EQ(faded.size(), 4u);
        EXPECT_FALSE(faded.contains(2));
        EXPECT_EQ(faded[1], 0u);
        EXPECT_EQ(faded[3], 0u);
        EXPECT_EQ(faded[4], 0u);
    }

    TEST_F(MWRenderGpuSceneVk, caps_fade_steps_per_frame)
    {
        Device& value = shared();

        Scene scene(value);
        osg::Group* root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        unsigned int frame = 0;
        double now = 10.0;
        // A game frame: the births' clock, then the main view's.
        const auto step = [&](double dt) {
            now += dt;
            scene.mScene->advanceFades(static_cast<float>(dt));
            view->getFrameStamp()->setReferenceTime(now);
            cullFrame(*root, *view, frame++);
        };
        step(1.0 / 60.0);
        float births = scene.mScene->fadeClock();
        double chunks = GpuSceneVkFixture::fadeTime(*scene.mScene);

        // A half second stall moves fades by 50 ms.
        step(0.5);
        EXPECT_NEAR(scene.mScene->fadeClock() - births, 0.05f, 1e-6f);
        EXPECT_NEAR(GpuSceneVkFixture::fadeTime(*scene.mScene) - chunks, 0.05, 1e-6);

        // At 60 fps a fade still takes its 0.3 s.
        births = scene.mScene->fadeClock();
        chunks = GpuSceneVkFixture::fadeTime(*scene.mScene);
        for (int i = 0; i < 18; ++i)
            step(1.0 / 60.0);
        EXPECT_NEAR(scene.mScene->fadeClock() - births, 0.3f, 1e-5f);
        EXPECT_NEAR(GpuSceneVkFixture::fadeTime(*scene.mScene) - chunks, ChunkFades::sDuration, 1e-6);
    }

    TEST_F(MWRenderGpuSceneVk, traces_a_box_leaving_the_frustum)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        const std::vector<GpuSceneVkFixture::Instance> instances{ makeBox(5.f, 0), makeBox(10.f, 0) };
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = 2;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        ASSERT_TRUE(device.grow(device.mVertex, 64));

        Diagnostics::TraceRecorder recorder;
        recorder.start();
        scene.mScene->traceVisibility(&recorder);
        for (unsigned int frame = 1; frame <= 3; ++frame)
        {
            GpuSceneVkFixture::View view = makeView();
            // The third frame's slab ends short of the second box.
            if (frame == 3)
                view.mPlanes[1] = osg::Vec4f(-1, 0, 0, 8);
            value.mRing->begin(0);
            device.prepareImages();
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, &batch, sizeof(batch));
            device.stream(device.mOcclusion, nullptr, 0);
            ASSERT_TRUE(GpuSceneVkFixture::dispatchTrace(*scene.mScene, { view }, 2, placements, frame));
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            GpuSceneVkFixture::readTrace(*scene.mScene);
        }
        scene.mScene->traceVisibility(nullptr);
        const Diagnostics::TraceResult result = recorder.stop();

        EXPECT_EQ(result.mFiles.at("trace/visibility.jsonl"),
            "{\"frame\":1,\"extent\":2,\"runs\":[[0,2,0]]}\n"
            "{\"frame\":3,\"extent\":2,\"changes\":[[1,0,1]]}\n")
            << "the second box disappears, frustum";
        EXPECT_EQ(result.mTouched, std::vector<std::uint32_t>{ 1 });
    }

    TEST_F(MWRenderGpuSceneVk, preserves_cull_visibility)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> state = makeBin(10, "DepthSortedBin", true);
        const GpuScene::Id bucket = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);

        constexpr std::size_t chunkCount = 4;
        constexpr std::size_t viewCount = 5;
        constexpr std::uint32_t instanceCount = 2048;
        std::mt19937 random(0xc011faceu);
        std::uniform_real_distribution<float> coordinate(-1000.f, 1000.f);
        std::uniform_real_distribution<float> offsetValue(-50000.f, 50000.f);
        std::uniform_real_distribution<float> radiusValue(0.01f, 50.f);
        std::uniform_real_distribution<float> centerValue(-100.f, 100.f);
        std::uniform_real_distribution<float> extentValue(300.f, 700.f);
        std::uniform_real_distribution<float> normalValue(-1.f, 1.f);
        const std::array<std::pair<osg::Vec3f, float>, 6> boundary{ {
            { osg::Vec3f(530.f, 0.f, 0.f), 30.f },
            { osg::Vec3f(530.03125f, 0.f, 0.f), 30.f },
            { osg::Vec3f(531.f, 0.f, 0.f), 30.f },
            { osg::Vec3f(0.f, -500.25f, 0.f), 0.25f },
            { osg::Vec3f(0.f, -500.28125f, 0.f), 0.25f },
            { osg::Vec3f(0.f, -501.25f, 0.f), 0.25f },
        } };

        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(chunkCount);
        std::array<osg::Vec3f, chunkCount> offsets;
        std::vector<GpuSceneVkFixture::Instance> instances;
        instances.reserve(instanceCount);
        for (std::size_t slot = 0; slot < chunkCount; ++slot)
        {
            if (slot == 0)
                offsets[slot].set(32768.f, -16384.f, 8192.f);
            else
                offsets[slot].set(offsetValue(random), offsetValue(random), offsetValue(random));
            GpuSceneVkFixture::Chunk& chunk = chunks[slot];
            chunk.mGeneration = static_cast<GpuScene::Id>(slot + 1);
            chunk.mFirstInstance = static_cast<GpuScene::Id>(instances.size());
            const std::size_t end = std::size_t{ instanceCount } * (slot + 1) / chunkCount;
            while (instances.size() < end)
            {
                const std::size_t index = instances.size();
                const osg::Vec3f center = index < boundary.size()
                    ? boundary[index].first
                    : osg::Vec3f(coordinate(random), coordinate(random), coordinate(random));
                const osg::Vec3f relative = center - offsets[slot];
                const float radius = index < boundary.size() ? boundary[index].second : radiusValue(random);
                const auto instance = static_cast<GpuScene::Id>(index);
                chunk.mOrdered.push_back({ relative, instance, bucket, radius });
                GpuSceneVkFixture::Instance record{};
                record.mBounds[0] = relative.x();
                record.mBounds[1] = relative.y();
                record.mBounds[2] = relative.z();
                record.mBounds[3] = radius;
                record.mMeta[1] = static_cast<std::uint32_t>(slot);
                record.mMeta[2] = chunk.mGeneration;
                instances.push_back(record);
            }
        }

        std::vector<GpuSceneVkFixture::View> views;
        std::vector<GpuSceneVkFixture::Placement> placements(viewCount * chunkCount);
        std::vector<std::vector<bool>> retained(viewCount, std::vector<bool>(instanceCount));
        views.reserve(viewCount);
        for (std::size_t viewIndex = 0; viewIndex < viewCount; ++viewIndex)
        {
            GpuSceneVkFixture::Record record;
            if (viewIndex == 0)
            {
                record.mPlanes = { osg::Vec4f(1.f, 0.f, 0.f, 500.f), osg::Vec4f(-1.f, 0.f, 0.f, 500.f),
                    osg::Vec4f(0.f, 1.f, 0.f, 500.f), osg::Vec4f(0.f, -1.f, 0.f, 500.f),
                    osg::Vec4f(0.f, 0.f, 1.f, 500.f), osg::Vec4f(0.f, 0.f, -1.f, 500.f) };
            }
            else
            {
                const osg::Vec3f center(centerValue(random), centerValue(random), centerValue(random));
                const float extent = extentValue(random);
                for (std::size_t pair = 0; pair < 3; ++pair)
                {
                    osg::Vec3f normal;
                    do
                        normal.set(normalValue(random), normalValue(random), normalValue(random));
                    while (normal.length2() < 0.01f);
                    normal.normalize();
                    const float distance = normal * center;
                    record.mPlanes.emplace_back(normal.x(), normal.y(), normal.z(), extent - distance);
                    record.mPlanes.emplace_back(-normal.x(), -normal.y(), -normal.z(), extent + distance);
                }
            }
            for (std::size_t slot = 0; slot < chunkCount; ++slot)
            {
                const GpuSceneVkFixture::Chunk& chunk = chunks[slot];
                record.mChunks.push_back(
                    { static_cast<std::uint64_t>(slot + 1), offsets[slot], static_cast<GpuScene::Id>(slot),
                        chunk.mGeneration, static_cast<std::uint32_t>(chunk.mOrdered.size()) });
                record.mOrdered.insert(record.mOrdered.end(), chunk.mOrdered.begin(), chunk.mOrdered.end());
            }
            std::vector<Item> items;
            GpuSceneVkFixture::chunks(*scene.mScene, record,
                std::span<GpuSceneVkFixture::Placement>(placements).subspan(viewIndex * chunkCount, chunkCount),
                osg::Vec4f(), static_cast<std::uint32_t>(viewIndex), items);
            for (const Item& item : items)
                retained[viewIndex][item.mInstance] = true;
            views.push_back(GpuSceneVkFixture::view(*scene.mScene, record));
        }

        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 0, 0, { 0, 0 } };
        device.mBatchCount = 1;
        device.mSlotCount = instanceCount;
        device.mCommandCount = 1;
        device.mViewCapacity = 0;
        ASSERT_TRUE(device.grow(device.mVertex, 64));
        value.mRing->begin(0);
        device.prepareImages();
        device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
        device.stream(device.mBatch, &batch, sizeof(batch));
        device.stream(device.mOcclusion, nullptr, 0);
        ASSERT_TRUE(GpuSceneVkFixture::dispatchTables(*scene.mScene, views, instanceCount, placements));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        scene.mScene->readTables();

        const std::vector<std::uint32_t> reasons = GpuSceneVkFixture::reasons(*scene.mScene);
        ASSERT_EQ(reasons.size(), std::size_t{ instanceCount } * viewCount);
        EXPECT_EQ(reasons[0], 0u);
        EXPECT_EQ(reasons[1], 1u);
        EXPECT_EQ(reasons[2], 1u);
        EXPECT_EQ(reasons[3], 0u);
        EXPECT_EQ(reasons[4], 1u);
        EXPECT_EQ(reasons[5], 1u);
        EXPECT_TRUE(retained[0][0]);
        EXPECT_TRUE(retained[0][1]);
        EXPECT_FALSE(retained[0][2]);
        EXPECT_TRUE(retained[0][3]);
        EXPECT_TRUE(retained[0][4]);
        EXPECT_FALSE(retained[0][5]);
        std::size_t visible = 0;
        std::size_t dropped = 0;
        for (std::size_t viewIndex = 0; viewIndex < viewCount; ++viewIndex)
        {
            for (std::size_t instance = 0; instance < instanceCount; ++instance)
            {
                const std::uint32_t reason = reasons[viewIndex * instanceCount + instance];
                if (reason == 0)
                {
                    ++visible;
                    EXPECT_TRUE(retained[viewIndex][instance]);
                }
                if (!retained[viewIndex][instance])
                {
                    ++dropped;
                    EXPECT_EQ(reason, 1u);
                }
            }
        }
        EXPECT_GT(visible, 0u);
        EXPECT_GT(dropped, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, compacts_every_instance_once)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // Wide enough to keep every box.
        GpuSceneVkFixture::View view = makeView();
        view.mPlanes[1] = osg::Vec4f(-1, 0, 0, 100000);
        const std::vector<GpuSceneVkFixture::View> views{ view };
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        // Eight cull workgroups, one batch.
        constexpr std::uint32_t boxes = 2048;
        device.mVisible.mHost = true;
        device.mCount.mHost = true;

        for (std::size_t pass = 0; pass < 8; ++pass)
        {
            value.mRing->begin(pass % Vulkan::sFramesInFlight);
            device.prepareImages();
            seed(device, boxes);
            ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
            device.copyCounts(1);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            ASSERT_EQ(counts.size(), 1u);
            ASSERT_EQ(counts[0], boxes);
            ASSERT_NE(device.mVisible.mMapped, nullptr);
            const std::span<const std::uint32_t> visible = mapArena<std::uint32_t>(value, device.mVisible, 0, boxes);
            // The atomic decides each slot.
            std::vector<std::uint32_t> written(visible.begin(), visible.end());
            std::sort(written.begin(), written.end());
            for (std::uint32_t id = 0; id < boxes; ++id)
                ASSERT_EQ(written[id], id) << "pass " << pass;
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_cull_order_in_the_sky)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        // The sky root's bin, blend and depth.
        osg::ref_ptr<osg::StateSet> skyState = makeBin(-1, "RenderBin", true);
        skyState->setMode(GL_BLEND, osg::StateAttribute::ON);
        osg::ref_ptr<osg::Depth> depth = new osg::Depth;
        depth->setWriteMask(false);
        skyState->setAttributeAndModes(depth);
        osg::ref_ptr<osg::StateSet> plainState = makeBin(0, "RenderBin", true);
        const GpuScene::Id sky = GpuSceneVkFixture::bucket(*scene.mScene, *skyState, *program);
        const GpuScene::Id plain = GpuSceneVkFixture::bucket(*scene.mScene, *plainState, *program);
        ASSERT_LT(sky, plain);
        EXPECT_EQ(GpuSceneVkFixture::buckets(*scene.mScene)[sky].mOrder, GpuSceneVkFixture::BinOrder::Traversal);
        EXPECT_FALSE(GpuSceneVkFixture::buckets(*scene.mScene)[plain].mCaptureOrder);

        const std::array<osg::ref_ptr<osg::Geometry>, 2> geometry{ makeBound(1.f), makeBound(2.f) };
        std::vector<GpuSceneVkFixture::Mesh>& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        meshes.resize(geometry.size());
        for (std::size_t i = 0; i < meshes.size(); ++i)
        {
            meshes[i].mGeometry = geometry[i].get();
            meshes[i].mFirstIndex = static_cast<std::uint32_t>(i * 3);
            meshes[i].mIndexCount = 3;
            meshes[i].mBaseVertex = static_cast<std::int32_t>(i * 2);
            meshes[i].mVertexCount = 2;
            meshes[i].mGeneration = 1;
        }
        // Each bucket captures the higher mesh first.
        std::vector<std::vector<GpuSceneVkFixture::Dynamic>> dynamic(1);
        for (const GpuScene::Id bucket : { sky, plain })
            for (const GpuScene::Id mesh : { 1u, 0u })
            {
                GpuSceneVkFixture::Dynamic item;
                item.mGeometry = geometry[mesh];
                item.mMesh = mesh;
                item.mGeneration = 1;
                item.mBucket = bucket;
                item.mOrder = dynamic[0].size();
                dynamic[0].push_back(std::move(item));
            }

        device.mDynamicCommand.mHost = true;
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        value.mRing->begin(0);
        GpuSceneVkFixture::dynamic(*scene.mScene, dynamic, { osg::Vec4f() }, 0, items);
        GpuSceneVkFixture::order(*scene.mScene, items);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_NE(device.mDynamicCommand.mMapped, nullptr);
        const std::span<const VkDrawIndexedIndirectCommand> commands
            = mapArena<VkDrawIndexedIndirectCommand>(value, device.mDynamicCommand, 0, 4);
        ASSERT_EQ(items[0].size(), 2u);
        EXPECT_EQ(commands[items[0][0].mCommand].firstIndex, 3u);
        EXPECT_EQ(commands[items[0][1].mCommand].firstIndex, 0u);
        EXPECT_EQ(commands[2].firstIndex, 0u);
        EXPECT_EQ(commands[3].firstIndex, 3u);
    }

    TEST_F(MWRenderGpuSceneVk, orders_mixed_draws)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> firstState = makeBin(10, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> secondState = makeBin(10, "DepthSortedBin", true);
        secondState->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        const GpuScene::Id first = GpuSceneVkFixture::bucket(*scene.mScene, *firstState, *program);
        const GpuScene::Id second = GpuSceneVkFixture::bucket(*scene.mScene, *secondState, *program);
        ASSERT_NE(first, second);

        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(1);
        chunks[0].mAnchor = osg::Vec3d(1000000005.0, 0.0, 0.0);
        chunks[0].mGeneration = 7;
        chunks[0].mFirstInstance = 0;
        chunks[0].mOrdered = {
            { osg::Vec3f(4.f, 0.f, 0.f), 0, first },
            { osg::Vec3f(0.f, 0.f, 0.f), 1, first },
            { osg::Vec3f(-2.f, 0.f, 0.f), 2, second },
        };
        GpuSceneVkFixture::Record record;
        record.mOrigin = osg::Vec3d(1000000000.0, 0.0, 0.0);
        record.mChunks.push_back({ 1, osg::Vec3f(chunks[0].mAnchor - record.mOrigin), 0, 7,
            static_cast<std::uint32_t>(chunks[0].mOrdered.size()) });
        record.mOrdered = chunks[0].mOrdered;

        std::array<osg::ref_ptr<osg::Geometry>, 3> geometry{
            makeBound(20.f),
            makeBound(-20.f),
            makeBound(100.f),
        };
        const std::array<osg::Matrixd, 3> world{
            osg::Matrixd::translate(-13.f, 0.f, 0.f),
            osg::Matrixd::translate(25.f, 0.f, 0.f),
            osg::Matrixd::translate(-99.f, 0.f, 0.f),
        };
        std::vector<GpuSceneVkFixture::Mesh>& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        meshes.resize(3);
        for (std::size_t i = 0; i < meshes.size(); ++i)
        {
            meshes[i].mGeometry = geometry[i].get();
            meshes[i].mFirstIndex = static_cast<std::uint32_t>(i * 3);
            meshes[i].mIndexCount = 3;
            meshes[i].mBaseVertex = static_cast<std::int32_t>(i * 2);
            meshes[i].mVertexCount = 2;
            meshes[i].mGeneration = 1;
        }
        std::vector<std::vector<GpuSceneVkFixture::Dynamic>> dynamic(1);
        for (std::size_t i = 0; i < geometry.size(); ++i)
        {
            GpuSceneVkFixture::Dynamic item;
            item.mGeometry = geometry[i];
            item.mWorld = osg::Matrixf(world[i]);
            item.mCenter = GpuSceneVkFixture::center(*geometry[i], world[i], {});
            item.mOrder = std::array<std::uint64_t, 3>{ 2, 4, 3 }[i];
            item.mMesh = static_cast<GpuScene::Id>(i);
            item.mGeneration = 1;
            item.mBucket = std::array<GpuScene::Id, 3>{ second, second, first }[i];
            dynamic[0].push_back(std::move(item));
        }
        EXPECT_FLOAT_EQ(dynamic[0][0].mCenter.x(), 7.f);
        EXPECT_FLOAT_EQ(dynamic[0][1].mCenter.x(), 5.f);
        EXPECT_FLOAT_EQ(dynamic[0][2].mCenter.x(), 1.f);

        const auto prepare = [&](std::size_t frame, float direction) {
            std::vector<GpuSceneVkFixture::Placement> placements(1);
            std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
            const osg::Vec4f axis(direction, 0.f, 0.f, 0.f);
            value.mRing->begin(frame);
            GpuSceneVkFixture::chunks(*scene.mScene, record, placements, axis, 0, items[0]);
            EXPECT_TRUE(device.resizeViews(1, 3, static_cast<std::uint32_t>(items[0].size())));
            auto copy = dynamic;
            GpuSceneVkFixture::dynamic(*scene.mScene, copy, { axis }, 0, items);
            GpuSceneVkFixture::order(*scene.mScene, items);
            EXPECT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            return items[0];
        };

        const std::vector<GpuSceneVkFixture::Item> forward = prepare(0, -1.f);
        ASSERT_EQ(forward.size(), 6u);
        EXPECT_FLOAT_EQ(forward[0].mDepth, 9.f);
        EXPECT_FLOAT_EQ(forward[1].mDepth, 7.f);
        EXPECT_FLOAT_EQ(forward[2].mDepth, 5.f);
        EXPECT_FLOAT_EQ(forward[3].mDepth, 5.f);
        EXPECT_FLOAT_EQ(forward[4].mDepth, 3.f);
        EXPECT_FLOAT_EQ(forward[5].mDepth, 1.f);
        EXPECT_EQ(forward[0].mSource, GpuSceneVkFixture::DrawSource::Static);
        EXPECT_EQ(forward[1].mSource, GpuSceneVkFixture::DrawSource::Dynamic);
        EXPECT_EQ(forward[2].mSource, GpuSceneVkFixture::DrawSource::Static);
        EXPECT_EQ(forward[3].mSource, GpuSceneVkFixture::DrawSource::Dynamic);
        EXPECT_LT(forward[2].mIdentity, forward[3].mIdentity);
        EXPECT_EQ(forward[0].mBucket, first);
        EXPECT_EQ(forward[1].mBucket, second);

        const std::vector<GpuSceneVkFixture::Item> reverse = prepare(1, 1.f);
        ASSERT_EQ(reverse.size(), 6u);
        EXPECT_FLOAT_EQ(reverse[0].mDepth, -1.f);
        EXPECT_FLOAT_EQ(reverse[1].mDepth, -3.f);
        EXPECT_FLOAT_EQ(reverse[2].mDepth, -5.f);
        EXPECT_FLOAT_EQ(reverse[3].mDepth, -5.f);
        EXPECT_FLOAT_EQ(reverse[4].mDepth, -7.f);
        EXPECT_FLOAT_EQ(reverse[5].mDepth, -9.f);
        EXPECT_EQ(reverse[2].mSource, GpuSceneVkFixture::DrawSource::Static);
        EXPECT_EQ(reverse[3].mSource, GpuSceneVkFixture::DrawSource::Dynamic);
        EXPECT_LT(reverse[2].mIdentity, reverse[3].mIdentity);
    }

    TEST_F(MWRenderGpuSceneVk, settles_ordered_chunks_by_their_sphere)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> state = makeBin(10, "DepthSortedBin", true);
        const GpuScene::Id bucket = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);

        // Inside, outside, and across the x >= 0 plane.
        const std::array<float, 3> anchors{ 100.f, -100.f, 0.f };
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(anchors.size());
        GpuSceneVkFixture::Record record;
        record.mPlanes = { osg::Vec4f(1, 0, 0, 0), osg::Vec4f(0, 0, 1, 1000) };
        for (std::size_t i = 0; i < anchors.size(); ++i)
        {
            GpuSceneVkFixture::Chunk& chunk = chunks[i];
            chunk.mAnchor = osg::Vec3d(anchors[i], 0.0, 0.0);
            chunk.mGeneration = 7;
            chunk.mFirstInstance = static_cast<GpuScene::Id>(i * 2);
            chunk.mOrdered = {
                { osg::Vec3f(-40.f, 0.f, 0.f), chunk.mFirstInstance, bucket, 5.f },
                { osg::Vec3f(40.f, 0.f, 0.f), chunk.mFirstInstance + 1, bucket, 5.f },
            };
            record.mChunks.push_back({ i, osg::Vec3f(chunk.mAnchor), static_cast<GpuScene::Id>(i), 7,
                static_cast<std::uint32_t>(chunk.mOrdered.size()), 45.f });
            record.mOrdered.insert(record.mOrdered.end(), chunk.mOrdered.begin(), chunk.mOrdered.end());
        }
        const auto instances = [&](GpuSceneVkFixture::Record& source) {
            std::vector<GpuSceneVkFixture::Placement> placements(chunks.size());
            std::vector<GpuSceneVkFixture::Item> items;
            GpuSceneVkFixture::chunks(*scene.mScene, source, placements, osg::Vec4f(0, 0, -1, 0), 1, items);
            std::vector<GpuScene::Id> out;
            out.reserve(items.size());
            for (const GpuSceneVkFixture::Item& item : items)
                out.push_back(item.mInstance);
            return out;
        };
        const std::vector<GpuScene::Id> settled = instances(record);
        EXPECT_EQ(settled, (std::vector<GpuScene::Id>{ 0, 1, 5 }));
        // Unknown spheres test each item and agree.
        for (auto& reference : record.mChunks)
            reference.mRadius = -1.f;
        EXPECT_EQ(instances(record), settled);
    }

    TEST_F(MWRenderGpuSceneVk, matches_reference_order)
    {
        Device& value = shared();

        Scene scene(value);
        using BinOrder = GpuSceneVkFixture::BinOrder;
        using DrawSource = GpuSceneVkFixture::DrawSource;
        using WaterSide = GpuSceneVkFixture::WaterSide;
        struct Policy
        {
            int mBin;
            bool mNested;
            BinOrder mOrder;
        };
        constexpr std::array policies{
            Policy{ -3, false, BinOrder::Depth },
            Policy{ -2, true, BinOrder::Traversal },
            Policy{ 0, false, BinOrder::Depth },
            Policy{ 0, true, BinOrder::Traversal },
            Policy{ 2, true, BinOrder::Depth },
            Policy{ 3, true, BinOrder::Traversal },
            Policy{ 10, true, BinOrder::Depth },
            Policy{ 2, false, BinOrder::Depth },
        };
        constexpr std::array depths{ -100.f, -5.f, -0.f, 0.f, 5.f, 100.f };
        GpuSceneVkFixture::device(*scene.mScene).mDynamicBuckets = static_cast<std::uint32_t>(2 * policies.size());
        std::vector<std::vector<Item>> input(2);
        input[0].reserve(20000);
        const auto add = [&](std::size_t policy, float depth, std::uint64_t identity, DrawSource source, float low,
                             float high, WaterSide side = WaterSide::Near) {
            const Policy& bin = policies[policy];
            Item item;
            item.mBucket = static_cast<GpuScene::Id>(policy + (input[0].size() % 2) * policies.size());
            item.mInstance = static_cast<GpuScene::Id>(input[0].size());
            item.mCommand = static_cast<std::uint32_t>(input[0].size());
            item.mDepth = depth;
            item.mIdentity = identity;
            item.mSource = source;
            item.mOrder = bin.mOrder;
            item.mBin = bin.mBin;
            item.mNested = bin.mNested;
            item.mLow = low;
            item.mHigh = high;
            item.mSide = side;
            input[0].push_back(item);
        };

        add(6, 9.f, 0, DrawSource::Static, 100.f, 100.f, WaterSide::Surface);
        add(6, 8.f, 1, DrawSource::Static, 101.f, 102.f);
        add(6, 8.f, 1, DrawSource::Static, 101.f, 102.f);
        add(6, 8.f, 1, DrawSource::Dynamic, 101.f, 102.f);
        add(6, 8.f, 2, DrawSource::Static, 101.f, 102.f);
        add(6, 7.f, 1, DrawSource::Static, 101.f, 102.f);
        add(6, 8.f, 1, DrawSource::Static, 99.f, 100.f);
        add(5, 8.f, 1, DrawSource::Static, 0.f, 0.f);
        add(7, 8.f, 1, DrawSource::Static, 0.f, 0.f);
        ASSERT_EQ(input[0][1].mDepth, input[0][2].mDepth);
        ASSERT_EQ(input[0][1].mIdentity, input[0][3].mIdentity);
        ASSERT_EQ(input[0][1].mSource, input[0][2].mSource);
        ASSERT_NE(input[0][1].mInstance, input[0][2].mInstance);
        ASSERT_NE(input[0][1].mIdentity, input[0][4].mIdentity);
        ASSERT_NE(input[0][1].mDepth, input[0][5].mDepth);

        std::mt19937 random(0x5eed1234u);
        while (input[0].size() < 20000)
        {
            const std::size_t policy = random() % policies.size();
            float depth = depths[random() % depths.size()];
            if (policies[policy].mOrder == BinOrder::Traversal)
                depth = random() % 2 == 0 ? std::numeric_limits<float>::quiet_NaN()
                                          : std::numeric_limits<float>::infinity();
            const DrawSource source = static_cast<DrawSource>(random() % 3);
            const float low = policy == 6 && random() % 2 == 0 ? 101.f : 99.f;
            add(policy, depth, random() % 128, source, low, low + 1.f);
        }

        for (const Item& item : input[0])
            if (item.mBucket % policies.size() >= policies.size() / 2)
                input[1].push_back(item);
        ASSERT_GE(input[1].size(), 32u);
        ASSERT_LT(input[1].size(), input[0].size());
        // Two ranks leave the rank one bit above depth.
        input.emplace_back();
        for (const Item& item : input[0])
            if (item.mBucket % policies.size() == 4 || item.mBucket % policies.size() == 6)
                input[2].push_back(item);
        ASSERT_GE(input[2].size(), 32u);
        for (const bool split : { false, true })
        {
            auto actual = input;
            auto expected = input;
            if (split)
            {
                ASSERT_TRUE(splitItems(expected[0]));
            }
            for (std::size_t view = 0; view < expected.size(); ++view)
                GpuSceneVkFixture::reference(expected[view], split && view == 0);
            GpuSceneVkFixture::order(*scene.mScene, actual, split ? 0 : GpuScene::sInvalid);
            for (std::size_t view = 0; view < expected.size(); ++view)
                EXPECT_EQ(signature(actual[view]), signature(expected[view])) << view;
        }

        std::vector<Item> smallItems(input[0].begin(), input[0].begin() + 9);
        std::vector<std::vector<Item>> small{ std::move(smallItems) };
        std::vector<Item> smallExpected = small[0];
        GpuSceneVkFixture::reference(smallExpected);
        GpuSceneVkFixture::order(*scene.mScene, small);
        EXPECT_EQ(signature(small[0]), signature(smallExpected));
    }

    TEST_F(MWRenderGpuSceneVk, uses_order_fallbacks)
    {
        Device& value = shared();

        Scene scene(value);
        using BinOrder = GpuSceneVkFixture::BinOrder;
        {
            std::vector<std::vector<Item>> ranks(1);
            GpuSceneVkFixture::device(*scene.mScene).mDynamicBuckets = 1025;
            for (std::uint32_t bin = 1025; bin-- > 0;)
            {
                Item item;
                item.mBucket = bin;
                item.mCommand = bin;
                item.mInstance = bin;
                item.mIdentity = bin;
                item.mOrder = BinOrder::Traversal;
                item.mBin = static_cast<int>(bin);
                item.mNested = true;
                ranks[0].push_back(item);
            }
            GpuSceneVkFixture::order(*scene.mScene, ranks);
            for (std::size_t bin = 0; bin < ranks[0].size(); ++bin)
                EXPECT_EQ(ranks[0][bin].mCommand, bin);
        }
        {
            constexpr std::size_t limit = std::size_t{ 1 } << 20;
            std::vector<std::vector<Item>> items(1);
            items[0].reserve(limit + 1);
            for (std::size_t index = 0; index <= limit; ++index)
            {
                Item item;
                item.mCommand = static_cast<std::uint32_t>(index);
                item.mInstance = static_cast<GpuScene::Id>(index);
                item.mIdentity = index;
                item.mOrder = BinOrder::Depth;
                item.mBin = 10;
                item.mNested = true;
                items[0].push_back(item);
            }
            GpuSceneVkFixture::order(*scene.mScene, items);
            ASSERT_EQ(items[0].size(), limit + 1);
            EXPECT_EQ(items[0].front().mCommand, 0u);
            EXPECT_EQ(items[0][limit - 1].mCommand, limit - 1);
            EXPECT_EQ(items[0].back().mCommand, limit);
        }
    }

    TEST_F(MWRenderGpuSceneVk, orders_blended_draws_around_the_water)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        std::array<osg::ref_ptr<osg::StateSet>, 5> states;
        std::array<GpuScene::Id, 5> ids{};
        for (std::size_t i = 0; i < states.size(); ++i)
        {
            states[i] = makeBin(MWRender::RenderBin_DepthSorted, "DepthSortedBin", true);
            states[i]->setAttribute(new osg::PolygonOffset(static_cast<float>(i), 0.f));
            ids[i] = GpuSceneVkFixture::bucket(*scene.mScene, *states[i], *program);
        }
        const auto [waterId, flameId, sunkenId, crossingId, fernId] = ids;
        ASSERT_EQ(std::set<GpuScene::Id>(ids.begin(), ids.end()).size(), ids.size());

        // The eye is the origin; the fern crosses either water.
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(1);
        chunks[0].mGeneration = 7;
        chunks[0].mFirstInstance = 0;
        chunks[0].mOrdered = {
            { osg::Vec3f(1000.f, 0.f, 300.f), 0, flameId, 100.f },
            { osg::Vec3f(500.f, 0.f, -400.f), 1, sunkenId, 100.f },
            { osg::Vec3f(700.f, 0.f, 0.f), 2, fernId, 150.f },
        };
        GpuSceneVkFixture::Record record;
        record.mChunks.push_back({ 1, osg::Vec3f(), 0, 7, static_cast<std::uint32_t>(chunks[0].mOrdered.size()) });
        record.mOrdered = chunks[0].mOrdered;

        std::array<osg::ref_ptr<osg::Geometry>, 2> geometry{ makeBound(0.f), makeBound(0.f) };
        std::vector<GpuSceneVkFixture::Mesh>& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        meshes.resize(geometry.size());
        for (std::size_t i = 0; i < meshes.size(); ++i)
        {
            meshes[i].mGeometry = geometry[i].get();
            meshes[i].mKey = geometry[i].get();
            meshes[i].mFirstIndex = static_cast<std::uint32_t>(i * 3);
            meshes[i].mIndexCount = 3;
            meshes[i].mBaseVertex = static_cast<std::int32_t>(i * 2);
            meshes[i].mVertexCount = 2;
            meshes[i].mGeneration = 1;
        }
        scene.mScene->setWaterSurface(geometry[0].get());
        std::vector<std::vector<GpuSceneVkFixture::Dynamic>> dynamic(1);
        const std::array<float, 2> xs{ 50.f, 800.f };
        for (std::size_t i = 0; i < xs.size(); ++i)
        {
            GpuSceneVkFixture::Dynamic item;
            item.mGeometry = geometry[i];
            item.mCenter = osg::Vec3f(xs[i], 0.f, 0.f);
            item.mRadius = 50.f;
            item.mOrder = i;
            item.mMesh = static_cast<GpuScene::Id>(i);
            item.mGeneration = 1;
            item.mBucket = i == 0 ? waterId : crossingId;
            dynamic[0].push_back(std::move(item));
        }

        // Bucket, water side kept and command of each range.
        using Drawn = std::vector<std::tuple<GpuScene::Id, int, std::uint32_t>>;
        const auto drawn = [&](std::size_t frame, std::uint32_t mainView, Clockwork::DrawPhase phase, float water) {
            std::vector<GpuSceneVkFixture::Placement> placements(1);
            std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
            const osg::Vec4f axis(-1.f, 0.f, 0.f, 0.f);
            value.mRing->begin(frame);
            GpuSceneVkFixture::chunks(*scene.mScene, record, placements, axis, 0, items[0]);
            EXPECT_TRUE(device.resizeViews(1, 3, static_cast<std::uint32_t>(items[0].size())));
            // The surface and the crossing actor sit at the water.
            auto copy = dynamic;
            for (GpuSceneVkFixture::Dynamic& item : copy[0])
                item.mCenter.z() = water;
            GpuSceneVkFixture::dynamic(*scene.mScene, copy, { axis }, 0, items);
            GpuSceneVkFixture::order(*scene.mScene, items, mainView);
            EXPECT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
            device.mOrderedItems = items;
            std::vector<GpuSceneVkFixture::Range> ranges;
            GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, phase);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            Drawn result;
            for (const GpuSceneVkFixture::Range& range : ranges)
                result.emplace_back(range.mBucket, range.mWaterSide, range.mOffset);
            return result;
        };
        const auto buckets = [](const Drawn& ranges) {
            std::vector<std::pair<GpuScene::Id, int>> result;
            for (const auto& [bucket, side, command] : ranges)
                result.emplace_back(bucket, side);
            return result;
        };
        const auto commands = [](const Drawn& ranges, GpuScene::Id bucket) {
            std::vector<std::uint32_t> result;
            for (const auto& [drawnBucket, side, command] : ranges)
                if (drawnBucket == bucket)
                    result.push_back(command);
            return result;
        };

        // Crossing draws keep the far side, then the near.
        using Ids = std::vector<std::pair<GpuScene::Id, int>>;
        constexpr int all = 0;
        constexpr int farSide = 1;
        constexpr int nearSide = 2;
        EXPECT_EQ(buckets(drawn(0, 0, Clockwork::DrawPhase::BeforeResolve, -100.f)),
            (Ids{ { crossingId, farSide }, { fernId, farSide }, { sunkenId, all } }));
        EXPECT_EQ(buckets(drawn(1, 0, Clockwork::DrawPhase::AfterResolve, -100.f)),
            (Ids{ { waterId, all }, { flameId, all }, { crossingId, nearSide }, { fernId, nearSide } }));
        const Drawn both = drawn(0, 0, Clockwork::DrawPhase::All, -100.f);
        EXPECT_EQ(buckets(both),
            (Ids{ { crossingId, farSide }, { fernId, farSide }, { sunkenId, all }, { waterId, all }, { flameId, all },
                { crossingId, nearSide }, { fernId, nearSide } }));
        // Both halves draw the static's one command.
        const std::vector<std::uint32_t> fern = commands(both, fernId);
        ASSERT_EQ(fern.size(), 2u);
        EXPECT_EQ(fern[0], fern[1]);
        EXPECT_TRUE(drawn(1, GpuScene::sInvalid, Clockwork::DrawPhase::BeforeResolve, -100.f).empty());
        EXPECT_EQ(buckets(drawn(0, GpuScene::sInvalid, Clockwork::DrawPhase::AfterResolve, -100.f)),
            (Ids{ { flameId, all }, { crossingId, all }, { fernId, all }, { sunkenId, all }, { waterId, all } }));
        // The post depth draws a crossing draw once, whole.
        EXPECT_EQ(buckets(drawn(1, 0, Clockwork::DrawPhase::TransparentDepth, -100.f)),
            (Ids{ { sunkenId, all }, { waterId, all }, { flameId, all }, { crossingId, all }, { fernId, all } }));

        // Under the water the flame is beyond it.
        EXPECT_EQ(buckets(drawn(0, 0, Clockwork::DrawPhase::BeforeResolve, 100.f)),
            (Ids{ { flameId, all }, { crossingId, farSide }, { fernId, farSide } }));
        EXPECT_EQ(buckets(drawn(1, 0, Clockwork::DrawPhase::AfterResolve, 100.f)),
            (Ids{ { waterId, all }, { crossingId, nearSide }, { fernId, nearSide }, { sunkenId, all } }));
    }

    TEST_F(MWRenderGpuSceneVk, compiles_twins_again_after_a_define_change)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        const osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        const std::shared_ptr<const Shader::SpirvProgram> before = device.twin(*scene.mScene, *program, false);
        ASSERT_NE(before, nullptr);

        // The settings window flips it at runtime.
        Shader::ShaderManager::DefineMap defines = scene.mShaders.getGlobalDefines();
        defines["forcePPL"] = defines["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(defines);
        // A worker compiles them; the table switches after.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        for (unsigned int frame = 1;
             frame == 1 || (!scene.mScene->twinsCurrent() && std::chrono::steady_clock::now() < until); ++frame)
        {
            value.mRing->begin(0);
            scene.mScene->recordFrame(frame, 0);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());
        const std::shared_ptr<const Shader::SpirvProgram> after = device.twin(*scene.mScene, *program, false);
        ASSERT_NE(after, nullptr);
        EXPECT_NE(after->mFragmentHash, before->mFragmentHash);
    }

    TEST_F(MWRenderGpuSceneVk, reads_counts_with_their_own_stride)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCount.mHost = true;
        device.mBatchCount = 2;
        const std::array<std::uint32_t, 4> recorded{ 1, 2, 3, 4 };

        value.mRing->begin(0);
        ASSERT_TRUE(device.grow(device.mCount, sizeof(recorded)));
        device.stream(device.mCount, recorded.data(), sizeof(recorded));
        device.barrier();
        device.copyCounts(2);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // A cell edit grows the table first.
        device.mBatchCount = 5;
        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), recorded.size());
        const std::size_t stride = device.mCountBatches;
        ASSERT_EQ(stride, 2u);
        // The walk matches what finishFrame does.
        const std::size_t views = counts.size() / stride;
        ASSERT_EQ(views, 2u);
        EXPECT_EQ(counts[(views - 1) * stride + stride - 1], 4u);
    }

    TEST_F(MWRenderGpuSceneVk, clears_counts_for_readback)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCount.mHost = true;
        device.mBatchCount = 1;
        const std::uint32_t nonzero = 17;

        value.mRing->begin(0);
        ASSERT_TRUE(device.grow(device.mCount, sizeof(nonzero)));
        device.stream(device.mCount, &nonzero, sizeof(nonzero));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        value.mRing->begin(1);
        device.zero(device.mCount, 0, sizeof(nonzero));
        device.barrier();
        device.copyCounts(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), 1u);
        EXPECT_EQ(counts[0], 0u);
    }

    TEST_F(MWRenderGpuSceneVk, names_state_in_the_tables)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> state = makeBin(10, "DepthSortedBin", true);
        osg::ref_ptr<osg::Depth> depth = new osg::Depth;
        depth->setWriteMask(false);
        state->setAttributeAndModes(depth);
        state->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.5f));
        const GpuScene::Id bucket = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(1);
        chunks[0].mGeneration = 3;
        chunks[0].mFirstInstance = 12;
        chunks[0].mInstanceCount = 5;
        chunks[0].mProducer = GpuProducer::Groundcover;
        chunks[0].mBatchCounts = { { 0, 5 } };

        const std::string draw = scene.mScene->drawTables();
        EXPECT_THAT(draw, testing::HasSubstr("\"bucket\":" + std::to_string(bucket)));
        EXPECT_THAT(draw, testing::HasSubstr("\"order\":\"depth\""));
        EXPECT_THAT(draw, testing::HasSubstr("\"depth_write\":false"));
        EXPECT_THAT(draw, testing::HasSubstr("\"alpha_test\":\"greater\""));
        EXPECT_THAT(draw, testing::HasSubstr("\"blend\":false"));

        const std::string world = scene.mScene->sceneTables();
        EXPECT_THAT(world, testing::HasSubstr("\"producer\":\"groundcover\""));
        EXPECT_THAT(world, testing::HasSubstr("\"first_instance\":12"));
        EXPECT_THAT(world, testing::HasSubstr("\"instances\":5"));

        // No view culled yet: the light table says so.
        EXPECT_THAT(scene.mScene->lightTables(), testing::HasSubstr("\"absent\":\"no main view\""));
    }

    TEST_F(MWRenderGpuSceneVk, packs_render_bins)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> looseNegative = makeBin(-2, "DepthSortedBin", false);
        osg::ref_ptr<osg::StateSet> nestedNegative = makeBin(-1, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> inherited = new osg::StateSet;
        osg::ref_ptr<osg::StateSet> looseZero = makeBin(0, "SORT_BACK_TO_FRONT", false);
        osg::ref_ptr<osg::StateSet> nestedZero = makeBin(0, "TraversalOrderBin", true);
        osg::ref_ptr<osg::StateSet> nestedFirst = makeBin(2, "TraversalOrderBin", true);
        osg::ref_ptr<osg::StateSet> nestedSecond = makeBin(2, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> looseFirst = makeBin(2, "SORT_BACK_TO_FRONT", false);
        osg::ref_ptr<osg::StateSet> looseSecond = makeBin(2, "TraversalOrderBin", false);
        osg::ref_ptr<osg::StateSet> sameNested = makeBin(4, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> sameLoose = makeBin(4, "DepthSortedBin", false);
        nestedSecond->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        looseSecond->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);

        const GpuScene::Id looseNegativeId = GpuSceneVkFixture::bucket(*scene.mScene, *looseNegative, *program);
        const GpuScene::Id nestedNegativeId = GpuSceneVkFixture::bucket(*scene.mScene, *nestedNegative, *program);
        const GpuScene::Id inheritedId = GpuSceneVkFixture::bucket(*scene.mScene, *inherited, *program);
        const GpuScene::Id looseZeroId = GpuSceneVkFixture::bucket(*scene.mScene, *looseZero, *program);
        const GpuScene::Id nestedZeroId = GpuSceneVkFixture::bucket(*scene.mScene, *nestedZero, *program);
        const GpuScene::Id nestedFirstId = GpuSceneVkFixture::bucket(*scene.mScene, *nestedFirst, *program);
        const GpuScene::Id nestedSecondId = GpuSceneVkFixture::bucket(*scene.mScene, *nestedSecond, *program);
        const GpuScene::Id looseFirstId = GpuSceneVkFixture::bucket(*scene.mScene, *looseFirst, *program);
        const GpuScene::Id looseSecondId = GpuSceneVkFixture::bucket(*scene.mScene, *looseSecond, *program);
        const GpuScene::Id sameNestedId = GpuSceneVkFixture::bucket(*scene.mScene, *sameNested, *program);
        const GpuScene::Id sameLooseId = GpuSceneVkFixture::bucket(*scene.mScene, *sameLoose, *program);

        std::vector<GpuSceneVkFixture::Bucket>& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
        ASSERT_NE(sameNestedId, sameLooseId);
        ASSERT_EQ(buckets[looseZeroId].mOrder, GpuSceneVkFixture::BinOrder::State);
        ASSERT_EQ(buckets[nestedFirstId].mOrder, GpuSceneVkFixture::BinOrder::Traversal);
        ASSERT_EQ(buckets[nestedSecondId].mOrder, GpuSceneVkFixture::BinOrder::Traversal);
        ASSERT_EQ(buckets[looseFirstId].mOrder, GpuSceneVkFixture::BinOrder::Depth);
        ASSERT_EQ(buckets[looseSecondId].mOrder, GpuSceneVkFixture::BinOrder::Depth);
        buckets[inheritedId].mCommandOffset = 0;
        buckets[inheritedId].mCommandCount = 1;
        buckets[looseZeroId].mCommandOffset = 1;
        buckets[looseZeroId].mCommandCount = 1;
        device.mCommandCount = 2;

        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        const auto add = [&](GpuScene::Id bucket, float depth, std::uint64_t identity,
                             GpuSceneVkFixture::DrawSource source = GpuSceneVkFixture::DrawSource::Static) {
            const GpuSceneVkFixture::Bucket& record = buckets[bucket];
            const std::uint32_t command = source != GpuSceneVkFixture::DrawSource::Static
                ? static_cast<std::uint32_t>(50 + items[0].size())
                : 0;
            items[0].push_back({ bucket, static_cast<GpuScene::Id>(items[0].size()), 0, command, depth, identity,
                source, record.mOrder, record.mBin, record.mNested });
        };
        add(looseSecondId, 2.f, 1);
        add(nestedFirstId, 1.f, 5);
        add(nestedSecondId, 100.f, 4, GpuSceneVkFixture::DrawSource::Dynamic);
        add(nestedFirstId, 0.f, 6, GpuSceneVkFixture::DrawSource::Mutable);
        add(looseFirstId, 9.f, 8);
        add(nestedZeroId, 0.f, 3);
        add(nestedNegativeId, 4.f, 2);
        add(looseNegativeId, 5.f, 1);

        value.mRing->begin(0);
        ASSERT_TRUE(device.resizeViews(1, 0, 7));
        GpuSceneVkFixture::order(*scene.mScene, items);
        ASSERT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
        device.mOrderedItems = items;
        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::vector<GpuScene::Id> expectedBuckets{ looseNegativeId, nestedNegativeId, inheritedId, looseZeroId,
            nestedZeroId, nestedSecondId, nestedFirstId, nestedFirstId, looseFirstId, looseSecondId };
        ASSERT_EQ(ranges.size(), expectedBuckets.size());
        for (std::size_t i = 0; i < ranges.size(); ++i)
            EXPECT_EQ(ranges[i].mBucket, expectedBuckets[i]);
        EXPECT_EQ(ranges[5].mSource, GpuSceneVkFixture::DrawSource::Dynamic);
        EXPECT_EQ(ranges[6].mSource, GpuSceneVkFixture::DrawSource::Static);
        EXPECT_EQ(ranges[7].mSource, GpuSceneVkFixture::DrawSource::Mutable);

        GpuSceneVkFixture::ranges(*scene.mScene, 0, true, ranges);
        ASSERT_EQ(ranges.size(), 2u);
        EXPECT_EQ(ranges[0].mBucket, looseNegativeId);
        EXPECT_EQ(ranges[1].mBucket, nestedNegativeId);
    }

    TEST_F(MWRenderGpuSceneVk, collects_each_bin_across_interleaved_items)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> nearState = makeBin(2, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> farState = makeBin(4, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> looseState = makeBin(2, "DepthSortedBin", false);
        const GpuScene::Id nearId = GpuSceneVkFixture::bucket(*scene.mScene, *nearState, *program);
        const GpuScene::Id farId = GpuSceneVkFixture::bucket(*scene.mScene, *farState, *program);
        const GpuScene::Id looseId = GpuSceneVkFixture::bucket(*scene.mScene, *looseState, *program);
        std::vector<GpuSceneVkFixture::Bucket>& buckets = GpuSceneVkFixture::buckets(*scene.mScene);

        // Bins alternate, so no bin's items are contiguous.
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        const std::array<GpuScene::Id, 7> order{ nearId, farId, looseId, nearId, farId, nearId, looseId };
        for (std::size_t i = 0; i < order.size(); ++i)
        {
            const GpuSceneVkFixture::Bucket& record = buckets[order[i]];
            items[0].push_back({ order[i], static_cast<GpuScene::Id>(i), 0, static_cast<std::uint32_t>(10 + 2 * i), 1.f,
                i, GpuSceneVkFixture::DrawSource::Dynamic, record.mOrder, record.mBin, record.mNested });
        }

        value.mRing->begin(0);
        ASSERT_TRUE(device.resizeViews(1, 0, static_cast<std::uint32_t>(order.size())));
        device.mOrderedItems = items;
        EXPECT_FALSE(scene.mScene->hasRanges(Clockwork::DrawPass{}));
        GpuSceneVkFixture::order(*scene.mScene, device.mOrderedItems);
        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // Each bin draws its items in their listed order.
        const std::vector<std::pair<GpuScene::Id, std::uint32_t>> expected{ { nearId, 10 }, { nearId, 16 },
            { nearId, 20 }, { farId, 12 }, { farId, 18 }, { looseId, 14 }, { looseId, 22 } };
        std::vector<std::pair<GpuScene::Id, std::uint32_t>> drawn;
        drawn.reserve(ranges.size());
        for (const GpuSceneVkFixture::Range& range : ranges)
            drawn.emplace_back(range.mBucket, range.mOffset);
        EXPECT_EQ(drawn, expected);
    }

    TEST_F(MWRenderGpuSceneVk, resets_order_commands)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCount.mHost = true;
        device.mVisible.mHost = true;
        device.mCommand.mHost = true;
        GpuSceneVkFixture::View visible = makeView();
        GpuSceneVkFixture::View hidden = visible;
        hidden.mPlanes[0] = osg::Vec4f(1.f, 0.f, 0.f, -10.f);
        std::vector<GpuSceneVkFixture::View> views{ visible, hidden };
        std::vector<GpuSceneVkFixture::Placement> placements(2);
        for (GpuSceneVkFixture::Placement& placement : placements)
            placement.mMeta[0] = 1;
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(2);
        items[0].push_back({ 0, 0, 0 });
        items[1].push_back({ 0, 0, 1 });

        value.mRing->begin(0);
        device.prepareImages();
        seed(device, sBoxes, true);
        ASSERT_TRUE(device.resizeViews(2, sBoxes, 2));
        ASSERT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, sBoxes, placements, 2));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_NE(device.mCommand.mMapped, nullptr);
        ASSERT_NE(device.mVisible.mMapped, nullptr);
        const std::span<const VkDrawIndexedIndirectCommand> first
            = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand, device.mOrderedCommand, 2);
        const std::span<const std::uint32_t> identities
            = mapArena<std::uint32_t>(value, device.mVisible, device.mOrderedVisible, 2);
        EXPECT_EQ(first[0].instanceCount, 1u);
        EXPECT_EQ(first[1].instanceCount, 0u);
        EXPECT_EQ(first[0].firstInstance, device.mOrderedVisible);
        EXPECT_EQ(first[1].firstInstance, device.mOrderedVisible + 1);
        EXPECT_EQ(identities[0], 0u);
        EXPECT_EQ(identities[1], 0u);

        views[0] = hidden;
        value.mRing->begin(1);
        device.prepareImages();
        ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, sBoxes, placements, 2));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::span<const VkDrawIndexedIndirectCommand> second
            = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand, device.mOrderedCommand, 2);
        EXPECT_EQ(second[0].instanceCount, 0u);
        EXPECT_EQ(second[1].instanceCount, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, orders_reflection_slabs_back_to_front)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> first = makeBin(10, "DepthSortedBin", false);
        osg::ref_ptr<osg::StateSet> second = makeBin(10, "DepthSortedBin", false);
        second->setMode(GL_CULL_FACE, osg::StateAttribute::ON);
        const GpuScene::Id near = GpuSceneVkFixture::bucket(*scene.mScene, *first, *program);
        const GpuScene::Id far = GpuSceneVkFixture::bucket(*scene.mScene, *second, *program);
        ASSERT_LT(near, far);
        ASSERT_EQ(GpuSceneVkFixture::buckets(*scene.mScene)[far].mOrder, GpuSceneVkFixture::BinOrder::Depth);
        // Chunk zero is nearest, chunk one farthest.
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(3);
        const std::array<std::vector<GpuScene::Id>, 3> held{ { { near }, { near, far }, { far } } };
        GpuSceneVkFixture::Record record;
        const std::array<float, 3> offsets{ 200.f, 4000.f, 1000.f };
        for (GpuScene::Id slot = 0; slot < 3; ++slot)
        {
            GpuSceneVkFixture::Chunk& chunk = chunks[slot];
            chunk.mGeneration = 7 + slot;
            chunk.mBounds = osg::BoundingSphered(osg::Vec3d(), 1.0);
            // In chunk one the far bucket sits farther.
            for (const GpuScene::Id bucket : held[slot])
                chunk.mOrdered.push_back(
                    { osg::Vec3f(bucket == far ? 0.5f : -0.5f, 0.f, 0.f), slot * 4 + bucket, bucket, 0.5f });
            // Chunk two's copies make the view busy enough.
            if (slot == 2)
                chunk.mOrdered.resize(GpuSceneVkFixture::sSlabItems, chunk.mOrdered.front());
            GpuSceneVkFixture::depthBuckets(*scene.mScene, chunk);
            record.mChunks.push_back({ slot, osg::Vec3f(offsets[slot], 0.f, 0.f), slot, chunk.mGeneration,
                static_cast<std::uint32_t>(chunk.mOrdered.size()), 4.f });
            record.mOrdered.insert(record.mOrdered.end(), chunk.mOrdered.begin(), chunk.mOrdered.end());
        }
        std::vector<GpuSceneVkFixture::Placement> placements(3);
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        EXPECT_TRUE(GpuSceneVkFixture::chunks(
            *scene.mScene, record, placements, osg::Vec4f(-1.f, 0.f, 0.f, 0.f), 0, items[0], false, true));
        GpuSceneVkFixture::order(*scene.mScene, items);
        // One item per slab and bucket, far slabs and buckets first.
        ASSERT_EQ(items[0].size(), 4u);
        std::vector<GpuScene::Id> buckets;
        for (const GpuSceneVkFixture::Item& item : items[0])
            buckets.push_back(item.mBucket);
        EXPECT_EQ(buckets, (std::vector<GpuScene::Id>{ far, near, far, near }));
        EXPECT_EQ(items[0][0].mSlab, 0u);
        EXPECT_EQ(items[0][1].mSlab, 0u);
        EXPECT_GT(items[0][2].mSlab, 0u);
        EXPECT_LT(items[0][2].mSlab, GpuSceneVkFixture::sSlabs - 1);
        EXPECT_EQ(items[0][3].mSlab, GpuSceneVkFixture::sSlabs - 1);
    }

    TEST_F(MWRenderGpuSceneVk, slabs_only_busy_reflections)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> state = makeBin(10, "DepthSortedBin", false);
        const GpuScene::Id bucket = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);
        ASSERT_EQ(GpuSceneVkFixture::buckets(*scene.mScene)[bucket].mOrder, GpuSceneVkFixture::BinOrder::Depth);
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(1);
        GpuSceneVkFixture::Chunk& chunk = chunks[0];
        chunk.mGeneration = 3;
        chunk.mBounds = osg::BoundingSphered(osg::Vec3d(), 8.0);
        // One item short of the threshold, then at it.
        for (const std::uint32_t count : { GpuSceneVkFixture::sSlabItems - 1, GpuSceneVkFixture::sSlabItems })
        {
            chunk.mOrdered.clear();
            for (std::uint32_t item = 0; item < count; ++item)
                chunk.mOrdered.push_back({ osg::Vec3f(static_cast<float>(item % 8), 0.f, 0.f), item, bucket, 0.5f });
            GpuSceneVkFixture::depthBuckets(*scene.mScene, chunk);
            GpuSceneVkFixture::Record record;
            record.mChunks.push_back({ 0, osg::Vec3f(1000.f, 0.f, 0.f), 0, chunk.mGeneration, count, 16.f });
            record.mOrdered = chunk.mOrdered;
            std::vector<GpuSceneVkFixture::Placement> placements(1);
            std::vector<GpuSceneVkFixture::Item> items;
            const bool slabbed = GpuSceneVkFixture::chunks(
                *scene.mScene, record, placements, osg::Vec4f(-1.f, 0.f, 0.f, 0.f), 0, items, false, true);
            const auto slabItems = std::count_if(items.begin(), items.end(),
                [](const GpuSceneVkFixture::Item& item) { return item.mSlab != GpuScene::sInvalid; });
            if (count < GpuSceneVkFixture::sSlabItems)
            {
                // Each item sorts on its own.
                EXPECT_FALSE(slabbed);
                EXPECT_EQ(items.size(), count);
                EXPECT_EQ(slabItems, 0);
            }
            else
            {
                // The slabs the chunk spans stand for every item.
                EXPECT_TRUE(slabbed);
                EXPECT_GE(items.size(), 1u);
                EXPECT_LE(items.size(), GpuSceneVkFixture::sSlabs);
                EXPECT_EQ(static_cast<std::size_t>(slabItems), items.size());
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, sorts_slab_instances_on_every_frame)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // The packs run wherever the compact stage does.
        device.mPacks = device.mRunnable[GpuSceneVkFixture::Device::StageCompact];
        ASSERT_TRUE(device.slabsReady());
        device.mVisible.mHost = true;
        device.mCommand.mHost = true;
        // Depth along the view axis is x: larger x draws first.
        std::vector<GpuSceneVkFixture::View> views{ makeView() };
        device.mSlabAxis = osg::Vec4f(-1.f, 0.f, 0.f, 0.f);
        std::vector<GpuSceneVkFixture::Placement> placements(3);
        for (GpuSceneVkFixture::Placement& placement : placements)
            placement.mMeta[0] = 1;
        // One octave from x = 5 spans every slab.
        device.mSlabNear = 5.f;
        device.mSlabScale = static_cast<float>(GpuSceneVkFixture::sSlabs);
        const auto slabOf = [&](float depth) {
            const float step = std::log2(depth / device.mSlabNear) * device.mSlabScale;
            return GpuSceneVkFixture::sSlabs - 1 - static_cast<std::uint32_t>(std::min(step, 31.f));
        };
        const std::array<std::array<std::uint32_t, 2>, 1> spans{ { { 0, 1 } } };
        const std::array<std::array<std::uint32_t, 4>, 1> depthBatches{ { { 0, 0, 0, 0 } } };
        const GpuSceneVkFixture::Batch batch{ 0, 3, 0, 0, 0, 2, 0, { 0, 1 } };

        // One key per lane, several, the shared cap, then tiles.
        for (const std::uint32_t boxes : { 200u, 600u, 1024u, 1100u })
        {
            std::vector<GpuSceneVkFixture::Instance> instances;
            // Odd boxes sit a little farther within their slab.
            const auto depth = [](std::uint32_t box) {
                return static_cast<float>(5 + box % 5) + static_cast<float>(box % 2) * 0.01f;
            };
            for (std::uint32_t box = 0; box < boxes; ++box)
            {
                instances.push_back(makeBox(depth(box), 0));
                instances.back().mMeta[1] = box % 3;
            }
            std::vector<std::uint32_t> expected(boxes);
            std::iota(expected.begin(), expected.end(), 0u);
            std::stable_sort(expected.begin(), expected.end(),
                [&](std::uint32_t left, std::uint32_t right) { return depth(left) > depth(right); });
            std::array<std::uint32_t, GpuSceneVkFixture::sSlabs> sizes{};
            for (std::uint32_t box = 0; box < boxes; ++box)
                ++sizes[slabOf(depth(box))];
            // Five depths fill five distinct slabs.
            ASSERT_EQ(std::count_if(sizes.begin(), sizes.end(), [](std::uint32_t size) { return size != 0; }), 5);
            std::vector<std::uint32_t> previous;
            for (int frame = 0; frame < 3; ++frame)
            {
                device.mBatchCount = 1;
                device.mSlotCount = boxes;
                device.mCommandCount = 1;
                device.mBucketCount = 1;
                device.mViewCapacity = 0;
                device.mSlabView = 0;
                value.mRing->begin(0);
                device.prepareImages();
                device.grow(device.mVertex, 64);
                device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
                device.stream(device.mBatch, &batch, sizeof(batch));
                device.stream(device.mBucketSpan, spans.data(), sizeof(spans));
                device.stream(device.mDepthSpan, spans.data(), sizeof(spans));
                device.stream(device.mDepthBatch, depthBatches.data(), sizeof(depthBatches));
                device.mDepthBucketCount = 1;
                device.mDepthBatchCount = 1;
                device.mDepthCommandCount = 1;
                device.stream(device.mOcclusion, nullptr, 0);
                ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, boxes, placements));
                EXPECT_TRUE(device.mSlabsPacked);
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();

                const std::span<const std::uint32_t> sorted
                    = mapArena<std::uint32_t>(value, device.mVisible, device.mSlabVisible, boxes);
                const std::vector<std::uint32_t> words(sorted.begin(), sorted.end());
                // Far to near, then instance order.
                EXPECT_EQ(words, expected) << boxes;
                if (frame != 0)
                {
                    EXPECT_EQ(words, previous) << boxes;
                }
                previous = words;
                const std::span<const VkDrawIndexedIndirectCommand> commands = mapArena<VkDrawIndexedIndirectCommand>(
                    value, device.mCommand, 0, std::size_t{ device.mSlabGate } + GpuSceneVkFixture::sSlabs);
                std::uint32_t start = 0;
                for (std::uint32_t slab = 0; slab < GpuSceneVkFixture::sSlabs; ++slab)
                {
                    const VkDrawIndexedIndirectCommand& command = commands[device.mSlabCommand + slab];
                    EXPECT_EQ(command.instanceCount, sizes[slab]) << slab;
                    EXPECT_EQ(command.firstInstance, device.mSlabVisible + start) << slab;
                    start += sizes[slab];
                    // Live slabs draw one packed command each.
                    const std::uint32_t live = sizes[slab] != 0 ? 1u : 0u;
                    EXPECT_EQ(commands[device.mSlabGate + slab].indexCount, live) << slab;
                    if (live != 0)
                    {
                        EXPECT_EQ(commands[device.mSlabCompact + slab].instanceCount, sizes[slab]) << slab;
                    }
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, packs_slab_meshes_far_first)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // The packs run wherever the compact stage does.
        device.mPacks = device.mRunnable[GpuSceneVkFixture::Device::StageCompact];
        ASSERT_TRUE(device.slabsReady());
        device.mCommand.mHost = true;
        std::vector<GpuSceneVkFixture::View> views{ makeView() };
        device.mSlabAxis = osg::Vec4f(-1.f, 0.f, 0.f, 0.f);
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        device.mSlabNear = 5.f;
        device.mSlabScale = static_cast<float>(GpuSceneVkFixture::sSlabs);
        // Mesh one's median is farther; mesh zero holds the farthest.
        const std::array<float, 6> depths{ 6.045f, 6.f, 6.005f, 6.02f, 6.03f, 6.025f };
        std::vector<GpuSceneVkFixture::Instance> instances;
        instances.reserve(depths.size());
        for (std::uint32_t box = 0; box < depths.size(); ++box)
            instances.push_back(makeBox(depths[box], box / 3));
        const std::uint32_t slab = GpuSceneVkFixture::sSlabs - 1
            - static_cast<std::uint32_t>(std::log2(6.f / device.mSlabNear) * device.mSlabScale);
        // Both meshes share one bucket, mesh zero first.
        const std::array<std::array<std::uint32_t, 2>, 1> spans{ { { 0, 2 } } };
        const std::array<std::array<std::uint32_t, 4>, 2> depthBatches{ { { 0, 0, 0, 0 }, { 1, 0, 1, 0 } } };
        const std::array<GpuSceneVkFixture::Batch, 2> batches{ { { 0, 3, 0, 0, 0, 2, 0, { 0, 2 } },
            { 0, 6, 0, 3, 1, 2, 0, { 0, 2 } } } };
        for (int frame = 0; frame < 2; ++frame)
        {
            device.mBatchCount = 2;
            device.mSlotCount = 6;
            device.mCommandCount = 2;
            device.mBucketCount = 1;
            device.mViewCapacity = 0;
            device.mSlabView = 0;
            value.mRing->begin(0);
            device.prepareImages();
            device.grow(device.mVertex, 64);
            device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
            device.stream(device.mBatch, batches.data(), sizeof(batches));
            device.stream(device.mBucketSpan, spans.data(), sizeof(spans));
            device.stream(device.mDepthSpan, spans.data(), sizeof(spans));
            device.stream(device.mDepthBatch, depthBatches.data(), sizeof(depthBatches));
            device.mDepthBucketCount = 1;
            device.mDepthBatchCount = 2;
            device.mDepthCommandCount = 2;
            device.stream(device.mOcclusion, nullptr, 0);
            ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, 6, placements));
            EXPECT_TRUE(device.mSlabsPacked);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            const std::span<const VkDrawIndexedIndirectCommand> commands = mapArena<VkDrawIndexedIndirectCommand>(
                value, device.mCommand, 0, std::size_t{ device.mSlabGate } + GpuSceneVkFixture::sSlabs);
            EXPECT_EQ(commands[device.mSlabGate + slab].indexCount, 2u) << frame;
            // The farther median draws first.
            const std::size_t packed = std::size_t{ device.mSlabCompact } + std::size_t{ slab } * 2;
            EXPECT_EQ(commands[packed].indexCount, 6u) << frame;
            EXPECT_EQ(commands[packed + 1].indexCount, 3u) << frame;
            EXPECT_EQ(commands[packed].instanceCount, 3u) << frame;
            EXPECT_EQ(commands[packed + 1].instanceCount, 3u) << frame;
        }
    }

    TEST_F(MWRenderGpuSceneVk, packs_many_slab_meshes_by_depth)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        // The packs run wherever the compact stage does.
        device.mPacks = device.mRunnable[GpuSceneVkFixture::Device::StageCompact];
        ASSERT_TRUE(device.slabsReady());
        device.mCommand.mHost = true;
        std::vector<GpuSceneVkFixture::View> views{ makeView() };
        device.mSlabAxis = osg::Vec4f(-1.f, 0.f, 0.f, 0.f);
        std::vector<GpuSceneVkFixture::Placement> placements(1);
        placements[0].mMeta[0] = 1;
        device.mSlabNear = 5.f;
        device.mSlabScale = static_cast<float>(GpuSceneVkFixture::sSlabs);
        const std::uint32_t slab = GpuSceneVkFixture::sSlabs - 1
            - static_cast<std::uint32_t>(std::log2(6.f / device.mSlabNear) * device.mSlabScale);
        // Ranks share lanes at 300; past 1024 command order stays.
        for (const std::uint32_t meshes : { 300u, 1100u })
        {
            // One box per mesh, depths shuffled inside one slab.
            const auto depth = [meshes](std::uint32_t mesh) {
                return 5.96f + static_cast<float>((mesh * 7919u) % meshes) * 0.0001f;
            };
            std::vector<GpuSceneVkFixture::Instance> instances;
            std::vector<GpuSceneVkFixture::Batch> batches;
            std::vector<std::array<std::uint32_t, 4>> depthBatches;
            for (std::uint32_t mesh = 0; mesh < meshes; ++mesh)
            {
                instances.push_back(makeBox(depth(mesh), mesh));
                batches.push_back({ 0, mesh + 1, 0, mesh, mesh, 2, 0, { 0, meshes } });
                depthBatches.push_back({ mesh, 0, mesh, 0 });
            }
            std::vector<std::uint32_t> expected(meshes);
            std::iota(expected.begin(), expected.end(), 1u);
            if (meshes <= 1024)
                std::sort(expected.begin(), expected.end(),
                    [&](std::uint32_t left, std::uint32_t right) { return depth(left - 1) > depth(right - 1); });
            const std::array<std::array<std::uint32_t, 2>, 1> spans{ { { 0, meshes } } };
            for (int frame = 0; frame < 2; ++frame)
            {
                device.mBatchCount = meshes;
                device.mSlotCount = meshes;
                device.mCommandCount = meshes;
                device.mBucketCount = 1;
                device.mViewCapacity = 0;
                device.mSlabView = 0;
                value.mRing->begin(0);
                device.prepareImages();
                device.grow(device.mVertex, 64);
                device.stream(device.mInstance, instances.data(), instances.size() * sizeof(instances[0]));
                device.stream(device.mBatch, batches.data(), batches.size() * sizeof(batches[0]));
                device.stream(device.mBucketSpan, spans.data(), sizeof(spans));
                device.stream(device.mDepthSpan, spans.data(), sizeof(spans));
                device.stream(device.mDepthBatch, depthBatches.data(), depthBatches.size() * sizeof(depthBatches[0]));
                device.mDepthBucketCount = 1;
                device.mDepthBatchCount = meshes;
                device.mDepthCommandCount = meshes;
                device.stream(device.mOcclusion, nullptr, 0);
                ASSERT_TRUE(GpuSceneVkFixture::dispatch(*scene.mScene, views, meshes, placements));
                EXPECT_TRUE(device.mSlabsPacked);
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();

                const std::span<const VkDrawIndexedIndirectCommand> commands = mapArena<VkDrawIndexedIndirectCommand>(
                    value, device.mCommand, 0, std::size_t{ device.mSlabGate } + GpuSceneVkFixture::sSlabs);
                EXPECT_EQ(commands[device.mSlabGate + slab].indexCount, meshes) << frame;
                std::vector<std::uint32_t> packed(meshes);
                const std::size_t base = std::size_t{ device.mSlabCompact } + std::size_t{ slab } * meshes;
                for (std::size_t index = 0; index < meshes; ++index)
                    packed[index] = commands[base + index].indexCount;
                EXPECT_EQ(packed, expected) << meshes << " " << frame;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_first_person_bin_apart)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> worldState = makeBin(0, "RenderBin", false);
        osg::ref_ptr<osg::StateSet> armsState = makeBin(MWRender::RenderBin_FirstPerson, "DepthClear", false);
        const GpuScene::Id worldId = GpuSceneVkFixture::bucket(*scene.mScene, *worldState, *program);
        const GpuScene::Id armsId = GpuSceneVkFixture::bucket(*scene.mScene, *armsState, *program);
        ASSERT_NE(worldId, armsId);

        std::vector<GpuSceneVkFixture::Bucket>& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
        buckets[worldId].mCommandOffset = 0;
        buckets[worldId].mCommandCount = 1;
        buckets[armsId].mCommandOffset = 1;
        buckets[armsId].mCommandCount = 1;
        device.mCommandCount = 2;

        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::BeforeResolve);
        ASSERT_EQ(ranges.size(), 1u);
        EXPECT_EQ(ranges[0].mBucket, worldId);

        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::AfterResolve);
        EXPECT_TRUE(ranges.empty());

        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::All);
        ASSERT_EQ(ranges.size(), 1u);
        EXPECT_EQ(ranges[0].mBucket, worldId);

        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, Clockwork::DrawPhase::FirstPerson);
        ASSERT_EQ(ranges.size(), 1u);
        EXPECT_EQ(ranges[0].mBucket, armsId);
    }
}
