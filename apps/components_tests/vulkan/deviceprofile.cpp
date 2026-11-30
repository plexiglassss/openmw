#include "fixture.hpp"

#include <components/diagnostics/json.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/deviceprofile.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    const StructInfo& findStruct(std::string_view name)
    {
        const auto structs = deviceStructs();
        return *std::find_if(
            structs.begin(), structs.end(), [&](const StructInfo& info) { return info.mName == name; });
    }

    /// Bytes per element of a field that is not nested.
    std::size_t elementSize(const Field& field)
    {
        switch (field.mType)
        {
            case FieldType::Uint8:
            case FieldType::Text:
                return 1;
            case FieldType::Uint64:
                return 8;
            case FieldType::Size:
                return sizeof(std::size_t);
            case FieldType::Layouts:
                return sizeof(VkImageLayout*);
            default:
                return 4;
        }
    }

    std::size_t fieldEnd(const Field& field)
    {
        return field.mOffset + field.mCount * elementSize(field);
    }

    std::size_t alignUp(std::size_t value, std::size_t alignment)
    {
        return (value + alignment - 1) / alignment * alignment;
    }

    /// A nested struct aligns as its widest member.
    std::size_t alignment(const Field& field)
    {
        if (field.mType != FieldType::Nested)
            return elementSize(field);
        std::size_t widest = 1;
        for (const Field& member : field.mMembers)
            widest = std::max(widest, alignment(member));
        return widest;
    }

    std::size_t firstOffset(const Field& field)
    {
        if (field.mType != FieldType::Nested)
            return field.mOffset;
        std::size_t first = std::numeric_limits<std::size_t>::max();
        for (const Field& member : field.mMembers)
            first = std::min(first, firstOffset(member));
        return first;
    }

    /// Checks that only padding separates the fields; returns their end.
    std::size_t tile(std::string_view owner, std::span<const Field> fields, std::size_t start)
    {
        std::vector<const Field*> order;
        for (const Field& field : fields)
            order.push_back(&field);
        std::sort(order.begin(), order.end(),
            [](const Field* left, const Field* right) { return firstOffset(*left) < firstOffset(*right); });
        std::size_t end = start;
        for (const Field* field : order)
        {
            const std::size_t at = firstOffset(*field);
            EXPECT_EQ(at, alignUp(end, alignment(*field))) << owner << "." << field->mName;
            if (field->mType == FieldType::Nested)
                end = alignUp(tile(field->mName, field->mMembers, at), alignment(*field));
            else
                end = at + field->mCount * elementSize(*field);
        }
        return end;
    }

    void checkFields(std::string_view owner, std::span<const Field> fields, std::size_t size)
    {
        std::set<std::string_view> names;
        for (const Field& field : fields)
        {
            EXPECT_TRUE(names.insert(field.mName).second) << owner << "." << field.mName;
            if (field.mType == FieldType::Nested)
                checkFields(field.mName, field.mMembers, size);
            else
                EXPECT_LE(fieldEnd(field), size) << owner << "." << field.mName;
        }
    }

    std::string written(const StructInfo& info, const void* data)
    {
        Diagnostics::Json json;
        writeFields(json, info.mFields, static_cast<const std::byte*>(data));
        return json.text();
    }

    TEST(VulkanDeviceTable, fields_lie_inside_their_structs)
    {
        const auto structs = deviceStructs();
        ASSERT_FALSE(structs.empty());
        for (const StructInfo& info : structs)
            checkFields(info.mName, info.mFields, info.mSize);
    }

    TEST(VulkanDeviceTable, fields_tile_their_structs)
    {
        for (const StructInfo& info : deviceStructs())
        {
            std::size_t widest = alignof(VkBaseOutStructure);
            for (const Field& field : info.mFields)
                widest = std::max(widest, alignment(field));
            const std::size_t end = tile(info.mName, info.mFields, sizeof(VkBaseOutStructure));
            EXPECT_EQ(alignUp(end, widest), info.mSize) << info.mName;
        }
    }

    TEST(VulkanDeviceTable, each_group_starts_at_its_query_struct)
    {
        const auto structs = deviceStructs();
        const auto properties
            = std::find_if(structs.begin(), structs.end(), [](const StructInfo& info) { return !info.mFeatures; });
        ASSERT_NE(properties, structs.end());
        EXPECT_EQ(structs.front().mType, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        EXPECT_EQ(properties->mType, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        EXPECT_TRUE(std::none_of(properties, structs.end(), [](const StructInfo& info) { return info.mFeatures; }));
    }

    TEST(VulkanDeviceTable, writes_every_member_of_a_feature_struct)
    {
        const StructInfo& info = findStruct("VkPhysicalDeviceVulkan12Features");
        VkPhysicalDeviceVulkan12Features features{};
        for (std::size_t i = 0; i < info.mFields.size(); ++i)
        {
            const VkBool32 value = i % 2 == 0 ? VK_TRUE : VK_FALSE;
            std::memcpy(reinterpret_cast<std::byte*>(&features) + info.mFields[i].mOffset, &value, sizeof(value));
        }
        EXPECT_EQ(info.mFields.size(), 47u);

        const std::string text = written(info, &features);
        for (std::size_t i = 0; i < info.mFields.size(); ++i)
        {
            const std::string pair = std::format("\"{}\":{}", info.mFields[i].mName, i % 2 == 0);
            EXPECT_NE(text.find(pair), std::string::npos) << pair;
        }
        EXPECT_NE(text.find("\"descriptorIndexing\":false"), std::string::npos);
    }

    TEST(VulkanDeviceTable, writes_limits_as_the_schema_types_them)
    {
        VkPhysicalDeviceProperties2 properties{};
        properties.properties.apiVersion = VK_API_VERSION_1_3;
        const std::string_view name = "Test \"GPU\"";
        std::copy(name.begin(), name.end(), properties.properties.deviceName);
        properties.properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
        properties.properties.limits.maxComputeWorkGroupSize[0] = 512;
        properties.properties.limits.maxComputeWorkGroupSize[2] = 64;
        properties.properties.limits.minTexelOffset = -8;
        properties.properties.limits.framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
        properties.properties.limits.pointSizeRange[1] = 0.5f;
        properties.properties.limits.maxStorageBufferRange = std::numeric_limits<std::uint32_t>::max();

        const std::string text = written(findStruct("VkPhysicalDeviceProperties"), &properties);
        EXPECT_NE(text.find(R"("apiVersion":4206592)"), std::string::npos) << text;
        EXPECT_NE(text.find("\"deviceName\":\"Test \\\"GPU\\\"\""), std::string::npos) << text;
        EXPECT_NE(text.find(R"("deviceType":"VK_PHYSICAL_DEVICE_TYPE_CPU")"), std::string::npos) << text;
        EXPECT_NE(text.find(R"("maxComputeWorkGroupSize":[512,0,64])"), std::string::npos) << text;
        EXPECT_NE(text.find(R"("minTexelOffset":-8)"), std::string::npos) << text;
        EXPECT_NE(text.find(R"("framebufferColorSampleCounts":["VK_SAMPLE_COUNT_1_BIT","VK_SAMPLE_COUNT_4_BIT"])"),
            std::string::npos)
            << text;
        EXPECT_NE(text.find(R"("pointSizeRange":[0,0.5])"), std::string::npos) << text;
        EXPECT_NE(text.find(R"("maxStorageBufferRange":4294967295)"), std::string::npos) << text;
        EXPECT_NE(text.find(R"("limits":{"maxImageDimension1D":0)"), std::string::npos) << text;

        VkPhysicalDeviceVulkan11Properties vulkan11{};
        vulkan11.maxMemoryAllocationSize = std::numeric_limits<VkDeviceSize>::max();
        EXPECT_NE(written(findStruct("VkPhysicalDeviceVulkan11Properties"), &vulkan11)
                      .find(R"("maxMemoryAllocationSize":18446744073709551615)"),
            std::string::npos);
    }

    TEST(VulkanDeviceTable, names_registry_extensions_in_order)
    {
        const std::span<const std::string_view> names = deviceExtensionNames();
        EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
        EXPECT_TRUE(std::binary_search(names.begin(), names.end(), VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        EXPECT_FALSE(std::binary_search(names.begin(), names.end(), VK_KHR_SURFACE_EXTENSION_NAME));
    }

    /// The part the Profiles layer simulates, past the extension list.
    std::string simulated(const std::string& capabilities)
    {
        return capabilities.substr(capabilities.find("\"features\""));
    }

    /// Replaces the first value written under the key.
    std::string withValue(std::string text, std::string_view key, std::string_view value)
    {
        const std::size_t at = text.find(std::format("\"{}\":", key)) + key.size() + 3;
        return text.replace(at, text.find_first_of(",}", at) - at, value);
    }

    TEST(VulkanDeviceProfile, round_trips_through_the_profiles_layer)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        const std::string exported
            = deviceCapabilities(vulkan.mDevice->physical(), vulkan.mDevice->instance().version());
        EXPECT_NE(exported.find("VK_FORMAT_BC7_UNORM_BLOCK"), std::string::npos);
        EXPECT_NE(exported.find("VK_FORMAT_BC7_SRGB_BLOCK"), std::string::npos);
        // Two changes show the layer applied the file.
        const std::string constrained
            = withValue(withValue(exported, "maxPushConstantsSize", "128"), "samplerAnisotropy", "false");
        ASSERT_NE(simulated(constrained), simulated(exported));
        VkPhysicalDeviceProperties base;
        vkGetPhysicalDeviceProperties(vulkan.mDevice->physical(), &base);
        const std::filesystem::path path = TestingOpenMW::outputFilePath("device-profile.json");
        std::ofstream(path) << profileDocument(constrained, base.deviceName, base.apiVersion, "test");

        InstanceOptions options;
        options.mEntry = TestingVulkan::entry();
        options.mValidation.mCore = true;
        options.mProfile = path;
        const Instance profiled(options);
        if (profiled.layers().mProfile.empty())
            GTEST_SKIP() << "The Profiles layer is not installed";
        const std::string replayed
            = deviceCapabilities(profiled.devices().at(vulkan.mDevice->index()), profiled.version());
        EXPECT_EQ(simulated(replayed), simulated(constrained));
    }

    TEST(VulkanDeviceProfile, limits_structs_to_entry)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        const VkPhysicalDevice physical = vulkan.mDevice->physical();
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physical, &properties);
        const std::uint32_t apiVersion = std::min(properties.apiVersion, VK_API_VERSION_1_3);
        const std::string exported = deviceCapabilities(physical, VK_API_VERSION_1_3);
        EXPECT_NE(exported.find(std::format("\"apiVersion\":{}", apiVersion)), std::string::npos);
        EXPECT_EQ(exported.find("VkPhysicalDeviceVulkan14Features"), std::string::npos);
        EXPECT_EQ(exported.find("VkPhysicalDeviceVulkan14Properties"), std::string::npos);
    }
}
