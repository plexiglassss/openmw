#include "descriptors.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <stdexcept>

#include <components/diagnostics/inflight.hpp>

namespace Vulkan
{
    namespace
    {
        constexpr VkShaderStageFlags sFrameStages
            = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutBinding makeBinding(
            std::uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages)
        {
            VkDescriptorSetLayoutBinding result{};
            result.binding = binding;
            result.descriptorType = type;
            result.descriptorCount = 1;
            result.stageFlags = stages;
            return result;
        }

        std::vector<VkDescriptorPoolSize> countTypes(const std::vector<VkDescriptorSetLayoutBinding>& bindings)
        {
            std::vector<VkDescriptorPoolSize> result;
            for (const VkDescriptorSetLayoutBinding& binding : bindings)
                addPoolSizes(result, { { binding.descriptorType, binding.descriptorCount } }, 1);
            return result;
        }

        std::vector<VkDescriptorSetLayoutBinding> frameBindings()
        {
            std::vector<VkDescriptorSetLayoutBinding> bindings{
                makeBinding(Bindings::sView, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sFrameStages),
                makeBinding(Bindings::sScene, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sFrameStages),
            };
            for (std::uint32_t binding = Bindings::sFirstStorage; binding <= Bindings::sLastStorage; ++binding)
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sFrameStages));
            bindings.push_back(makeBinding(Bindings::sShadow, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sFrameStages));
            for (const std::uint32_t binding :
                { Bindings::sLocalAtlas, Bindings::sLocalDepth, Bindings::sWorldAtlas, Bindings::sWorldFine,
                    Bindings::sWorldRoom, Bindings::sWorldFineRoom, Bindings::sBounce, Bindings::sWorldSoft })
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages));
            for (const std::uint32_t binding :
                { Bindings::sLightMasks, Bindings::sSlotGrid, Bindings::sCapsuleGrid, Bindings::sClusterBounds,
                    Bindings::sVoxelOccupancy, Bindings::sVoxelLight, Bindings::sGiAlbedo, Bindings::sActorBounce })
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sFrameStages));
            for (const std::uint32_t binding : { Bindings::sBoundWork, Bindings::sBouncePoints })
                bindings.push_back(
                    makeBinding(binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_SHADER_STAGE_COMPUTE_BIT));
            for (const std::uint32_t binding : { Bindings::sCascadeDepth, Bindings::sCascadeBlockers })
            {
                VkDescriptorSetLayoutBinding cascades
                    = makeBinding(binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages);
                cascades.descriptorCount = Bindings::sShadowCascades;
                bindings.push_back(cascades);
            }
            for (const std::uint32_t binding : { Bindings::sHorizonAngles, Bindings::sHorizonFades,
                     Bindings::sHorizonReaches, Bindings::sHorizonGround, Bindings::sFogLightVolume,
                     Bindings::sLayerLight, Bindings::sSlotShares, Bindings::sSlotExtra })
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages));
            VkDescriptorSetLayoutBinding far
                = makeBinding(Bindings::sFarShadow, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages);
            far.descriptorCount = Bindings::sFarMaps;
            bindings.push_back(far);
            bindings.push_back(makeBinding(
                Bindings::sWorldBounds, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_COMPUTE_BIT));
            bindings.push_back(makeBinding(
                Bindings::sFogNoise, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_COMPUTE_BIT));
            bindings.push_back(
                makeBinding(Bindings::sCloudCover, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages));
            return bindings;
        }

        std::vector<VkDescriptorSetLayoutBinding> passBindings()
        {
            std::vector<VkDescriptorSetLayoutBinding> bindings;
            for (std::uint32_t binding = 0; binding <= Bindings::sLastPassInput; ++binding)
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages));
            for (std::uint32_t binding = Bindings::sFirstBlock; binding <= Bindings::sLastBlock; ++binding)
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sFrameStages));
            for (std::uint32_t binding = Bindings::sFirstShadowMap; binding <= Bindings::sLastPassSlot; ++binding)
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sFrameStages));
            return bindings;
        }

        std::vector<VkDescriptorSetLayoutBinding> levelBindings()
        {
            std::vector<VkDescriptorSetLayoutBinding> bindings{
                makeBinding(Bindings::sHizRead, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_SHADER_STAGE_COMPUTE_BIT),
                makeBinding(Bindings::sHizWrite, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_SHADER_STAGE_COMPUTE_BIT),
            };
            for (VkDescriptorSetLayoutBinding& binding : bindings)
                binding.descriptorCount = Bindings::sHizLevels;
            for (const std::uint32_t binding :
                { Bindings::sAmbientRaw, Bindings::sAmbientBlur, Bindings::sFogScatter, Bindings::sFogVolume,
                    Bindings::sFogLight, Bindings::sFogSpread, Bindings::sWorldRoomWrite, Bindings::sWorldFineRoomWrite,
                    Bindings::sBounceWrite, Bindings::sWorldSoftWrite, Bindings::sWorldSoftBlurWrite,
                    Bindings::sBounceRays, Bindings::sBounceSwap, Bindings::sLayerLightWrite,
                    Bindings::sSlotSharesWrite, Bindings::sSlotExtraWrite, Bindings::sWorldBoundsWrite })
                bindings.push_back(makeBinding(binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_SHADER_STAGE_COMPUTE_BIT));
            return bindings;
        }

        void countBinding(DescriptorCounts& counts, const VkDescriptorSetLayoutBinding& binding)
        {
            switch (binding.descriptorType)
            {
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                    counts.mUniformBuffers += binding.descriptorCount;
                    break;
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                    counts.mStorageBuffers += binding.descriptorCount;
                    break;
                case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                    counts.mSamplers += binding.descriptorCount;
                    counts.mSampledImages += binding.descriptorCount;
                    break;
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                    counts.mSampledImages += binding.descriptorCount;
                    break;
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                    counts.mStorageImages += binding.descriptorCount;
                    break;
                default:
                    throw std::logic_error("A frame layout holds an uncounted descriptor type");
            }
        }
    }

    LayoutNeeds layoutNeeds()
    {
        constexpr std::array stages{ VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
            VK_SHADER_STAGE_COMPUTE_BIT };
        std::array<DescriptorCounts, stages.size()> perStage{};
        LayoutNeeds needs;
        // The three sets below plus the image set.
        needs.mSets = 4;
        for (const auto& set : { frameBindings(), passBindings(), levelBindings() })
            for (const VkDescriptorSetLayoutBinding& binding : set)
            {
                countBinding(needs.mLayout, binding);
                for (std::size_t stage = 0; stage < stages.size(); ++stage)
                    if ((binding.stageFlags & stages[stage]) != 0)
                        countBinding(perStage[stage], binding);
            }
        for (const DescriptorCounts& counts : perStage)
        {
            needs.mStage.mUniformBuffers = std::max(needs.mStage.mUniformBuffers, counts.mUniformBuffers);
            needs.mStage.mStorageBuffers = std::max(needs.mStage.mStorageBuffers, counts.mStorageBuffers);
            needs.mStage.mSamplers = std::max(needs.mStage.mSamplers, counts.mSamplers);
            needs.mStage.mSampledImages = std::max(needs.mStage.mSampledImages, counts.mSampledImages);
            needs.mStage.mStorageImages = std::max(needs.mStage.mStorageImages, counts.mStorageImages);
            needs.mStageResources = std::max(needs.mStageResources,
                counts.mUniformBuffers + counts.mStorageBuffers + counts.mSampledImages + counts.mStorageImages);
        }
        needs.mPassDescriptors = static_cast<std::uint32_t>(passBindings().size());
        return needs;
    }

    void addPoolSizes(
        std::vector<VkDescriptorPoolSize>& pool, const std::vector<VkDescriptorPoolSize>& set, std::uint32_t count)
    {
        for (const VkDescriptorPoolSize& size : set)
        {
            const auto found = std::find_if(
                pool.begin(), pool.end(), [&](const VkDescriptorPoolSize& entry) { return entry.type == size.type; });
            if (found != pool.end())
                found->descriptorCount += size.descriptorCount * count;
            else
                pool.push_back({ size.type, size.descriptorCount * count });
        }
    }

    std::vector<VkDescriptorPoolSize> ringSetSizes(const Layouts& layouts)
    {
        std::vector<VkDescriptorPoolSize> result;
        addPoolSizes(result, layouts.frameSizes(), 1);
        addPoolSizes(result, layouts.passSizes(), 1);
        return result;
    }

    Layouts::Layouts(const Device& device, bool pushSets)
        : mDevice(device)
        , mPushConstants(device.caps().mPushConstants)
    {
        if (pushSets && device.caps().mPushDescriptor)
            mPush = reinterpret_cast<PFN_vkCmdPushDescriptorSet>(
                vkGetDeviceProcAddr(device.handle(), "vkCmdPushDescriptorSet"));

        const std::vector<VkDescriptorSetLayoutBinding> frameBindings = Vulkan::frameBindings();

        VkDescriptorSetLayoutCreateInfo frameInfo{};
        frameInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        frameInfo.bindingCount = static_cast<std::uint32_t>(frameBindings.size());
        frameInfo.pBindings = frameBindings.data();
        check(
            vkCreateDescriptorSetLayout(device.handle(), &frameInfo, nullptr, &mFrame), "vkCreateDescriptorSetLayout");
        mFrameSizes = countTypes(frameBindings);
        device.setName(objectHandle(mFrame), VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, "frame set layout");

        VkDescriptorSetLayoutBinding imageBinding = makeBinding(
            Bindings::sImageArray, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT);
        imageBinding.descriptorCount = device.caps().mSet1Capacity;
        constexpr VkDescriptorBindingFlags imageFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
            | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT
            | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo imageFlagsInfo{};
        imageFlagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
        imageFlagsInfo.bindingCount = 1;
        imageFlagsInfo.pBindingFlags = &imageFlags;

        VkDescriptorSetLayoutCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        imageInfo.pNext = &imageFlagsInfo;
        imageInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        imageInfo.bindingCount = 1;
        imageInfo.pBindings = &imageBinding;
        check(
            vkCreateDescriptorSetLayout(device.handle(), &imageInfo, nullptr, &mImages), "vkCreateDescriptorSetLayout");
        device.setName(objectHandle(mImages), VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, "image set layout");

        const std::vector<VkDescriptorSetLayoutBinding> passBindings = Vulkan::passBindings();

        VkDescriptorSetLayoutCreateInfo passInfo{};
        passInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        passInfo.flags = pushed() ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT : 0;
        passInfo.bindingCount = static_cast<std::uint32_t>(passBindings.size());
        passInfo.pBindings = passBindings.data();
        check(vkCreateDescriptorSetLayout(device.handle(), &passInfo, nullptr, &mPass), "vkCreateDescriptorSetLayout");
        mPassSizes = countTypes(passBindings);
        device.setName(objectHandle(mPass), VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, "pass set layout");

        const std::vector<VkDescriptorSetLayoutBinding> levelBindings = Vulkan::levelBindings();

        VkDescriptorSetLayoutCreateInfo levelInfo{};
        levelInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        levelInfo.bindingCount = static_cast<std::uint32_t>(levelBindings.size());
        levelInfo.pBindings = levelBindings.data();
        check(
            vkCreateDescriptorSetLayout(device.handle(), &levelInfo, nullptr, &mLevels), "vkCreateDescriptorSetLayout");
        mLevelSizes = countTypes(levelBindings);
        device.setName(objectHandle(mLevels), VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, "hiz level set layout");

        const std::array<VkDescriptorSetLayout, 4> sets{ mFrame, mImages, mPass, mLevels };
        VkPushConstantRange push{};
        push.stageFlags = sFrameStages;
        push.size = mPushConstants;

        VkPipelineLayoutCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pipelineInfo.setLayoutCount = static_cast<std::uint32_t>(sets.size());
        pipelineInfo.pSetLayouts = sets.data();
        pipelineInfo.pushConstantRangeCount = 1;
        pipelineInfo.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(device.handle(), &pipelineInfo, nullptr, &mPipeline), "vkCreatePipelineLayout");
        device.setName(objectHandle(mPipeline), VK_OBJECT_TYPE_PIPELINE_LAYOUT, "clockwork pipeline layout");
    }

    void Layouts::push(VkCommandBuffer commands, VkPipelineBindPoint point, std::uint32_t set, std::uint32_t count,
        const VkWriteDescriptorSet* writes) const
    {
        mPush(commands, point, mPipeline, set, count, writes);
    }

    VkDescriptorSet Layouts::pooledSet(FrameRing& ring) const
    {
        ++mPooledSets;
        return ring.allocateSet(mPass);
    }

    void Layouts::bindPass(FrameRing& ring, VkCommandBuffer commands, VkPipelineBindPoint point,
        std::span<VkWriteDescriptorSet> writes) const
    {
        const auto count = static_cast<std::uint32_t>(writes.size());
        if (pushed())
        {
            push(commands, point, 2, count, writes.data());
            return;
        }
        const VkDescriptorSet set = pooledSet(ring);
        for (VkWriteDescriptorSet& write : writes)
            write.dstSet = set;
        vkUpdateDescriptorSets(mDevice.handle(), count, writes.data(), 0, nullptr);
        vkCmdBindDescriptorSets(commands, point, mPipeline, 2, 1, &set, 0, nullptr);
    }

    Layouts::~Layouts()
    {
        if (mPipeline != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(mDevice.handle(), mPipeline, nullptr);
        if (mLevels != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(mDevice.handle(), mLevels, nullptr);
        if (mPass != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(mDevice.handle(), mPass, nullptr);
        if (mImages != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(mDevice.handle(), mImages, nullptr);
        if (mFrame != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(mDevice.handle(), mFrame, nullptr);
    }

    Set1::Set1(const Device& device, const Layouts& layouts, FrameRing& ring)
        : mDevice(device)
        , mRing(ring)
        , mCapacity(device.caps().mSet1Capacity)
    {
        VkDescriptorPoolSize size{};
        size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        size.descriptorCount = mCapacity;

        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Descriptors, "image set", mCapacity);
        check(vkCreateDescriptorPool(device.handle(), &poolInfo, nullptr, &mPool), "vkCreateDescriptorPool");
        device.setName(objectHandle(mPool), VK_OBJECT_TYPE_DESCRIPTOR_POOL, "image set pool");

        VkDescriptorSetVariableDescriptorCountAllocateInfo countInfo{};
        countInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
        countInfo.descriptorSetCount = 1;
        countInfo.pDescriptorCounts = &mCapacity;

        const VkDescriptorSetLayout layout = layouts.images();
        VkDescriptorSetAllocateInfo allocateInfo{};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.pNext = &countInfo;
        allocateInfo.descriptorPool = mPool;
        allocateInfo.descriptorSetCount = 1;
        allocateInfo.pSetLayouts = &layout;
        check(vkAllocateDescriptorSets(device.handle(), &allocateInfo, &mSet), "vkAllocateDescriptorSets");
        device.setName(objectHandle(mSet), VK_OBJECT_TYPE_DESCRIPTOR_SET, "image set");
    }

    Set1::~Set1()
    {
        if (mPool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(mDevice.handle(), mPool, nullptr);
    }

    std::uint32_t Set1::acquire()
    {
        if (mFree.empty())
            reclaim();
        std::uint32_t slot = 0;
        if (!mFree.empty())
        {
            slot = mFree.back();
            mFree.pop_back();
        }
        else if (mNext >= mCapacity)
            throw std::runtime_error(std::format("The image set holds only {} slots", mCapacity));
        else
            slot = mNext++;
        const std::uint32_t used = mInUse.fetch_add(1, std::memory_order_relaxed) + 1;
        mHighWater.store(std::max(used, mHighWater.load(std::memory_order_relaxed)), std::memory_order_relaxed);
        return slot;
    }

    void Set1::write(std::uint32_t slot, VkImageView view, VkSampler sampler)
    {
        Pending pending;
        pending.mSlot = slot;
        pending.mInfo.sampler = sampler;
        pending.mInfo.imageView = view;
        pending.mInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        mPending.push_back(pending);
    }

    void Set1::release(std::uint32_t slot, std::uint64_t value)
    {
        // A queued write would name a view the release destroys.
        std::erase_if(mPending, [&](const Pending& pending) { return pending.mSlot == slot; });
        mReleased.push_back(Released{ value, slot });
        mInUse.fetch_sub(1, std::memory_order_relaxed);
    }

    // Takes back the slots whose frames finished.
    void Set1::reclaim()
    {
        if (mReleased.empty())
            return;
        const std::uint64_t reached = mRing.completed();
        std::erase_if(mReleased, [&](const Released& released) {
            if (released.mValue > reached)
                return false;
            mFree.push_back(released.mSlot);
            return true;
        });
    }

    void Set1::update()
    {
        if (mPending.empty())
            return;

        std::vector<VkWriteDescriptorSet> writes;
        writes.reserve(mPending.size());
        for (const Pending& pending : mPending)
        {
            VkWriteDescriptorSet& write = writes.emplace_back(imageWrite(mSet, Bindings::sImageArray, &pending.mInfo));
            write.dstArrayElement = pending.mSlot;
        }
        vkUpdateDescriptorSets(mDevice.handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        mPending.clear();
    }
}
