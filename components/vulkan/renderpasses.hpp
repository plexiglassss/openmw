#ifndef OPENMW_COMPONENTS_VULKAN_RENDERPASSES_H
#define OPENMW_COMPONENTS_VULKAN_RENDERPASSES_H

#include <memory>

#include <vulkan/vulkan.h>

namespace Vulkan
{
    class Device;

    class RenderPasses
    {
    public:
        explicit RenderPasses(const Device& device);

        ~RenderPasses();

        RenderPasses(const RenderPasses&) = delete;

        RenderPasses& operator=(const RenderPasses&) = delete;

        void addImage(VkImage image, const VkImageCreateInfo& info);

        void removeImage(VkImage image);

        VkResult createView(
            const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view);

        void destroyView(VkImageView view, const VkAllocationCallbacks* allocator);

        VkResult createPipeline(VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& info, VkPipeline* pipeline);

        void begin(VkCommandBuffer commands, const VkRenderingInfo& info);

        void end(VkCommandBuffer commands);

    private:
        struct Impl;
        std::unique_ptr<Impl> mImpl;
    };
}

#endif
