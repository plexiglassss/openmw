#ifndef OPENMW_COMPONENTS_VULKAN_DESCRIPTORS_H
#define OPENMW_COMPONENTS_VULKAN_DESCRIPTORS_H

#include "bindings.hpp"
#include "frame.hpp"

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

namespace Vulkan
{
    struct DescriptorCounts
    {
        std::uint32_t mUniformBuffers = 0;
        std::uint32_t mStorageBuffers = 0;
        /// Combined samplers: each is a sampler and a sampled image.
        std::uint32_t mSamplers = 0;
        /// Sampled images, combined samplers included.
        std::uint32_t mSampledImages = 0;
        std::uint32_t mStorageImages = 0;
    };

    /// What the frame's layouts hold besides the image array.
    struct LayoutNeeds
    {
        /// The busiest stage, per type.
        DescriptorCounts mStage;
        /// Totals across the pipeline layout.
        DescriptorCounts mLayout;
        std::uint32_t mStageResources = 0;
        std::uint32_t mSets = 0;
        std::uint32_t mPassDescriptors = 0;
    };

    LayoutNeeds layoutNeeds();

    /// The four sets and the pipeline layout.
    class Layouts
    {
    public:
        /// @param pushSets False takes the path without push descriptors.
        explicit Layouts(const Device& device, bool pushSets = true);

        ~Layouts();

        Layouts(const Layouts&) = delete;

        Layouts& operator=(const Layouts&) = delete;

        VkDescriptorSetLayout frame() const { return mFrame; }

        VkDescriptorSetLayout images() const { return mImages; }

        VkDescriptorSetLayout pass() const { return mPass; }

        VkDescriptorSetLayout levels() const { return mLevels; }

        VkPipelineLayout pipeline() const { return mPipeline; }

        /// True when set 2 takes push descriptors.
        bool pushed() const { return mPush != nullptr; }

        /// @note Only where the device offers it.
        void push(VkCommandBuffer commands, VkPipelineBindPoint point, std::uint32_t set, std::uint32_t count,
            const VkWriteDescriptorSet* writes) const;

        std::uint32_t pushConstants() const { return mPushConstants; }

        /// A ring set in place of a push, counted.
        VkDescriptorSet pooledSet(FrameRing& ring) const;

        /// Pushes set 2, or writes and binds a ring set.
        void bindPass(FrameRing& ring, VkCommandBuffer commands, VkPipelineBindPoint point,
            std::span<VkWriteDescriptorSet> writes) const;

        std::uint64_t pooledSets() const { return mPooledSets; }

        /// Descriptors per type one frame set holds.
        const std::vector<VkDescriptorPoolSize>& frameSizes() const { return mFrameSizes; }

        /// Descriptors per type one pass set holds.
        const std::vector<VkDescriptorPoolSize>& passSizes() const { return mPassSizes; }

        /// Descriptors per type one level set holds.
        const std::vector<VkDescriptorPoolSize>& levelSizes() const { return mLevelSizes; }

    private:
        const Device& mDevice;
        VkDescriptorSetLayout mFrame = VK_NULL_HANDLE;
        VkDescriptorSetLayout mImages = VK_NULL_HANDLE;
        VkDescriptorSetLayout mPass = VK_NULL_HANDLE;
        VkDescriptorSetLayout mLevels = VK_NULL_HANDLE;
        VkPipelineLayout mPipeline = VK_NULL_HANDLE;
        PFN_vkCmdPushDescriptorSet mPush = nullptr;
        std::uint32_t mPushConstants = 0;
        mutable std::uint64_t mPooledSets = 0;
        std::vector<VkDescriptorPoolSize> mFrameSizes;
        std::vector<VkDescriptorPoolSize> mPassSizes;
        std::vector<VkDescriptorPoolSize> mLevelSizes;
    };

    /// Adds count sets of one layout to pool sizes.
    void addPoolSizes(
        std::vector<VkDescriptorPoolSize>& pool, const std::vector<VkDescriptorPoolSize>& set, std::uint32_t count);

    /// A ring set holds a frame or a pass set.
    std::vector<VkDescriptorPoolSize> ringSetSizes(const Layouts& layouts);

    /// One write of count image descriptors.
    inline VkWriteDescriptorSet imageWrite(VkDescriptorSet set, std::uint32_t binding,
        const VkDescriptorImageInfo* images, std::uint32_t count = 1,
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
    {
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.dstBinding = binding;
        write.descriptorCount = count;
        write.descriptorType = type;
        write.pImageInfo = images;
        return write;
    }

    /// One write of a single buffer descriptor.
    inline VkWriteDescriptorSet bufferWrite(VkDescriptorSet set, std::uint32_t binding,
        const VkDescriptorBufferInfo* buffer, VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
    {
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.dstBinding = binding;
        write.descriptorCount = 1;
        write.descriptorType = type;
        write.pBufferInfo = buffer;
        return write;
    }

    /// The material image array, one slot each.
    class Set1
    {
    public:
        Set1(const Device& device, const Layouts& layouts, FrameRing& ring);

        ~Set1();

        Set1(const Set1&) = delete;

        Set1& operator=(const Set1&) = delete;

        VkDescriptorSet handle() const { return mSet; }

        std::uint32_t capacity() const { return mCapacity; }

        /// Slots taken, then the most taken; any thread reads these.
        std::uint32_t inUse() const { return mInUse.load(std::memory_order_relaxed); }
        std::uint32_t highWater() const { return mHighWater.load(std::memory_order_relaxed); }

        /// @note Throws when every slot is taken.
        std::uint32_t acquire();

        void write(std::uint32_t slot, VkImageView view, VkSampler sampler);

        /// @note The slot returns once its value retires.
        void release(std::uint32_t slot, std::uint64_t value);

        /// Flushes the writes of this frame.
        void update();

    private:
        struct Pending
        {
            std::uint32_t mSlot = 0;
            VkDescriptorImageInfo mInfo{};
        };

        struct Released
        {
            std::uint64_t mValue = 0;
            std::uint32_t mSlot = 0;
        };

        void reclaim();

        const Device& mDevice;
        FrameRing& mRing;
        VkDescriptorPool mPool = VK_NULL_HANDLE;
        VkDescriptorSet mSet = VK_NULL_HANDLE;
        std::vector<std::uint32_t> mFree;
        std::vector<Released> mReleased;
        std::vector<Pending> mPending;
        std::uint32_t mCapacity = 0;
        std::uint32_t mNext = 0;
        std::atomic<std::uint32_t> mInUse{ 0 };
        std::atomic<std::uint32_t> mHighWater{ 0 };
    };
}

#endif
