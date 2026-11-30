#include <components/vulkan/addresstable.hpp>
#include <components/vulkan/device.hpp>

#include <exception>
#include <memory>
#include <string>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    TEST(VulkanAddressTable, names_the_range_an_address_falls_in)
    {
        AddressTable table;
        table.bind(1, VK_OBJECT_TYPE_BUFFER, 0x1000, 0x100, false);
        table.bind(2, VK_OBJECT_TYPE_BUFFER, 0x2000, 0x100, true);
        table.name(1, "instances");
        EXPECT_EQ(table.describe(0x1f40 - 0xf00 + 0x40), "instances (object type 9) at offset 0x80 of 0x100");
        EXPECT_EQ(table.describe(0x2010), "driver internal (object type 9) at offset 0x10 of 0x100");
        EXPECT_EQ(table.describe(0x1100), "");
        EXPECT_EQ(table.describe(0x0fff), "");
        table.unbind(0x1000, VK_OBJECT_TYPE_BUFFER);
        EXPECT_EQ(table.describe(0x1010), "");
        // A block names addresses no resource in it holds.
        table.bind(3, VK_OBJECT_TYPE_DEVICE_MEMORY, 0x4000, 0x1000, false);
        table.bind(4, VK_OBJECT_TYPE_BUFFER, 0x4000, 0x100, false);
        table.bind(5, VK_OBJECT_TYPE_BUFFER, 0x4200, 0x100, false);
        table.name(4, "first");
        table.name(5, "second");
        table.name(3, "block");
        EXPECT_EQ(table.describe(0x4010), "first (object type 9) at offset 0x10 of 0x100");
        EXPECT_EQ(table.describe(0x4210), "second (object type 9) at offset 0x10 of 0x100");
        EXPECT_EQ(table.describe(0x4800), "block (object type 8) at offset 0x800 of 0x1000");
    }

    TEST(VulkanAddressTable, a_bound_buffer_reads_back_by_name)
    {
        std::unique_ptr<Instance> instance;
        std::unique_ptr<Device> device;
        try
        {
            // The layer wraps handles, so reports would not match.
            InstanceOptions options;
            options.mFullDiagnostics = true;
            instance = std::make_unique<Instance>(options);
            device = std::make_unique<Device>(*instance);
        }
        catch (const std::exception& error)
        {
            GTEST_SKIP() << error.what();
        }
        if (!device->caps().mAddressBinding || instance->addresses() == nullptr)
            GTEST_SKIP() << "No address binding reports on this device";

        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = 4096;
        bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
        // Its own memory, so the report names this buffer.
        memoryInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        check(vmaCreateBuffer(device->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, nullptr),
            "vmaCreateBuffer");
        device->setName(objectHandle(buffer), VK_OBJECT_TYPE_BUFFER, "instances buffer");
        VkBufferDeviceAddressInfo addressInfo{};
        addressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        addressInfo.buffer = buffer;
        const VkDeviceAddress address = vkGetBufferDeviceAddress(device->handle(), &addressInfo);
        const std::string owner = instance->addresses()->describe(address + 0x40);

        vmaDestroyBuffer(device->allocator(), buffer, memory);
        EXPECT_TRUE(owner.starts_with("instances buffer (object type 9) at offset 0x40")) << owner;
    }
}
