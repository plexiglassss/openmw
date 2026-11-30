#include "fixture.hpp"

#include <components/testing/util.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/device.hpp>

#include <algorithm>
#include <exception>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    /// Vulkan 1.3 with one sampled format and nothing else.
    constexpr std::string_view sFloorProfile = R"({
    "$schema": "https://schema.khronos.org/vulkan/profiles-0.8-latest.json#",
    "capabilities": {
        "floor": {
            "extensions": { "VK_KHR_swapchain": 70 },
            "features": { "VkPhysicalDeviceVulkan13Features": { "dynamicRendering": true } },
            "properties": {
                "VkPhysicalDeviceProperties": {
                    "apiVersion": 4206592,
                    "limits": { "maxPushConstantsSize": 128 }
                }
            },
            "formats": {
                "VK_FORMAT_R8G8B8A8_UNORM": {
                    "VkFormatProperties": { "optimalTilingFeatures": [ "VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT" ] }
                }
            }
        }
    },
    "profiles": {
        "VP_OPENMW_test_floor": {
            "version": 1,
            "api-version": "1.3.0",
            "label": "OpenMW test floor",
            "description": "Vulkan 1.3 with one sampled format",
            "contributors": {},
            "history": [ { "revision": 1, "date": "2026-09-27", "author": "OpenMW", "comment": "test" } ],
            "capabilities": [ "floor" ]
        }
    }
})";

    /// Vulkan 1.3 with only the features the 1.3 entry requires.
    constexpr std::string_view sEntryFloor = R"({
    "$schema": "https://schema.khronos.org/vulkan/profiles-0.8-latest.json#",
    "capabilities": {
        "floor": {
            "extensions": { "VK_KHR_swapchain": 70 },
            "features": {
                "VkPhysicalDeviceFeatures": { "multiDrawIndirect": true, "drawIndirectFirstInstance": true,
                    "samplerAnisotropy": true, "independentBlend": true, "fragmentStoresAndAtomics": true,
                    "shaderClipDistance": true, "shaderStorageImageArrayDynamicIndexing": true,
                    "shaderSampledImageArrayDynamicIndexing": true },
                "VkPhysicalDeviceVulkan11Features": { "shaderDrawParameters": true },
                "VkPhysicalDeviceVulkan12Features": { "timelineSemaphore": true, "bufferDeviceAddress": true,
                    "runtimeDescriptorArray": true, "shaderSampledImageArrayNonUniformIndexing": true,
                    "descriptorBindingPartiallyBound": true, "descriptorBindingVariableDescriptorCount": true,
                    "descriptorBindingSampledImageUpdateAfterBind": true,
                    "descriptorBindingUpdateUnusedWhilePending": true },
                "VkPhysicalDeviceVulkan13Features": { "synchronization2": true, "dynamicRendering": true,
                    "maintenance4": true, "shaderDemoteToHelperInvocation": true }
            },
            "properties": {
                "VkPhysicalDeviceProperties": {
                    "apiVersion": 4206592,
                    "limits": { "maxPushConstantsSize": 128 }
                }
            }
        }
    },
    "profiles": {
        "VP_OPENMW_test_entry_floor": {
            "version": 1,
            "api-version": "1.3.0",
            "label": "OpenMW 1.3 entry floor",
            "description": "The 1.3 entry's features without promoted capabilities",
            "contributors": {},
            "history": [ { "revision": 1, "date": "2026-09-27", "author": "OpenMW", "comment": "test" } ],
            "capabilities": [ "floor" ]
        }
    }
})";

    struct Rig
    {
        std::unique_ptr<Instance> mInstance;
        std::unique_ptr<Device> mDevice;
        std::string mError;
    };

    Rig makeRig(Settings::ValidationModes modes)
    {
        Rig rig;
        try
        {
            InstanceOptions options;
            options.mEntry = TestingVulkan::entry();
            options.mValidation = modes;
            rig.mInstance = std::make_unique<Instance>(options);
            rig.mDevice = std::make_unique<Device>(*rig.mInstance);
        }
        catch (const std::exception& error)
        {
            rig.mError = error.what();
        }
        return rig;
    }

    std::unique_ptr<Instance> profiled(const std::filesystem::path& profile, Entry entry)
    {
        InstanceOptions options;
        options.mValidation.mCore = true;
        options.mProfile = profile;
        options.mEntry = entry;
        return std::make_unique<Instance>(options);
    }

    bool heard(const Instance& instance, std::string_view text)
    {
        const std::vector<DebugMessage> messages = instance.messages();
        return std::any_of(messages.begin(), messages.end(), [&](const DebugMessage& message) {
            return message.mId.find(text) != std::string::npos || message.mText.find(text) != std::string::npos;
        });
    }

    /// Stateless checks catch the wrong structure type.
    void createMislabelledBuffer(const Device& device)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.size = 256;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer buffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(device.handle(), &info, nullptr, &buffer) == VK_SUCCESS)
            vkDestroyBuffer(device.handle(), buffer, nullptr);
    }

    /// Two fills of one buffer with no barrier between.
    void recordHazard(const Device& device)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = 256;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        check(vmaCreateBuffer(device.allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, nullptr),
            "vmaCreateBuffer");

        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex = device.queueFamily();
        VkCommandPool pool = VK_NULL_HANDLE;
        check(vkCreateCommandPool(device.handle(), &poolInfo, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo allocateInfo{};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = pool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        check(vkAllocateCommandBuffers(device.handle(), &allocateInfo, &commands), "vkAllocateCommandBuffers");

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        check(vkBeginCommandBuffer(commands, &beginInfo), "vkBeginCommandBuffer");
        vkCmdFillBuffer(commands, buffer, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(commands, buffer, 0, VK_WHOLE_SIZE, 1);
        check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");

        vkDestroyCommandPool(device.handle(), pool, nullptr);
        vmaDestroyBuffer(device.allocator(), buffer, memory);
    }

    TEST(VulkanLayers, core_mode_runs_the_stateless_checks)
    {
        const Rig core = makeRig({ .mCore = true });
        const Rig sync = makeRig({ .mSync = true });
        if (core.mDevice == nullptr || sync.mDevice == nullptr)
            GTEST_SKIP() << core.mError << sync.mError;
        ASSERT_TRUE(core.mInstance->validation());
        EXPECT_TRUE(core.mInstance->layers().mValidation.mCore);

        createMislabelledBuffer(*core.mDevice);
        createMislabelledBuffer(*sync.mDevice);
        EXPECT_TRUE(heard(*core.mInstance, "VUID-VkBufferCreateInfo-sType-sType"));
        EXPECT_FALSE(heard(*sync.mInstance, "VUID-VkBufferCreateInfo-sType-sType"));
    }

    TEST(VulkanLayers, sync_mode_finds_a_hazard)
    {
        const Rig core = makeRig({ .mCore = true });
        const Rig sync = makeRig({ .mCore = true, .mSync = true });
        if (core.mDevice == nullptr || sync.mDevice == nullptr)
            GTEST_SKIP() << core.mError << sync.mError;
        const std::vector<std::string>& settings = sync.mInstance->layers().mSettings;
        EXPECT_NE(std::find(settings.begin(), settings.end(), "VK_LAYER_KHRONOS_validation validate_sync=true"),
            settings.end());

        recordHazard(*core.mDevice);
        recordHazard(*sync.mDevice);
        EXPECT_FALSE(heard(*core.mInstance, "SYNC-HAZARD-WRITE-AFTER-WRITE"));
        EXPECT_TRUE(heard(*sync.mInstance, "SYNC-HAZARD-WRITE-AFTER-WRITE"));
    }

    TEST(VulkanLayers, gpu_mode_reaches_the_layer)
    {
        const Rig core = makeRig({ .mCore = true });
        const Rig gpu = makeRig({ .mCore = true, .mGpu = true });
        if (core.mDevice == nullptr || gpu.mDevice == nullptr)
            GTEST_SKIP() << core.mError << gpu.mError;
        EXPECT_TRUE(gpu.mInstance->layers().mValidation.mGpu);
        // The layer warns that both checkers run.
        EXPECT_FALSE(heard(*core.mInstance, "GPU Assisted Validation and Normal Core Check"));
        EXPECT_TRUE(heard(*gpu.mInstance, "GPU Assisted Validation and Normal Core Check"));
    }

    TEST(VulkanLayers, a_profile_constrains_what_the_probe_reads)
    {
        const std::filesystem::path path = TestingOpenMW::outputFilePath("floor-profile.json");
        std::ofstream(path) << sFloorProfile;
        const std::unique_ptr<Instance> newer = profiled(path, Entry::Vulkan14);
        if (newer->devices().empty())
            GTEST_SKIP() << "No Vulkan device";
        if (newer->layers().mProfile.empty())
            GTEST_SKIP() << "The Profiles layer is not installed";
        const std::vector<std::string>& enabled = newer->layers().mEnabled;
        ASSERT_EQ(enabled.size(), 2u);
        EXPECT_EQ(enabled[0], "VK_LAYER_KHRONOS_validation");
        EXPECT_EQ(enabled[1], "VK_LAYER_KHRONOS_profiles");

        const VkPhysicalDevice physical = newer->devices().front();
        const DeviceDescription description = newer->describe(0);
        EXPECT_EQ(VK_API_VERSION_MINOR(description.mApiVersion), 3u);
        EXPECT_EQ(std::count(description.mExtensions.begin(), description.mExtensions.end(),
                      VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
            0);
        const DeviceProbe refused = probeDevice(*newer, physical, VK_NULL_HANDLE);
        EXPECT_NE(std::find(refused.mMissing.begin(), refused.mMissing.end(), "vulkan 1.4"), refused.mMissing.end());

        const std::unique_ptr<Instance> older = profiled(path, Entry::Vulkan13);
        const DeviceProbe probe = probeDevice(*older, older->devices().front(), VK_NULL_HANDLE);
        EXPECT_TRUE(probe.mFeatures.mDynamicRendering);
        EXPECT_FALSE(probe.mFeatures.mMultiDrawIndirect);
        EXPECT_FALSE(probe.mCaps.mPushDescriptor);
        EXPECT_EQ(probe.mLimits.mPushConstantsSize, 128u);

        VkFormatProperties sampled{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &sampled);
        EXPECT_EQ(
            sampled.optimalTilingFeatures, static_cast<VkFormatFeatureFlags>(VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT));
        VkFormatProperties depth{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_D32_SFLOAT, &depth);
        EXPECT_EQ(depth.optimalTilingFeatures, 0u);
    }

    // Negative control: the validation layer must report the push layout.
    TEST(VulkanLayers, the_floor_refuses_a_push_descriptor)
    {
        const std::filesystem::path path = TestingOpenMW::outputFilePath("entry-floor.json");
        std::ofstream(path) << sEntryFloor;
        const std::unique_ptr<Instance> instance = profiled(path, Entry::Vulkan13);
        if (instance->devices().empty())
            GTEST_SKIP() << "No Vulkan device";
        if (instance->layers().mProfile.empty())
            GTEST_SKIP() << "The Profiles layer is not installed";
        const Device device(*instance);
        EXPECT_FALSE(device.caps().mPushDescriptor);
        EXPECT_FALSE(device.caps().mHostImageCopy);
        EXPECT_EQ(device.caps().mPushConstants, 128u);
        EXPECT_FALSE(Layouts(device).pushed());

        VkDescriptorSetLayoutBinding binding{};
        binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        info.bindingCount = 1;
        info.pBindings = &binding;
        EXPECT_FALSE(heard(*instance, "VUID-VkDescriptorSetLayoutCreateInfo-flags-10354"));
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        if (vkCreateDescriptorSetLayout(device.handle(), &info, nullptr, &layout) == VK_SUCCESS)
            vkDestroyDescriptorSetLayout(device.handle(), layout, nullptr);
        EXPECT_TRUE(heard(*instance, "VUID-VkDescriptorSetLayoutCreateInfo-flags-10354"));
    }
}
