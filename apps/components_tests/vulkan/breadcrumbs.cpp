#include "fixture.hpp"

#include <components/diagnostics/crasharena.hpp>
#include <components/vulkan/breadcrumbs.hpp>
#include <components/vulkan/device.hpp>

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    struct Rig
    {
        std::unique_ptr<Instance> mInstance;
        std::unique_ptr<Device> mDevice;
        std::string mError;
    };

    Rig makeRig(bool full)
    {
        Rig rig;
        try
        {
            InstanceOptions options;
            options.mEntry = TestingVulkan::entry();
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            options.mFullDiagnostics = full;
            rig.mInstance = std::make_unique<Instance>(options);
            rig.mDevice = std::make_unique<Device>(*rig.mInstance);
        }
        catch (const std::exception& error)
        {
            rig.mError = error.what();
        }
        return rig;
    }

    bool heardValidation(const Instance& instance)
    {
        const std::vector<DebugMessage> messages = instance.messages();
        return std::any_of(messages.begin(), messages.end(),
            [](const DebugMessage& message) { return message.mId.starts_with("VUID"); });
    }

    /// Records one command buffer, submits it and waits.
    template <class Record>
    void submitRecorded(const Device& device, Record&& record)
    {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex = device.queueFamily();
        VkCommandPool pool = VK_NULL_HANDLE;
        check(vkCreateCommandPool(device.handle(), &poolInfo, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo allocateInfo{};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = pool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        check(vkAllocateCommandBuffers(device.handle(), &allocateInfo, &commands), "vkAllocateCommandBuffers");

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        check(vkBeginCommandBuffer(commands, &beginInfo), "vkBeginCommandBuffer");
        record(commands);
        check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");

        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commands;
        check(vkQueueSubmit(device.queue(), 1, &submitInfo, VK_NULL_HANDLE), "vkQueueSubmit");
        check(vkQueueWaitIdle(device.queue()), "vkQueueWaitIdle");
        vkDestroyCommandPool(device.handle(), pool, nullptr);
    }

    /// Marks both edges of each pass, then waits.
    void recordPasses(const Device& device, Breadcrumbs& breadcrumbs, const std::vector<std::string>& passes)
    {
        submitRecorded(device, [&](VkCommandBuffer commands) {
            for (const std::string& pass : passes)
            {
                breadcrumbs.mark(commands, pass, false);
                breadcrumbs.mark(commands, pass, true);
            }
        });
    }

    std::vector<Diagnostics::RawBreadcrumb> lastRecords(const Breadcrumbs& breadcrumbs)
    {
        std::vector<char> room(
            sizeof(Diagnostics::RawHeader) + Diagnostics::sBreadcrumbRecords * sizeof(Diagnostics::RawBreadcrumb));
        breadcrumbs.copyLast(room);
        Diagnostics::RawHeader header;
        std::memcpy(&header, room.data(), sizeof(header));
        std::vector<Diagnostics::RawBreadcrumb> records(header.mRecords);
        std::memcpy(records.data(), room.data() + sizeof(header), records.size() * sizeof(Diagnostics::RawBreadcrumb));
        return records;
    }

    TEST(VulkanBreadcrumbs, stay_off_without_full_diagnostics)
    {
        const Rig rig = makeRig(false);
        if (rig.mDevice == nullptr)
            GTEST_SKIP() << rig.mError;
        EXPECT_EQ(rig.mDevice->breadcrumbs(), nullptr);
        const std::vector<std::string>& enabled = rig.mDevice->enabledExtensions();
        EXPECT_EQ(std::count(enabled.begin(), enabled.end(), VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME), 0);
        EXPECT_EQ(std::count(enabled.begin(), enabled.end(), VK_AMD_BUFFER_MARKER_EXTENSION_NAME), 0);
    }

    TEST(VulkanBreadcrumbs, markers_name_the_last_pass_edge)
    {
        const Rig rig = makeRig(true);
        if (rig.mDevice == nullptr)
            GTEST_SKIP() << rig.mError;
        if (!rig.mDevice->caps().mBufferMarker)
            GTEST_SKIP() << "No buffer markers on this device";
        ASSERT_NE(rig.mDevice->breadcrumbs(), nullptr);

        // Markers are host memory, readable on a live device.
        Breadcrumbs markers(*rig.mDevice, false, true);
        recordPasses(*rig.mDevice, markers, { "gpu.shadow", "gpu.main" });
        markers.readLost(rig.mDevice->queue());
        const std::vector<Diagnostics::RawBreadcrumb> records = lastRecords(markers);
        ASSERT_EQ(records.size(), 2u);
        EXPECT_EQ(records[0].mStage, static_cast<std::uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        EXPECT_EQ(records[1].mStage, static_cast<std::uint32_t>(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT));
        for (const Diagnostics::RawBreadcrumb& record : records)
        {
            EXPECT_EQ(std::string_view(record.mSource.data()), "marker");
            EXPECT_EQ(std::string_view(record.mPass.data()), "gpu.main");
            EXPECT_EQ(record.mSequence, 4u);
            EXPECT_EQ(record.mEnd, 1u);
        }
        EXPECT_FALSE(heardValidation(*rig.mInstance));
    }

    TEST(VulkanBreadcrumbs, names_past_the_table_as_other_passes)
    {
        const Rig rig = makeRig(true);
        if (rig.mDevice == nullptr)
            GTEST_SKIP() << rig.mError;
        if (!rig.mDevice->caps().mBufferMarker)
            GTEST_SKIP() << "No buffer markers on this device";

        Breadcrumbs markers(*rig.mDevice, false, true);
        std::vector<std::string> passes;
        passes.reserve(300);
        for (int i = 0; i < 300; ++i)
            passes.push_back(std::format("pass {}", i));
        recordPasses(*rig.mDevice, markers, passes);
        markers.readLost(rig.mDevice->queue());
        const std::vector<Diagnostics::RawBreadcrumb> records = lastRecords(markers);
        ASSERT_EQ(records.size(), 2u);
        EXPECT_EQ(std::string_view(records[0].mPass.data()), "other passes");
    }
}

namespace
{
    TEST(VulkanBreadcrumbs, draw_marks_name_the_bucket_behind_the_last_marker)
    {
        const Rig rig = makeRig(true);
        if (rig.mDevice == nullptr)
            GTEST_SKIP() << rig.mError;
        if (!rig.mDevice->caps().mBufferMarker)
            GTEST_SKIP() << "No buffer markers on this device";

        Breadcrumbs markers(*rig.mDevice, false, true);
        submitRecorded(*rig.mDevice, [&](VkCommandBuffer commands) {
            markers.mark(commands, "gpu.main", false);
            markers.markDraw(commands, 7, "compatibility/objects", 3, false);
            markers.markDraw(commands, 9, "compatibility/terrain", 1, true);
        });
        markers.readLost(rig.mDevice->queue());
        const std::vector<Diagnostics::RawBreadcrumb> records = lastRecords(markers);
        ASSERT_EQ(records.size(), 2u);
        EXPECT_EQ(std::string_view(records[1].mPass.data()), "bucket draw");

        std::vector<char> room(
            sizeof(Diagnostics::RawHeader) + Diagnostics::sBucketMarks * sizeof(Diagnostics::RawBucketMark));
        markers.copyDraws(room);
        Diagnostics::RawHeader header;
        std::memcpy(&header, room.data(), sizeof(header));
        ASSERT_EQ(header.mRecords, 2u);
        Diagnostics::RawBucketMark last;
        std::memcpy(&last, room.data() + sizeof(header) + sizeof(last), sizeof(last));
        EXPECT_EQ(last.mSequence, records[1].mSequence);
        EXPECT_EQ(last.mBucket, 9u);
        EXPECT_EQ(last.mCommands, 1u);
        EXPECT_EQ(last.mDynamic, 1u);
        EXPECT_EQ(std::string_view(last.mLabel.data()), "compatibility/terrain");
        EXPECT_FALSE(heardValidation(*rig.mInstance));
    }
}
