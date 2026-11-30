#include "buffers.hpp"

#include "frame.hpp"

namespace Vulkan
{
    VkResult createBuffer(
        const Device& device, const BufferOptions& options, std::string_view name, BufferHandle& buffer)
    {
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = options.mBytes;
        bufferInfo.usage = options.mUsage;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VmaAllocationCreateInfo memoryInfo{};
        if (options.mHost == HostAccess::Write)
            memoryInfo.flags
                = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        else if (options.mHost == HostAccess::Random)
            memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = options.mMemory;
        memoryInfo.requiredFlags = options.mRequired;

        VmaAllocationInfo allocated{};
        const VkResult result = vmaCreateBuffer(
            device.allocator(), &bufferInfo, &memoryInfo, &buffer.mBuffer, &buffer.mMemory, &allocated);
        if (result != VK_SUCCESS)
        {
            buffer = {};
            return result;
        }
        buffer.mMapped = allocated.pMappedData;
        buffer.mBytes = options.mBytes;
        device.setName(objectHandle(buffer.mBuffer), VK_OBJECT_TYPE_BUFFER, name);
        return result;
    }

    void requireBuffer(const Device& device, const BufferOptions& options, std::string_view name, BufferHandle& buffer)
    {
        check(createBuffer(device, options, name, buffer), "vmaCreateBuffer", name, options.mBytes);
    }

    void destroyBuffer(VmaAllocator allocator, BufferHandle& buffer)
    {
        vmaDestroyBuffer(allocator, buffer.mBuffer, buffer.mMemory);
        buffer = {};
    }

    void retireBuffer(FrameRing& ring, VmaAllocator allocator, const BufferHandle& buffer, std::uint64_t value)
    {
        if (buffer.mBuffer == VK_NULL_HANDLE)
            return;
        ring.retire([allocator, handle = buffer.mBuffer,
                        memory = buffer.mMemory] { vmaDestroyBuffer(allocator, handle, memory); },
            value);
    }

    VkDeviceAddress bufferAddress(const Device& device, VkBuffer buffer)
    {
        VkBufferDeviceAddressInfo addressInfo{};
        addressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        addressInfo.buffer = buffer;
        return vkGetBufferDeviceAddress(device.handle(), &addressInfo);
    }
}
