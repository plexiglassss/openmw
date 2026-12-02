#ifndef OPENMW_COMPONENTS_VULKAN_FRAME_H
#define OPENMW_COMPONENTS_VULKAN_FRAME_H

#include "device.hpp"

#include <components/diagnostics/scope.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Vulkan
{
    inline constexpr std::size_t sFramesInFlight = 2;

    struct StagingAllocation
    {
        VkBuffer mBuffer = VK_NULL_HANDLE;
        VkDeviceSize mOffset = 0;
        void* mMapped = nullptr;
    };

    /// One timed region of a frame.
    struct TimestampPair
    {
        std::string mName;
        std::int64_t mBegin = 0;
        std::int64_t mEnd = 0;
        /// True on the monotonic clock.
        bool mAligned = false;
    };

    /// Pipeline statistics and samples passed in one scope.
    struct ScopeCounters
    {
        std::string mName;
        std::uint64_t mVertices = 0;
        std::uint64_t mFragments = 0;
        std::uint64_t mSamples = 0;
    };

    struct FrameOptions
    {
        VkDeviceSize mStagingBytes = 64ull * 1024 * 1024;
        std::uint32_t mDescriptorSets = 16;
        /// Descriptors per type one set may take.
        std::vector<VkDescriptorPoolSize> mSetSizes{ { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4 },
            { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 27 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 } };
        /// Finite per-slot wait. CPU-rendered test fixtures may need more time.
        std::uint64_t mWaitNanoseconds = 5'000'000'000ull;
    };

    class FrameRing
    {
    public:
        FrameRing(Device& device, const FrameOptions& options);

        ~FrameRing();

        FrameRing(const FrameRing&) = delete;

        FrameRing& operator=(const FrameRing&) = delete;

        /// Waits for the slot, then opens recording.
        void begin(std::size_t index);

        std::uint64_t submit(
            std::span<const VkSemaphoreSubmitInfo> waits, std::span<const VkSemaphoreSubmitInfo> signals);

        VkCommandBuffer commands() const;

        bool recording() const { return mRecording; }

        VkDescriptorPool descriptors() const;

        /// A set from this frame; a full pool adds another.
        VkDescriptorSet allocateSet(VkDescriptorSetLayout layout);

        std::uint64_t submitted() const { return mSubmitted; }

        std::uint64_t completed() const;

        /// Waits for a submission; false once the device is lost.
        bool finish(std::uint64_t value);

        StagingAllocation allocate(VkDeviceSize bytes, VkDeviceSize alignment);

        void retire(std::function<void()> destroy, std::uint64_t value);

        /// Runs what the timeline passed, without waiting.
        void pollRetired();

        void waitAll();

        void beginTimestamp(std::string_view name);

        /// Begins once the earlier commands complete.
        void continueTimestamp(std::string_view name);

        void endTimestamp();

        /// Counts a named scope's work without timing it.
        void beginCount(std::string_view name);

        void endCount();

        void setTimestampSink(std::function<void(std::span<const TimestampPair>)> sink)
        {
            mTimestampSink = std::move(sink);
        }

        /// This frame counts work in scopes of these static names.
        void countScopes(std::span<const std::string_view> names) { mCounted.assign(names.begin(), names.end()); }

        void setCounterSink(std::function<void(std::span<const ScopeCounters>)> sink)
        {
            mCounterSink = std::move(sink);
        }

    private:
        /// Destroys whatever the constructor built.
        void release();

        VkDescriptorPool createDescriptors(std::size_t slot);

        /// A staging page past the ring, suballocated in order.
        struct Spill
        {
            VkBuffer mBuffer = VK_NULL_HANDLE;
            VmaAllocation mMemory = VK_NULL_HANDLE;
            void* mMapped = nullptr;
            VkDeviceSize mSize = 0;
            VkDeviceSize mUsed = 0;
        };

        struct Slot
        {
            VkCommandPool mPool = VK_NULL_HANDLE;
            VkCommandBuffer mCommands = VK_NULL_HANDLE;
            VkQueryPool mQueries = VK_NULL_HANDLE;
            /// The first pool, then those a full frame added.
            std::vector<VkDescriptorPool> mDescriptors;
            std::size_t mDescriptorPool = 0;
            VkBuffer mStaging = VK_NULL_HANDLE;
            VmaAllocation mStagingMemory = VK_NULL_HANDLE;
            void* mMapped = nullptr;
            VkDeviceSize mUsed = 0;
            std::uint64_t mValue = 0;
            std::vector<Spill> mSpill;
            std::vector<std::string> mNames;
            std::uint32_t mQueryCount = 0;
            VkQueryPool mStatistics = VK_NULL_HANDLE;
            VkQueryPool mSamples = VK_NULL_HANDLE;
            std::vector<std::string> mCountNames;
        };

        struct Retired
        {
            std::uint64_t mValue = 0;
            std::function<void()> mDestroy;
        };

        bool calibrate(std::int64_t& ticks, std::int64_t& nanoseconds) const;

        void openTimestamp(std::string_view name, VkPipelineStageFlags2 stage);

        /// The counter query a counted name opens, or none.
        std::optional<std::uint32_t> openCount(Slot& slot, std::string_view name);

        void closeCount(Slot& slot);

        void readTimestamps(Slot& slot);

        void readCounters(Slot& slot);

        void dropSpill(Slot& slot);

        /// Takes a spare page if one fits, else allocates.
        Spill takeSpill(VkDeviceSize bytes);

        Device& mDevice;
        const std::uint64_t mWaitNanoseconds;
        VkSemaphore mTimeline = VK_NULL_HANDLE;
        /// What every descriptor pool of a slot holds.
        std::vector<VkDescriptorPoolSize> mPoolSizes;
        std::uint32_t mPoolSets = 0;
        std::array<Slot, sFramesInFlight> mSlots;
        std::deque<Retired> mRetired;
        std::vector<std::uint32_t> mOpen;
        /// The open scope's counter query, or none.
        std::vector<std::optional<std::uint32_t>> mOpenCounts;
        std::vector<std::string_view> mCounted;
        std::function<void(std::span<const TimestampPair>)> mTimestampSink;
        std::function<void(std::span<const ScopeCounters>)> mCounterSink;
        PFN_vkGetCalibratedTimestampsKHR mCalibrate = nullptr;
        VkDeviceSize mStagingBytes = 0;
        /// Ring-sized spill pages a finished frame returned.
        std::vector<Spill> mSpare;
        VkDeviceSize mSpareLimit = 0;
        std::uint64_t mSubmitted = 0;
        std::size_t mSlot = 0;
        /// The driver reports a signalled timeline late.
        bool mPollTimeline = false;
        bool mMonotonic = false;
        bool mRecording = false;
    };
}

#endif
