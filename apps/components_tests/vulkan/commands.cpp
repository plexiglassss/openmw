#include "fixture.hpp"

#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include <array>
#include <cstddef>
#include <cstring>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    TEST(VulkanCommands, copies_and_submits)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        FrameOptions options;
        options.mStagingBytes = 4096;
        options.mDescriptorSets = 4;
        FrameRing ring(device, options);

        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = 16;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;

        VkBuffer source = VK_NULL_HANDLE;
        VkBuffer target = VK_NULL_HANDLE;
        VmaAllocation sourceMemory = VK_NULL_HANDLE;
        VmaAllocation targetMemory = VK_NULL_HANDLE;
        VmaAllocationInfo sourceMap{};
        VmaAllocationInfo targetMap{};
        ASSERT_EQ(vmaCreateBuffer(device.allocator(), &bufferInfo, &memoryInfo, &source, &sourceMemory, &sourceMap),
            VK_SUCCESS);
        ASSERT_EQ(vmaCreateBuffer(device.allocator(), &bufferInfo, &memoryInfo, &target, &targetMemory, &targetMap),
            VK_SUCCESS);

        constexpr std::array<std::byte, 16> data{ std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 }, std::byte{ 4 },
            std::byte{ 5 }, std::byte{ 6 }, std::byte{ 7 }, std::byte{ 8 }, std::byte{ 9 }, std::byte{ 10 },
            std::byte{ 11 }, std::byte{ 12 }, std::byte{ 13 }, std::byte{ 14 }, std::byte{ 15 }, std::byte{ 16 } };
        std::memcpy(sourceMap.pMappedData, data.data(), data.size());
        ASSERT_EQ(vmaFlushAllocation(device.allocator(), sourceMemory, 0, data.size()), VK_SUCCESS);

        ring.begin(0);
        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.size = data.size();
        VkCopyBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        copy.srcBuffer = source;
        copy.dstBuffer = target;
        copy.regionCount = 1;
        copy.pRegions = &region;
        device.commands().copyBuffer(ring.commands(), &copy);
        EXPECT_EQ(ring.submit({}, {}), 1u);
        device.waitIdle();

        ASSERT_EQ(vmaInvalidateAllocation(device.allocator(), targetMemory, 0, data.size()), VK_SUCCESS);
        EXPECT_EQ(std::memcmp(targetMap.pMappedData, data.data(), data.size()), 0);
        EXPECT_EQ(ring.completed(), 1u);

        vmaDestroyBuffer(device.allocator(), target, targetMemory);
        vmaDestroyBuffer(device.allocator(), source, sourceMemory);
    }
}
