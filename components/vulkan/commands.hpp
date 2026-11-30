#ifndef OPENMW_COMPONENTS_VULKAN_COMMANDS_H
#define OPENMW_COMPONENTS_VULKAN_COMMANDS_H

#include <cstdint>
#include <memory>
#include <span>

#include <vulkan/vulkan.h>

namespace Vulkan
{
    class Device;
    class RenderPasses;

    class Commands
    {
    public:
        explicit Commands(const Device& device);

        ~Commands();

        Commands(const Commands&) = delete;

        Commands& operator=(const Commands&) = delete;

        void beginRendering(VkCommandBuffer commands, const VkRenderingInfo* info) const;

        void endRendering(VkCommandBuffer commands) const;

        void pipelineBarrier(VkCommandBuffer commands, const VkDependencyInfo* info) const;

        /// One dependency over the given barriers.
        void barrier(VkCommandBuffer commands, std::span<const VkImageMemoryBarrier2> images,
            std::span<const VkMemoryBarrier2> memory = {}, std::span<const VkBufferMemoryBarrier2> buffers = {}) const;

        void barrier(VkCommandBuffer commands, const VkImageMemoryBarrier2& image) const;

        void barrier(VkCommandBuffer commands, const VkMemoryBarrier2& memory) const;

        void barrier(VkCommandBuffer commands, const VkBufferMemoryBarrier2& buffer) const;

        VkResult submit(VkQueue queue, const VkSubmitInfo2& info, VkFence fence) const;

        void writeTimestamp(
            VkCommandBuffer commands, VkPipelineStageFlags2 stage, VkQueryPool pool, std::uint32_t query) const;

        void copyBuffer(VkCommandBuffer commands, const VkCopyBufferInfo2* info) const;

        void copyImage(VkCommandBuffer commands, const VkCopyImageInfo2* info) const;

        void copyBufferToImage(VkCommandBuffer commands, const VkCopyBufferToImageInfo2* info) const;

        void copyImageToBuffer(VkCommandBuffer commands, const VkCopyImageToBufferInfo2* info) const;

        void blitImage(VkCommandBuffer commands, const VkBlitImageInfo2* info) const;

        void copyBuffer(
            VkCommandBuffer commands, VkBuffer source, VkBuffer target, std::span<const VkBufferCopy2> regions) const;

        void copyBuffer(VkCommandBuffer commands, VkBuffer source, VkBuffer target, const VkBufferCopy2& region) const;

        void copyImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage target,
            VkImageLayout targetLayout, const VkImageCopy2& region) const;

        void copyBufferToImage(VkCommandBuffer commands, VkBuffer source, VkImage target, VkImageLayout layout,
            std::span<const VkBufferImageCopy2> regions) const;

        void copyBufferToImage(VkCommandBuffer commands, VkBuffer source, VkImage target, VkImageLayout layout,
            const VkBufferImageCopy2& region) const;

        void copyImageToBuffer(VkCommandBuffer commands, VkImage source, VkImageLayout layout, VkBuffer target,
            std::span<const VkBufferImageCopy2> regions) const;

        void copyImageToBuffer(VkCommandBuffer commands, VkImage source, VkImageLayout layout, VkBuffer target,
            const VkBufferImageCopy2& region) const;

        void blitImage(VkCommandBuffer commands, VkImage source, VkImageLayout sourceLayout, VkImage target,
            VkImageLayout targetLayout, const VkImageBlit2& region, VkFilter filter) const;

        void addImage(VkImage image, const VkImageCreateInfo& info);

        void removeImage(VkImage image);

        VkResult createView(
            const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view);

        void destroyView(VkImageView view, const VkAllocationCallbacks* allocator);

        VkResult createPipeline(VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& info, VkPipeline* pipeline);

    private:
        const Device& mDevice;
        std::unique_ptr<RenderPasses> mRenderPasses;
    };

    /// Queue families stay ignored.
    inline VkImageMemoryBarrier2 imageBarrier(VkImage image, const VkImageSubresourceRange& range, VkImageLayout from,
        VkImageLayout to, VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess,
        VkPipelineStageFlags2 targetStage, VkAccessFlags2 targetAccess)
    {
        VkImageMemoryBarrier2 result{};
        result.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        result.srcStageMask = sourceStage;
        result.srcAccessMask = sourceAccess;
        result.dstStageMask = targetStage;
        result.dstAccessMask = targetAccess;
        result.oldLayout = from;
        result.newLayout = to;
        result.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        result.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        result.image = image;
        result.subresourceRange = range;
        return result;
    }

    inline VkMemoryBarrier2 memoryBarrier(VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess,
        VkPipelineStageFlags2 targetStage, VkAccessFlags2 targetAccess)
    {
        VkMemoryBarrier2 result{};
        result.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        result.srcStageMask = sourceStage;
        result.srcAccessMask = sourceAccess;
        result.dstStageMask = targetStage;
        result.dstAccessMask = targetAccess;
        return result;
    }

    inline VkBufferCopy2 bufferCopy(VkDeviceSize source, VkDeviceSize target, VkDeviceSize size)
    {
        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.srcOffset = source;
        region.dstOffset = target;
        region.size = size;
        return region;
    }

    /// Copies extent between zero offsets.
    inline VkImageCopy2 imageCopy(
        const VkImageSubresourceLayers& source, const VkImageSubresourceLayers& target, const VkExtent3D& extent)
    {
        VkImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2;
        region.srcSubresource = source;
        region.dstSubresource = target;
        region.extent = extent;
        return region;
    }

    /// Both boxes start at zero offsets.
    inline VkImageBlit2 imageBlit(const VkImageSubresourceLayers& source, const VkOffset3D& sourceEnd,
        const VkImageSubresourceLayers& target, const VkOffset3D& targetEnd)
    {
        VkImageBlit2 region{};
        region.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2;
        region.srcSubresource = source;
        region.srcOffsets[1] = sourceEnd;
        region.dstSubresource = target;
        region.dstOffsets[1] = targetEnd;
        return region;
    }

    /// Tightly packed texels from the buffer offset.
    inline VkBufferImageCopy2 bufferImageCopy(
        VkDeviceSize offset, const VkImageSubresourceLayers& layers, const VkOffset3D& at, const VkExtent3D& extent)
    {
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.bufferOffset = offset;
        region.imageSubresource = layers;
        region.imageOffset = at;
        region.imageExtent = extent;
        return region;
    }

    /// A colour attachment without resolve.
    inline VkRenderingAttachmentInfo colourAttachment(VkImageView view, VkAttachmentLoadOp load,
        VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE, const VkClearColorValue& clear = {})
    {
        VkRenderingAttachmentInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        info.imageView = view;
        info.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        info.loadOp = load;
        info.storeOp = store;
        info.clearValue.color = clear;
        return info;
    }

    /// A depth attachment without resolve.
    inline VkRenderingAttachmentInfo depthAttachment(VkImageView view, VkAttachmentLoadOp load,
        VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE, float clear = 0)
    {
        VkRenderingAttachmentInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        info.imageView = view;
        info.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        info.loadOp = load;
        info.storeOp = store;
        info.clearValue.depthStencil.depth = clear;
        return info;
    }

    /// One layer over size; stencil reuses the depth attachment.
    inline VkRenderingInfo renderingInfo(VkExtent2D size, const VkRenderingAttachmentInfo* colours, std::uint32_t count,
        const VkRenderingAttachmentInfo* depth = nullptr, bool stencil = false)
    {
        VkRenderingInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        info.renderArea = { { 0, 0 }, size };
        info.layerCount = 1;
        info.colorAttachmentCount = count;
        info.pColorAttachments = count != 0 ? colours : nullptr;
        info.pDepthAttachment = depth;
        info.pStencilAttachment = stencil ? depth : nullptr;
        return info;
    }

    void setViewport(VkCommandBuffer commands, const VkViewport& viewport, const VkRect2D& scissor);

    /// Covers size with rows running down.
    void setViewport(VkCommandBuffer commands, VkExtent2D size);

    /// Covers size with NDC y pointing up.
    void setFlippedViewport(VkCommandBuffer commands, VkExtent2D size);
}

#endif
