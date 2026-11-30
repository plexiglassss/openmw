#include "commands.hpp"

#include <array>
#include <bit>
#include <vector>

#include "device.hpp"
#include "renderpasses.hpp"

namespace Vulkan
{
    namespace
    {
        template <class T, std::size_t Capacity = 8>
        class Scratch
        {
        public:
            explicit Scratch(std::size_t size)
            {
                if (size > Capacity)
                    mHeap.resize(size);
            }

            T* data() { return mHeap.empty() ? mStack.data() : mHeap.data(); }

        private:
            std::array<T, Capacity> mStack{};
            std::vector<T> mHeap;
        };

        VkPipelineStageFlags stageMask(VkPipelineStageFlags2 mask, bool source)
        {
            VkPipelineStageFlags result = 0;
            VkPipelineStageFlags2 known = 0;
            const auto add = [&](VkPipelineStageFlags2 modern, VkPipelineStageFlags legacy) {
                known |= modern;
                if ((mask & modern) != 0)
                    result |= legacy;
            };
            add(VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            add(VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
            add(VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
            add(VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT, VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT,
                VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT, VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
            add(VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
            add(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            add(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            add(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            add(VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            add(VK_PIPELINE_STAGE_2_HOST_BIT, VK_PIPELINE_STAGE_HOST_BIT);
            add(VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
            add(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            add(VK_PIPELINE_STAGE_2_COPY_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            add(VK_PIPELINE_STAGE_2_RESOLVE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            add(VK_PIPELINE_STAGE_2_BLIT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            add(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            add(VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
            add(VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT);
            add(VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT,
                VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT
                    | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT);
            if ((mask & ~known) != 0)
                result |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            if (result == 0)
                result = source ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            return result;
        }

        struct LegacyAccess
        {
            VkAccessFlags mFlags = 0;
            bool mUnknown = false;
        };

        LegacyAccess accessMask(VkAccessFlags2 mask)
        {
            LegacyAccess result;
            VkAccessFlags2 known = 0;
            const auto add = [&](VkAccessFlags2 modern, VkAccessFlags legacy) {
                known |= modern;
                if ((mask & modern) != 0)
                    result.mFlags |= legacy;
            };
            add(VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            add(VK_ACCESS_2_INDEX_READ_BIT, VK_ACCESS_INDEX_READ_BIT);
            add(VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT);
            add(VK_ACCESS_2_UNIFORM_READ_BIT, VK_ACCESS_UNIFORM_READ_BIT);
            add(VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
            add(VK_ACCESS_2_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            add(VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            add(VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
            add(VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            add(VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
            add(VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            add(VK_ACCESS_2_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            add(VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            add(VK_ACCESS_2_HOST_READ_BIT, VK_ACCESS_HOST_READ_BIT);
            add(VK_ACCESS_2_HOST_WRITE_BIT, VK_ACCESS_HOST_WRITE_BIT);
            add(VK_ACCESS_2_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
            add(VK_ACCESS_2_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_WRITE_BIT);
            add(VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            add(VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            add(VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            if ((mask & ~known) != 0)
            {
                result.mFlags |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                result.mUnknown = true;
            }
            return result;
        }

        VkImageLayout imageLayout(VkImageLayout layout, VkImageAspectFlags aspect)
        {
            const bool depth = (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
            if (layout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)
                return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                             : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL)
                return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            return layout;
        }

        VkPipelineStageFlagBits timestampStage(VkPipelineStageFlags2 mask)
        {
            const VkPipelineStageFlags stage = stageMask(mask, false);
            if (std::has_single_bit(stage))
                return static_cast<VkPipelineStageFlagBits>(stage);
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
    }

    Commands::Commands(const Device& device)
        : mDevice(device)
    {
        if (device.caps().mEntry == Entry::Vulkan12)
            mRenderPasses = std::make_unique<RenderPasses>(device);
    }

    Commands::~Commands() = default;

    void Commands::beginRendering(VkCommandBuffer commands, const VkRenderingInfo* info) const
    {
        if (mRenderPasses)
            mRenderPasses->begin(commands, *info);
        else
            vkCmdBeginRendering(commands, info);
    }

    void Commands::endRendering(VkCommandBuffer commands) const
    {
        if (mRenderPasses)
            mRenderPasses->end(commands);
        else
            vkCmdEndRendering(commands);
    }

    void Commands::pipelineBarrier(VkCommandBuffer commands, const VkDependencyInfo* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdPipelineBarrier2(commands, info);
            return;
        }

        Scratch<VkMemoryBarrier> memory(info->memoryBarrierCount);
        Scratch<VkBufferMemoryBarrier> buffers(info->bufferMemoryBarrierCount);
        Scratch<VkImageMemoryBarrier> images(info->imageMemoryBarrierCount);
        VkPipelineStageFlags sourceStages = 0;
        VkPipelineStageFlags destinationStages = 0;
        for (std::uint32_t i = 0; i < info->memoryBarrierCount; ++i)
        {
            const VkMemoryBarrier2& from = info->pMemoryBarriers[i];
            VkMemoryBarrier& to = memory.data()[i];
            to.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            const LegacyAccess sourceAccess = accessMask(from.srcAccessMask);
            const LegacyAccess destinationAccess = accessMask(from.dstAccessMask);
            to.srcAccessMask = sourceAccess.mFlags;
            to.dstAccessMask = destinationAccess.mFlags;
            sourceStages |= sourceAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.srcStageMask, true);
            destinationStages |= destinationAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.dstStageMask, false);
        }
        for (std::uint32_t i = 0; i < info->bufferMemoryBarrierCount; ++i)
        {
            const VkBufferMemoryBarrier2& from = info->pBufferMemoryBarriers[i];
            VkBufferMemoryBarrier& to = buffers.data()[i];
            to.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            const LegacyAccess sourceAccess = accessMask(from.srcAccessMask);
            const LegacyAccess destinationAccess = accessMask(from.dstAccessMask);
            to.srcAccessMask = sourceAccess.mFlags;
            to.dstAccessMask = destinationAccess.mFlags;
            to.srcQueueFamilyIndex = from.srcQueueFamilyIndex;
            to.dstQueueFamilyIndex = from.dstQueueFamilyIndex;
            to.buffer = from.buffer;
            to.offset = from.offset;
            to.size = from.size;
            sourceStages |= sourceAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.srcStageMask, true);
            destinationStages |= destinationAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.dstStageMask, false);
        }
        for (std::uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i)
        {
            const VkImageMemoryBarrier2& from = info->pImageMemoryBarriers[i];
            VkImageMemoryBarrier& to = images.data()[i];
            to.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            const LegacyAccess sourceAccess = accessMask(from.srcAccessMask);
            const LegacyAccess destinationAccess = accessMask(from.dstAccessMask);
            to.srcAccessMask = sourceAccess.mFlags;
            to.dstAccessMask = destinationAccess.mFlags;
            to.oldLayout = imageLayout(from.oldLayout, from.subresourceRange.aspectMask);
            to.newLayout = imageLayout(from.newLayout, from.subresourceRange.aspectMask);
            to.srcQueueFamilyIndex = from.srcQueueFamilyIndex;
            to.dstQueueFamilyIndex = from.dstQueueFamilyIndex;
            to.image = from.image;
            to.subresourceRange = from.subresourceRange;
            sourceStages |= sourceAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.srcStageMask, true);
            destinationStages |= destinationAccess.mUnknown
                ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                : stageMask(from.dstStageMask, false);
        }
        if (sourceStages == 0)
            sourceStages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        if (destinationStages == 0)
            destinationStages = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        vkCmdPipelineBarrier(commands, sourceStages, destinationStages, info->dependencyFlags, info->memoryBarrierCount,
            memory.data(), info->bufferMemoryBarrierCount, buffers.data(), info->imageMemoryBarrierCount,
            images.data());
    }

    void Commands::barrier(VkCommandBuffer commands, std::span<const VkImageMemoryBarrier2> images,
        std::span<const VkMemoryBarrier2> memory, std::span<const VkBufferMemoryBarrier2> buffers) const
    {
        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount = static_cast<std::uint32_t>(memory.size());
        dependency.pMemoryBarriers = memory.empty() ? nullptr : memory.data();
        dependency.bufferMemoryBarrierCount = static_cast<std::uint32_t>(buffers.size());
        dependency.pBufferMemoryBarriers = buffers.empty() ? nullptr : buffers.data();
        dependency.imageMemoryBarrierCount = static_cast<std::uint32_t>(images.size());
        dependency.pImageMemoryBarriers = images.empty() ? nullptr : images.data();
        pipelineBarrier(commands, &dependency);
    }

    void Commands::barrier(VkCommandBuffer commands, const VkImageMemoryBarrier2& image) const
    {
        barrier(commands, std::span<const VkImageMemoryBarrier2>(&image, 1));
    }

    void Commands::barrier(VkCommandBuffer commands, const VkMemoryBarrier2& memory) const
    {
        barrier(commands, {}, std::span<const VkMemoryBarrier2>(&memory, 1));
    }

    void Commands::barrier(VkCommandBuffer commands, const VkBufferMemoryBarrier2& buffer) const
    {
        barrier(commands, {}, {}, std::span<const VkBufferMemoryBarrier2>(&buffer, 1));
    }

    VkResult Commands::submit(VkQueue queue, const VkSubmitInfo2& info, VkFence fence) const
    {
        if (!mRenderPasses)
            return vkQueueSubmit2(queue, 1, &info, fence);

        if (info.pNext != nullptr || info.flags != 0)
            return VK_ERROR_FEATURE_NOT_PRESENT;
        for (std::uint32_t i = 0; i < info.waitSemaphoreInfoCount; ++i)
        {
            if (info.pWaitSemaphoreInfos[i].pNext != nullptr || info.pWaitSemaphoreInfos[i].deviceIndex != 0)
                return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        for (std::uint32_t i = 0; i < info.commandBufferInfoCount; ++i)
        {
            if (info.pCommandBufferInfos[i].pNext != nullptr || info.pCommandBufferInfos[i].deviceMask != 0)
                return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        for (std::uint32_t i = 0; i < info.signalSemaphoreInfoCount; ++i)
        {
            if (info.pSignalSemaphoreInfos[i].pNext != nullptr || info.pSignalSemaphoreInfos[i].deviceIndex != 0)
                return VK_ERROR_FEATURE_NOT_PRESENT;
        }

        Scratch<VkSemaphore> waits(info.waitSemaphoreInfoCount);
        Scratch<VkPipelineStageFlags> waitStages(info.waitSemaphoreInfoCount);
        Scratch<std::uint64_t> waitValues(info.waitSemaphoreInfoCount);
        for (std::uint32_t i = 0; i < info.waitSemaphoreInfoCount; ++i)
        {
            waits.data()[i] = info.pWaitSemaphoreInfos[i].semaphore;
            waitStages.data()[i] = stageMask(info.pWaitSemaphoreInfos[i].stageMask, false);
            waitValues.data()[i] = info.pWaitSemaphoreInfos[i].value;
        }

        Scratch<VkCommandBuffer> commandBuffers(info.commandBufferInfoCount);
        for (std::uint32_t i = 0; i < info.commandBufferInfoCount; ++i)
            commandBuffers.data()[i] = info.pCommandBufferInfos[i].commandBuffer;

        Scratch<VkSemaphore> signals(info.signalSemaphoreInfoCount);
        Scratch<std::uint64_t> signalValues(info.signalSemaphoreInfoCount);
        for (std::uint32_t i = 0; i < info.signalSemaphoreInfoCount; ++i)
        {
            signals.data()[i] = info.pSignalSemaphoreInfos[i].semaphore;
            signalValues.data()[i] = info.pSignalSemaphoreInfos[i].value;
        }

        VkTimelineSemaphoreSubmitInfo timeline{};
        timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timeline.waitSemaphoreValueCount = info.waitSemaphoreInfoCount;
        timeline.pWaitSemaphoreValues = waitValues.data();
        timeline.signalSemaphoreValueCount = info.signalSemaphoreInfoCount;
        timeline.pSignalSemaphoreValues = signalValues.data();

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.pNext = &timeline;
        submit.waitSemaphoreCount = info.waitSemaphoreInfoCount;
        submit.pWaitSemaphores = waits.data();
        submit.pWaitDstStageMask = waitStages.data();
        submit.commandBufferCount = info.commandBufferInfoCount;
        submit.pCommandBuffers = commandBuffers.data();
        submit.signalSemaphoreCount = info.signalSemaphoreInfoCount;
        submit.pSignalSemaphores = signals.data();
        return vkQueueSubmit(queue, 1, &submit, fence);
    }

    void Commands::writeTimestamp(
        VkCommandBuffer commands, VkPipelineStageFlags2 stage, VkQueryPool pool, std::uint32_t query) const
    {
        if (mRenderPasses)
            vkCmdWriteTimestamp(commands, timestampStage(stage), pool, query);
        else
            vkCmdWriteTimestamp2(commands, stage, pool, query);
    }

    void Commands::copyBuffer(VkCommandBuffer commands, const VkCopyBufferInfo2* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdCopyBuffer2(commands, info);
            return;
        }
        Scratch<VkBufferCopy> regions(info->regionCount);
        for (std::uint32_t i = 0; i < info->regionCount; ++i)
        {
            regions.data()[i].srcOffset = info->pRegions[i].srcOffset;
            regions.data()[i].dstOffset = info->pRegions[i].dstOffset;
            regions.data()[i].size = info->pRegions[i].size;
        }
        vkCmdCopyBuffer(commands, info->srcBuffer, info->dstBuffer, info->regionCount, regions.data());
    }

    void Commands::copyImage(VkCommandBuffer commands, const VkCopyImageInfo2* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdCopyImage2(commands, info);
            return;
        }
        Scratch<VkImageCopy> regions(info->regionCount);
        for (std::uint32_t i = 0; i < info->regionCount; ++i)
        {
            regions.data()[i].srcSubresource = info->pRegions[i].srcSubresource;
            regions.data()[i].srcOffset = info->pRegions[i].srcOffset;
            regions.data()[i].dstSubresource = info->pRegions[i].dstSubresource;
            regions.data()[i].dstOffset = info->pRegions[i].dstOffset;
            regions.data()[i].extent = info->pRegions[i].extent;
        }
        vkCmdCopyImage(commands, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout,
            info->regionCount, regions.data());
    }

    void Commands::copyBufferToImage(VkCommandBuffer commands, const VkCopyBufferToImageInfo2* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdCopyBufferToImage2(commands, info);
            return;
        }
        Scratch<VkBufferImageCopy> regions(info->regionCount);
        for (std::uint32_t i = 0; i < info->regionCount; ++i)
        {
            regions.data()[i].bufferOffset = info->pRegions[i].bufferOffset;
            regions.data()[i].bufferRowLength = info->pRegions[i].bufferRowLength;
            regions.data()[i].bufferImageHeight = info->pRegions[i].bufferImageHeight;
            regions.data()[i].imageSubresource = info->pRegions[i].imageSubresource;
            regions.data()[i].imageOffset = info->pRegions[i].imageOffset;
            regions.data()[i].imageExtent = info->pRegions[i].imageExtent;
        }
        vkCmdCopyBufferToImage(
            commands, info->srcBuffer, info->dstImage, info->dstImageLayout, info->regionCount, regions.data());
    }

    void Commands::copyImageToBuffer(VkCommandBuffer commands, const VkCopyImageToBufferInfo2* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdCopyImageToBuffer2(commands, info);
            return;
        }
        Scratch<VkBufferImageCopy> regions(info->regionCount);
        for (std::uint32_t i = 0; i < info->regionCount; ++i)
        {
            regions.data()[i].bufferOffset = info->pRegions[i].bufferOffset;
            regions.data()[i].bufferRowLength = info->pRegions[i].bufferRowLength;
            regions.data()[i].bufferImageHeight = info->pRegions[i].bufferImageHeight;
            regions.data()[i].imageSubresource = info->pRegions[i].imageSubresource;
            regions.data()[i].imageOffset = info->pRegions[i].imageOffset;
            regions.data()[i].imageExtent = info->pRegions[i].imageExtent;
        }
        vkCmdCopyImageToBuffer(
            commands, info->srcImage, info->srcImageLayout, info->dstBuffer, info->regionCount, regions.data());
    }

    void Commands::blitImage(VkCommandBuffer commands, const VkBlitImageInfo2* info) const
    {
        if (!mRenderPasses)
        {
            vkCmdBlitImage2(commands, info);
            return;
        }
        Scratch<VkImageBlit> regions(info->regionCount);
        for (std::uint32_t i = 0; i < info->regionCount; ++i)
        {
            regions.data()[i].srcSubresource = info->pRegions[i].srcSubresource;
            regions.data()[i].srcOffsets[0] = info->pRegions[i].srcOffsets[0];
            regions.data()[i].srcOffsets[1] = info->pRegions[i].srcOffsets[1];
            regions.data()[i].dstSubresource = info->pRegions[i].dstSubresource;
            regions.data()[i].dstOffsets[0] = info->pRegions[i].dstOffsets[0];
            regions.data()[i].dstOffsets[1] = info->pRegions[i].dstOffsets[1];
        }
        vkCmdBlitImage(commands, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout,
            info->regionCount, regions.data(), info->filter);
    }

    void Commands::copyBuffer(
        VkCommandBuffer commands, VkBuffer source, VkBuffer target, std::span<const VkBufferCopy2> regions) const
    {
        VkCopyBufferInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        info.srcBuffer = source;
        info.dstBuffer = target;
        info.regionCount = static_cast<std::uint32_t>(regions.size());
        info.pRegions = regions.data();
        copyBuffer(commands, &info);
    }

    void Commands::copyBuffer(
        VkCommandBuffer commands, VkBuffer source, VkBuffer target, const VkBufferCopy2& region) const
    {
        copyBuffer(commands, source, target, std::span<const VkBufferCopy2>(&region, 1));
    }

    void Commands::copyImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage target,
        VkImageLayout targetLayout, const VkImageCopy2& region) const
    {
        VkCopyImageInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2;
        info.srcImage = source;
        info.srcImageLayout = sourceLayout;
        info.dstImage = target;
        info.dstImageLayout = targetLayout;
        info.regionCount = 1;
        info.pRegions = &region;
        copyImage(commands, &info);
    }

    void Commands::copyBufferToImage(VkCommandBuffer commands, VkBuffer source, VkImage target, VkImageLayout layout,
        std::span<const VkBufferImageCopy2> regions) const
    {
        VkCopyBufferToImageInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
        info.srcBuffer = source;
        info.dstImage = target;
        info.dstImageLayout = layout;
        info.regionCount = static_cast<std::uint32_t>(regions.size());
        info.pRegions = regions.data();
        copyBufferToImage(commands, &info);
    }

    void Commands::copyBufferToImage(VkCommandBuffer commands, VkBuffer source, VkImage target, VkImageLayout layout,
        const VkBufferImageCopy2& region) const
    {
        copyBufferToImage(commands, source, target, layout, std::span<const VkBufferImageCopy2>(&region, 1));
    }

    void Commands::copyImageToBuffer(VkCommandBuffer commands, VkImage source, VkImageLayout layout, VkBuffer target,
        std::span<const VkBufferImageCopy2> regions) const
    {
        VkCopyImageToBufferInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
        info.srcImage = source;
        info.srcImageLayout = layout;
        info.dstBuffer = target;
        info.regionCount = static_cast<std::uint32_t>(regions.size());
        info.pRegions = regions.data();
        copyImageToBuffer(commands, &info);
    }

    void Commands::copyImageToBuffer(VkCommandBuffer commands, VkImage source, VkImageLayout layout, VkBuffer target,
        const VkBufferImageCopy2& region) const
    {
        copyImageToBuffer(commands, source, layout, target, std::span<const VkBufferImageCopy2>(&region, 1));
    }

    void Commands::blitImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage target,
        VkImageLayout targetLayout, const VkImageBlit2& region, VkFilter filter) const
    {
        VkBlitImageInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2;
        info.srcImage = source;
        info.srcImageLayout = sourceLayout;
        info.dstImage = target;
        info.dstImageLayout = targetLayout;
        info.regionCount = 1;
        info.pRegions = &region;
        info.filter = filter;
        blitImage(commands, &info);
    }

    void Commands::addImage(VkImage image, const VkImageCreateInfo& info)
    {
        if (mRenderPasses)
            mRenderPasses->addImage(image, info);
    }

    void Commands::removeImage(VkImage image)
    {
        if (mRenderPasses)
            mRenderPasses->removeImage(image);
    }

    VkResult Commands::createView(
        const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
    {
        if (mRenderPasses)
            return mRenderPasses->createView(info, allocator, view);
        return vkCreateImageView(mDevice.handle(), info, allocator, view);
    }

    void Commands::destroyView(VkImageView view, const VkAllocationCallbacks* allocator)
    {
        if (mRenderPasses)
            mRenderPasses->destroyView(view, allocator);
        else
            vkDestroyImageView(mDevice.handle(), view, allocator);
    }

    VkResult Commands::createPipeline(
        VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& info, VkPipeline* pipeline)
    {
        if (mRenderPasses)
            return mRenderPasses->createPipeline(cache, info, pipeline);
        return vkCreateGraphicsPipelines(mDevice.handle(), cache, 1, &info, nullptr, pipeline);
    }

    void setViewport(VkCommandBuffer commands, const VkViewport& viewport, const VkRect2D& scissor)
    {
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
    }

    void setViewport(VkCommandBuffer commands, VkExtent2D size)
    {
        const VkViewport viewport{ 0, 0, static_cast<float>(size.width), static_cast<float>(size.height), 0, 1 };
        setViewport(commands, viewport, { { 0, 0 }, size });
    }

    void setFlippedViewport(VkCommandBuffer commands, VkExtent2D size)
    {
        const VkViewport viewport{ 0, static_cast<float>(size.height), static_cast<float>(size.width),
            -static_cast<float>(size.height), 0, 1 };
        setViewport(commands, viewport, { { 0, 0 }, size });
    }
}
