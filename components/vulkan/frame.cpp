#include "frame.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/misc/thread.hpp>

#include "breadcrumbs.hpp"
#include "buffers.hpp"
#include "commands.hpp"

namespace Vulkan
{
    namespace
    {
        constexpr std::uint32_t sTimestampPairs = 64;

        constexpr std::uint32_t sCountedScopes = 8;

        VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment)
        {
            if (alignment < 2)
                return value;
            return (value + alignment - 1) / alignment * alignment;
        }

        // Only this domain shares the engine's clock.
        bool hasMonotonic(const Device& device)
        {
            // The loader aborts on a name the driver lacks.
            const std::vector<std::string>& enabled = device.enabledExtensions();
            const bool khr = std::find(enabled.begin(), enabled.end(), VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
                != enabled.end();
            const auto getDomains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
                vkGetInstanceProcAddr(device.instance().handle(),
                    khr ? "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR"
                        : "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
            if (getDomains == nullptr)
                return false;
            std::vector<VkTimeDomainKHR> domains;
            VkResult result = VK_INCOMPLETE;
            while (result == VK_INCOMPLETE)
            {
                std::uint32_t count = 0;
                if (getDomains(device.physical(), &count, nullptr) != VK_SUCCESS)
                    return false;
                domains.resize(count);
                result = getDomains(device.physical(), &count, domains.data());
                domains.resize(count);
            }
            if (result != VK_SUCCESS)
                return false;
            return std::find(domains.begin(), domains.end(), VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) != domains.end();
        }

        void makeStaging(const Device& device, VkDeviceSize bytes, VkBuffer& buffer, VmaAllocation& memory,
            void** mapped, std::string_view name)
        {
            BufferHandle created;
            const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Allocation, name, bytes);
            requireBuffer(device,
                { .mBytes = bytes, .mUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .mHost = HostAccess::Write }, name,
                created);
            buffer = created.mBuffer;
            memory = created.mMemory;
            *mapped = created.mMapped;
        }

        // Some drivers report a signalled timeline late.
        bool timelineReadLags(Device& device)
        {
            VkSemaphoreTypeCreateInfo typeInfo{};
            typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo semaphoreInfo{};
            semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            semaphoreInfo.pNext = &typeInfo;
            VkSemaphore probe = VK_NULL_HANDLE;
            check(vkCreateSemaphore(device.handle(), &semaphoreInfo, nullptr, &probe), "vkCreateSemaphore");
            std::uint64_t value = 0;
            VkCommandPool pool = VK_NULL_HANDLE;
            try
            {
                VkCommandPoolCreateInfo poolInfo{};
                poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
                poolInfo.queueFamilyIndex = device.queueFamily();
                check(vkCreateCommandPool(device.handle(), &poolInfo, nullptr, &pool), "vkCreateCommandPool");
                VkCommandBufferAllocateInfo commandInfo{};
                commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                commandInfo.commandPool = pool;
                commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                commandInfo.commandBufferCount = 1;
                VkCommandBuffer commands = VK_NULL_HANDLE;
                check(vkAllocateCommandBuffers(device.handle(), &commandInfo, &commands), "vkAllocateCommandBuffers");
                VkCommandBufferBeginInfo begin{};
                begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                check(vkBeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer");
                check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");
                VkCommandBufferSubmitInfo commandSubmit{};
                commandSubmit.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
                commandSubmit.commandBuffer = commands;
                VkSemaphoreSubmitInfo signal{};
                signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
                signal.semaphore = probe;
                signal.value = 1;
                signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                VkSubmitInfo2 submit{};
                submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
                submit.commandBufferInfoCount = 1;
                submit.pCommandBufferInfos = &commandSubmit;
                submit.signalSemaphoreInfoCount = 1;
                submit.pSignalSemaphoreInfos = &signal;
                check(device.commands().submit(device.queue(), submit, VK_NULL_HANDLE), "vkQueueSubmit2");
                check(vkDeviceWaitIdle(device.handle()), "vkDeviceWaitIdle");
                check(vkGetSemaphoreCounterValue(device.handle(), probe, &value), "vkGetSemaphoreCounterValue");
            }
            catch (...)
            {
                vkDestroyCommandPool(device.handle(), pool, nullptr);
                vkDestroySemaphore(device.handle(), probe, nullptr);
                throw;
            }
            vkDestroyCommandPool(device.handle(), pool, nullptr);
            vkDestroySemaphore(device.handle(), probe, nullptr);
            return value < 1;
        }
    }

    FrameRing::FrameRing(Device& device, const FrameOptions& options)
        : mDevice(device)
        , mWaitNanoseconds(options.mWaitNanoseconds)
        , mStagingBytes(options.mStagingBytes)
        , mSpareLimit(std::min<VkDeviceSize>(8 * options.mStagingBytes, Misc::getPhysicalMemoryBytes() / 32))
    {
        if (mWaitNanoseconds == 0 || mWaitNanoseconds == UINT64_MAX)
            throw std::invalid_argument("Frame wait must have a positive, finite deadline");
        // No destructor runs for a failed constructor.
        try
        {
            VkSemaphoreTypeCreateInfo typeInfo{};
            typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo semaphoreInfo{};
            semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            semaphoreInfo.pNext = &typeInfo;
            check(vkCreateSemaphore(device.handle(), &semaphoreInfo, nullptr, &mTimeline), "vkCreateSemaphore");
            device.setName(objectHandle(mTimeline), VK_OBJECT_TYPE_SEMAPHORE, "frame timeline");
            mPollTimeline = timelineReadLags(device);
            if (mPollTimeline)
                Log(Debug::Info) << "Polling the frame timeline: this driver reports it late";

            mPoolSizes = options.mSetSizes;
            for (VkDescriptorPoolSize& size : mPoolSizes)
                size.descriptorCount *= options.mDescriptorSets;
            mPoolSets = options.mDescriptorSets;

            for (std::size_t index = 0; index < mSlots.size(); ++index)
            {
                Slot& slot = mSlots[index];

                VkCommandPoolCreateInfo poolInfo{};
                poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
                poolInfo.queueFamilyIndex = device.queueFamily();
                check(vkCreateCommandPool(device.handle(), &poolInfo, nullptr, &slot.mPool), "vkCreateCommandPool");
                device.setName(
                    objectHandle(slot.mPool), VK_OBJECT_TYPE_COMMAND_POOL, std::format("frame pool {}", index));

                VkCommandBufferAllocateInfo commandInfo{};
                commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                commandInfo.commandPool = slot.mPool;
                commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                commandInfo.commandBufferCount = 1;
                check(vkAllocateCommandBuffers(device.handle(), &commandInfo, &slot.mCommands),
                    "vkAllocateCommandBuffers");
                device.setName(objectHandle(slot.mCommands), VK_OBJECT_TYPE_COMMAND_BUFFER,
                    std::format("frame commands {}", index));

                slot.mDescriptors.push_back(createDescriptors(index));

                if (device.caps().mTimestamps)
                {
                    VkQueryPoolCreateInfo queryInfo{};
                    queryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
                    queryInfo.queryCount = sTimestampPairs * 2;
                    check(vkCreateQueryPool(device.handle(), &queryInfo, nullptr, &slot.mQueries), "vkCreateQueryPool");
                    device.setName(
                        objectHandle(slot.mQueries), VK_OBJECT_TYPE_QUERY_POOL, std::format("frame queries {}", index));
                }
                if (device.caps().mTimestamps && device.caps().mPipelineStatistics)
                {
                    VkQueryPoolCreateInfo queryInfo{};
                    queryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                    queryInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
                    queryInfo.queryCount = sCountedScopes;
                    queryInfo.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT
                        | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
                    check(vkCreateQueryPool(device.handle(), &queryInfo, nullptr, &slot.mStatistics),
                        "vkCreateQueryPool");
                    queryInfo.queryType = VK_QUERY_TYPE_OCCLUSION;
                    queryInfo.pipelineStatistics = 0;
                    check(vkCreateQueryPool(device.handle(), &queryInfo, nullptr, &slot.mSamples), "vkCreateQueryPool");
                }

                makeStaging(device, mStagingBytes, slot.mStaging, slot.mStagingMemory, &slot.mMapped,
                    std::format("frame staging {}", index));
            }

            if (device.caps().mCalibratedTimestamps)
            {
                mCalibrate = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
                    vkGetDeviceProcAddr(device.handle(), "vkGetCalibratedTimestampsKHR"));
                if (mCalibrate == nullptr)
                    mCalibrate = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
                        vkGetDeviceProcAddr(device.handle(), "vkGetCalibratedTimestampsEXT"));
                mMonotonic = mCalibrate != nullptr && hasMonotonic(device);
            }
        }
        catch (...)
        {
            release();
            throw;
        }
    }

    bool FrameRing::calibrate(std::int64_t& ticks, std::int64_t& nanoseconds) const
    {
        if (!mMonotonic)
            return false;
        std::array<VkCalibratedTimestampInfoKHR, 2> infos{};
        infos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
        infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
        infos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
        infos[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
        std::array<std::uint64_t, 2> values{};
        std::array<std::uint64_t, 2> deviations{};
        if (mCalibrate(mDevice.handle(), 2, infos.data(), values.data(), deviations.data()) != VK_SUCCESS)
            return false;
        ticks = static_cast<std::int64_t>(values[0]);
        nanoseconds = static_cast<std::int64_t>(values[1]);
        return true;
    }

    FrameRing::~FrameRing()
    {
        waitAll();
        release();
    }

    void FrameRing::release()
    {
        mSpareLimit = 0;
        for (const Spill& page : mSpare)
            vmaDestroyBuffer(mDevice.allocator(), page.mBuffer, page.mMemory);
        mSpare.clear();
        for (Slot& slot : mSlots)
        {
            dropSpill(slot);
            if (slot.mStaging != VK_NULL_HANDLE)
                vmaDestroyBuffer(mDevice.allocator(), slot.mStaging, slot.mStagingMemory);
            if (slot.mQueries != VK_NULL_HANDLE)
                vkDestroyQueryPool(mDevice.handle(), slot.mQueries, nullptr);
            if (slot.mStatistics != VK_NULL_HANDLE)
                vkDestroyQueryPool(mDevice.handle(), slot.mStatistics, nullptr);
            if (slot.mSamples != VK_NULL_HANDLE)
                vkDestroyQueryPool(mDevice.handle(), slot.mSamples, nullptr);
            for (const VkDescriptorPool pool : slot.mDescriptors)
                vkDestroyDescriptorPool(mDevice.handle(), pool, nullptr);
            if (slot.mPool != VK_NULL_HANDLE)
                vkDestroyCommandPool(mDevice.handle(), slot.mPool, nullptr);
        }
        if (mTimeline != VK_NULL_HANDLE)
            vkDestroySemaphore(mDevice.handle(), mTimeline, nullptr);
    }

    void FrameRing::begin(std::size_t index)
    {
        CLOCKWORK_SCOPE("device/frame/begin");
        mSlot = index % mSlots.size();
        Slot& slot = mSlots[mSlot];

        if (slot.mValue > 0 && completed() < slot.mValue && !finish(slot.mValue))
            throw std::runtime_error("Vulkan device lost");

        readTimestamps(slot);
        readCounters(slot);
        dropSpill(slot);
        pollRetired();

        slot.mUsed = 0;
        slot.mQueryCount = 0;
        slot.mNames.clear();
        slot.mCountNames.clear();
        mOpen.clear();
        mOpenCounts.clear();
        mCounted.clear();
        check(vkResetCommandPool(mDevice.handle(), slot.mPool, 0), "vkResetCommandPool");
        for (const VkDescriptorPool pool : slot.mDescriptors)
            check(vkResetDescriptorPool(mDevice.handle(), pool, 0), "vkResetDescriptorPool");
        slot.mDescriptorPool = 0;

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(slot.mCommands, &beginInfo), "vkBeginCommandBuffer");
        if (slot.mQueries != VK_NULL_HANDLE)
            vkCmdResetQueryPool(slot.mCommands, slot.mQueries, 0, sTimestampPairs * 2);
        if (slot.mStatistics != VK_NULL_HANDLE)
        {
            vkCmdResetQueryPool(slot.mCommands, slot.mStatistics, 0, sCountedScopes);
            vkCmdResetQueryPool(slot.mCommands, slot.mSamples, 0, sCountedScopes);
        }
        mRecording = true;
    }

    VkCommandBuffer FrameRing::commands() const
    {
        return mSlots[mSlot].mCommands;
    }

    VkDescriptorPool FrameRing::descriptors() const
    {
        return mSlots[mSlot].mDescriptors.front();
    }

    VkDescriptorPool FrameRing::createDescriptors(std::size_t slot)
    {
        VkDescriptorPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        info.maxSets = mPoolSets;
        info.poolSizeCount = static_cast<std::uint32_t>(mPoolSizes.size());
        info.pPoolSizes = mPoolSizes.data();
        VkDescriptorPool pool = VK_NULL_HANDLE;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Descriptors, "frame pool", slot);
        check(vkCreateDescriptorPool(mDevice.handle(), &info, nullptr, &pool), "vkCreateDescriptorPool");
        mDevice.setName(objectHandle(pool), VK_OBJECT_TYPE_DESCRIPTOR_POOL,
            std::format("frame descriptors {}.{}", slot, mSlots[slot].mDescriptors.size()));
        return pool;
    }

    VkDescriptorSet FrameRing::allocateSet(VkDescriptorSetLayout layout)
    {
        Slot& slot = mSlots[mSlot];
        VkDescriptorSetAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        bool created = false;
        while (true)
        {
            info.descriptorPool = slot.mDescriptors[slot.mDescriptorPool];
            VkDescriptorSet set = VK_NULL_HANDLE;
            const VkResult result = vkAllocateDescriptorSets(mDevice.handle(), &info, &set);
            if (result == VK_SUCCESS)
                return set;
            // A set no empty pool holds must not loop.
            if ((result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) || created)
                check(result, "vkAllocateDescriptorSets");
            if (++slot.mDescriptorPool == slot.mDescriptors.size())
            {
                slot.mDescriptors.push_back(createDescriptors(mSlot));
                created = true;
            }
        }
    }

    std::uint64_t FrameRing::completed() const
    {
        std::uint64_t value = 0;
        mDevice.checkLost(
            vkGetSemaphoreCounterValue(mDevice.handle(), mTimeline, &value), "vkGetSemaphoreCounterValue");
        if (mPollTimeline && value < mSubmitted)
        {
            // A zero-timeout wait brings a late read up to date.
            VkSemaphoreWaitInfo waitInfo{};
            waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
            waitInfo.semaphoreCount = 1;
            waitInfo.pSemaphores = &mTimeline;
            waitInfo.pValues = &mSubmitted;
            if (mDevice.checkLost(vkWaitSemaphores(mDevice.handle(), &waitInfo, 0), "vkWaitSemaphores"))
                return value;
            mDevice.checkLost(
                vkGetSemaphoreCounterValue(mDevice.handle(), mTimeline, &value), "vkGetSemaphoreCounterValue");
        }
        return value;
    }

    bool FrameRing::finish(std::uint64_t value)
    {
        VkSemaphoreWaitInfo waitInfo{};
        waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        waitInfo.semaphoreCount = 1;
        waitInfo.pSemaphores = &mTimeline;
        waitInfo.pValues = &value;
        // Open until checked, so a loss names the wait.
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Wait, "frame finish", value);
        const VkResult result = vkWaitSemaphores(mDevice.handle(), &waitInfo, mWaitNanoseconds);
        if (mDevice.checkLost(result, "vkWaitSemaphores"))
            return false;
        const std::uint64_t reached = completed();
        if (result == VK_SUCCESS && reached >= value)
            return true;
        // A timeline short of its value is a hang.
        mDevice.reportLost(std::format("vkWaitSemaphores returned {} at {} of {}", resultName(result), reached, value));
        return false;
    }

    std::uint64_t FrameRing::submit(
        std::span<const VkSemaphoreSubmitInfo> waits, std::span<const VkSemaphoreSubmitInfo> signals)
    {
        CLOCKWORK_SCOPE("device/frame/submit");
        Slot& slot = mSlots[mSlot];
        // An unclosed pair would never become available.
        while (!mOpen.empty())
            endTimestamp();
        // Readbacks reach the host after the wait.
        mDevice.commands().barrier(slot.mCommands,
            memoryBarrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT));
        check(vkEndCommandBuffer(slot.mCommands), "vkEndCommandBuffer");
        mRecording = false;

        const std::uint64_t value = ++mSubmitted;
        std::vector<VkSemaphoreSubmitInfo> allSignals(signals.begin(), signals.end());
        VkSemaphoreSubmitInfo timeline{};
        timeline.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        timeline.semaphore = mTimeline;
        timeline.value = value;
        timeline.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        allSignals.push_back(timeline);

        VkCommandBufferSubmitInfo commandInfo{};
        commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        commandInfo.commandBuffer = slot.mCommands;

        VkSubmitInfo2 submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submitInfo.waitSemaphoreInfoCount = static_cast<std::uint32_t>(waits.size());
        submitInfo.pWaitSemaphoreInfos = waits.data();
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &commandInfo;
        submitInfo.signalSemaphoreInfoCount = static_cast<std::uint32_t>(allSignals.size());
        submitInfo.pSignalSemaphoreInfos = allSignals.data();

        // Open until checked, so a loss names the submit.
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Submit, "frame", value, mSlot);
        const VkResult result = mDevice.commands().submit(mDevice.queue(), submitInfo, VK_NULL_HANDLE);
        if (!mDevice.checkLost(result, "vkQueueSubmit2"))
            check(result, "vkQueueSubmit2");
        slot.mValue = value;
        return value;
    }

    StagingAllocation FrameRing::allocate(VkDeviceSize bytes, VkDeviceSize alignment)
    {
        Slot& slot = mSlots[mSlot];
        const VkDeviceSize offset = alignUp(slot.mUsed, alignment);
        if (offset + bytes <= mStagingBytes)
        {
            slot.mUsed = offset + bytes;
            return StagingAllocation{ slot.mStaging, offset, static_cast<std::byte*>(slot.mMapped) + offset };
        }

        if (!slot.mSpill.empty())
        {
            Spill& page = slot.mSpill.back();
            const VkDeviceSize pageOffset = alignUp(page.mUsed, alignment);
            if (pageOffset + bytes <= page.mSize)
            {
                page.mUsed = pageOffset + bytes;
                return StagingAllocation{ page.mBuffer, pageOffset,
                    static_cast<std::byte*>(page.mMapped) + pageOffset };
            }
        }
        Spill page = takeSpill(bytes);
        page.mUsed = bytes;
        slot.mSpill.push_back(page);
        return StagingAllocation{ page.mBuffer, 0, page.mMapped };
    }

    FrameRing::Spill FrameRing::takeSpill(VkDeviceSize bytes)
    {
        if (bytes <= mStagingBytes && !mSpare.empty())
        {
            const Spill page = mSpare.back();
            mSpare.pop_back();
            return page;
        }
        Spill page;
        page.mSize = std::max(bytes, mStagingBytes);
        makeStaging(mDevice, page.mSize, page.mBuffer, page.mMemory, &page.mMapped, "frame staging spill");
        return page;
    }

    void FrameRing::retire(std::function<void()> destroy, std::uint64_t value)
    {
        mRetired.push_back(Retired{ value, std::move(destroy) });
    }

    void FrameRing::pollRetired()
    {
        CLOCKWORK_SCOPE("device/frame/poll");
        const std::uint64_t reached = completed();
        while (!mRetired.empty() && mRetired.front().mValue <= reached)
        {
            mRetired.front().mDestroy();
            mRetired.pop_front();
        }
    }

    void FrameRing::waitAll()
    {
        mDevice.waitIdle();
        while (!mRetired.empty())
        {
            mRetired.front().mDestroy();
            mRetired.pop_front();
        }
    }

    void FrameRing::beginTimestamp(std::string_view name)
    {
        openTimestamp(name, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    }

    void FrameRing::continueTimestamp(std::string_view name)
    {
        openTimestamp(name, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    }

    void FrameRing::openTimestamp(std::string_view name, VkPipelineStageFlags2 stage)
    {
        Slot& slot = mSlots[mSlot];
        if (slot.mQueries == VK_NULL_HANDLE || slot.mQueryCount >= sTimestampPairs || !mRecording)
            return;
        const std::uint32_t pair = slot.mQueryCount++;
        slot.mNames.emplace_back(name);
        mOpen.push_back(pair);
        mDevice.label(slot.mCommands, name);
        if (Breadcrumbs* const breadcrumbs = mDevice.breadcrumbs())
            breadcrumbs->mark(slot.mCommands, name, false);
        mDevice.commands().writeTimestamp(slot.mCommands, stage, slot.mQueries, pair * 2);
        mOpenCounts.push_back(openCount(slot, name));
    }

    std::optional<std::uint32_t> FrameRing::openCount(Slot& slot, std::string_view name)
    {
        // One query of a type may be active at once.
        const bool counting
            = std::any_of(mOpenCounts.begin(), mOpenCounts.end(), [](const auto& open) { return open.has_value(); });
        if (slot.mStatistics == VK_NULL_HANDLE || counting || slot.mCountNames.size() >= sCountedScopes
            || std::find(mCounted.begin(), mCounted.end(), name) == mCounted.end())
            return std::nullopt;
        const auto counted = static_cast<std::uint32_t>(slot.mCountNames.size());
        slot.mCountNames.emplace_back(name);
        const VkQueryControlFlags precise = mDevice.caps().mOcclusionPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
        vkCmdBeginQuery(slot.mCommands, slot.mStatistics, counted, 0);
        vkCmdBeginQuery(slot.mCommands, slot.mSamples, counted, precise);
        return counted;
    }

    void FrameRing::closeCount(Slot& slot)
    {
        if (mOpenCounts.empty())
            return;
        if (const std::optional<std::uint32_t> counted = mOpenCounts.back())
        {
            vkCmdEndQuery(slot.mCommands, slot.mSamples, *counted);
            vkCmdEndQuery(slot.mCommands, slot.mStatistics, *counted);
        }
        mOpenCounts.pop_back();
    }

    void FrameRing::beginCount(std::string_view name)
    {
        if (!mRecording)
            return;
        mOpenCounts.push_back(openCount(mSlots[mSlot], name));
    }

    void FrameRing::endCount()
    {
        if (!mRecording)
            return;
        closeCount(mSlots[mSlot]);
    }

    void FrameRing::endTimestamp()
    {
        Slot& slot = mSlots[mSlot];
        if (mOpen.empty() || !mRecording)
            return;
        const std::uint32_t pair = mOpen.back();
        mOpen.pop_back();
        closeCount(slot);
        mDevice.commands().writeTimestamp(
            slot.mCommands, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, slot.mQueries, pair * 2 + 1);
        if (Breadcrumbs* const breadcrumbs = mDevice.breadcrumbs())
            breadcrumbs->mark(slot.mCommands, slot.mNames[pair], true);
        mDevice.endLabel(slot.mCommands);
    }

    void FrameRing::readTimestamps(Slot& slot)
    {
        if (slot.mQueryCount == 0 || !mTimestampSink)
            return;

        std::vector<std::uint64_t> values(static_cast<std::size_t>(slot.mQueryCount) * 2);
        const VkResult result = vkGetQueryPoolResults(mDevice.handle(), slot.mQueries, 0, slot.mQueryCount * 2,
            values.size() * sizeof(std::uint64_t), values.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (result != VK_SUCCESS)
            return;

        std::int64_t deviceOrigin = 0;
        std::int64_t hostOrigin = 0;
        const bool aligned = calibrate(deviceOrigin, hostOrigin);
        const double period = mDevice.caps().mTimestampPeriod;
        const auto toNanoseconds = [&](std::uint64_t ticks) {
            const double offset = (static_cast<double>(ticks) - static_cast<double>(deviceOrigin)) * period;
            return hostOrigin + static_cast<std::int64_t>(offset);
        };

        std::vector<TimestampPair> pairs;
        pairs.reserve(slot.mQueryCount);
        for (std::uint32_t pair = 0; pair < slot.mQueryCount; ++pair)
            pairs.push_back(TimestampPair{ slot.mNames[pair], toNanoseconds(values[std::size_t{ pair } * 2]),
                toNanoseconds(values[std::size_t{ pair } * 2 + 1]), aligned });
        mTimestampSink(pairs);
    }

    void FrameRing::readCounters(Slot& slot)
    {
        const auto count = static_cast<std::uint32_t>(slot.mCountNames.size());
        if (count == 0 || !mCounterSink)
            return;
        std::vector<std::uint64_t> statistics(std::size_t{ count } * 2);
        std::vector<std::uint64_t> samples(count);
        if (vkGetQueryPoolResults(mDevice.handle(), slot.mStatistics, 0, count,
                statistics.size() * sizeof(std::uint64_t), statistics.data(), 2 * sizeof(std::uint64_t),
                VK_QUERY_RESULT_64_BIT)
                != VK_SUCCESS
            || vkGetQueryPoolResults(mDevice.handle(), slot.mSamples, 0, count, samples.size() * sizeof(std::uint64_t),
                   samples.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT)
                != VK_SUCCESS)
            return;
        std::vector<ScopeCounters> counters;
        counters.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index)
            counters.push_back(ScopeCounters{ slot.mCountNames[index], statistics[std::size_t{ index } * 2],
                statistics[std::size_t{ index } * 2 + 1], samples[index] });
        mCounterSink(counters);
    }

    void FrameRing::dropSpill(Slot& slot)
    {
        // Reused pages skip the allocation and the first-touch faults.
        for (Spill& page : slot.mSpill)
        {
            page.mUsed = 0;
            if (page.mSize == mStagingBytes && (mSpare.size() + 1) * page.mSize <= mSpareLimit)
                mSpare.push_back(page);
            else
                vmaDestroyBuffer(mDevice.allocator(), page.mBuffer, page.mMemory);
        }
        slot.mSpill.clear();
    }
}
