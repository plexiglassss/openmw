#ifndef OPENMW_COMPONENTS_VULKAN_BUFFERS_H
#define OPENMW_COMPONENTS_VULKAN_BUFFERS_H

#include "device.hpp"

#include <cstdint>
#include <string_view>

namespace Vulkan
{
    class FrameRing;

    /// How the host maps a buffer.
    enum class HostAccess
    {
        None,
        /// Sequential writes only.
        Write,
        /// Reads and random writes.
        Random,
    };

    struct BufferOptions
    {
        VkDeviceSize mBytes = 0;
        VkBufferUsageFlags mUsage = 0;
        HostAccess mHost = HostAccess::None;
        VmaMemoryUsage mMemory = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkMemoryPropertyFlags mRequired = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    };

    /// A buffer, its memory and its host mapping.
    struct BufferHandle
    {
        VkBuffer mBuffer = VK_NULL_HANDLE;
        VmaAllocation mMemory = VK_NULL_HANDLE;
        void* mMapped = nullptr;
        VkDeviceSize mBytes = 0;
    };

    /// Creates and names a buffer; failure leaves it empty.
    VkResult createBuffer(
        const Device& device, const BufferOptions& options, std::string_view name, BufferHandle& buffer);

    /// Throws when the allocation fails.
    void requireBuffer(const Device& device, const BufferOptions& options, std::string_view name, BufferHandle& buffer);

    /// Destroys at once and clears the handle.
    void destroyBuffer(VmaAllocator allocator, BufferHandle& buffer);

    /// Destroys once the timeline passes value.
    void retireBuffer(FrameRing& ring, VmaAllocator allocator, const BufferHandle& buffer, std::uint64_t value);

    VkDeviceAddress bufferAddress(const Device& device, VkBuffer buffer);
}

#endif
