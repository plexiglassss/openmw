#include "fixture.hpp"

#include <components/misc/thread.hpp>
#include <components/settings/values.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/device.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    std::string requirementTable(Entry entry, const DeviceProbe& probe)
    {
        std::string text;
        for (const FeatureRequirement& requirement : requiredFeatures(entry))
            text += std::format("{} {}\n", requirement.mName, probe.mFeatures.*requirement.mMember);
        for (const LimitRequirement& requirement : requiredLimits(entry))
            text += std::format(
                "{} {} >= {}\n", requirement.mName, probe.mLimits.*requirement.mMember, requirement.mMinimum);
        return text;
    }

    /// The device offers libraries with fast links.
    bool pipelineLibraries(VkPhysicalDevice device, const DeviceDescription& description)
    {
        const auto has = [&](std::string_view name) {
            return std::ranges::find(description.mExtensions, name) != description.mExtensions.end();
        };
        if (!has(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) || !has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME))
            return false;
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query.pNext = &features;
        vkGetPhysicalDeviceFeatures2(device, &query);
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 read{};
        read.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        read.pNext = &properties;
        vkGetPhysicalDeviceProperties2(device, &read);
        return features.graphicsPipelineLibrary == VK_TRUE && properties.graphicsPipelineLibraryFastLinking == VK_TRUE;
    }

    /// The device orders fragment stores per pixel.
    bool pixelInterlock(VkPhysicalDevice device, const DeviceDescription& description)
    {
        if (std::ranges::find(description.mExtensions, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME)
            == description.mExtensions.end())
            return false;
        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query.pNext = &features;
        vkGetPhysicalDeviceFeatures2(device, &query);
        return features.fragmentShaderPixelInterlock == VK_TRUE;
    }

    bool extendedDynamicState(VkPhysicalDevice device, const DeviceDescription& description)
    {
        if (std::ranges::find(description.mExtensions, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)
            == description.mExtensions.end())
            return false;
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query.pNext = &features;
        vkGetPhysicalDeviceFeatures2(device, &query);
        return features.extendedDynamicState == VK_TRUE;
    }

    bool helperDemote(VkPhysicalDevice device, const DeviceDescription& description)
    {
        if (std::ranges::find(description.mExtensions, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME)
            == description.mExtensions.end())
            return false;
        VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query.pNext = &features;
        vkGetPhysicalDeviceFeatures2(device, &query);
        return features.shaderDemoteToHelperInvocation == VK_TRUE;
    }

    bool hasFeature(Entry entry, std::string_view name)
    {
        const auto features = requiredFeatures(entry);
        return std::ranges::any_of(features, [name](const FeatureRequirement& row) { return row.mName == name; });
    }

    /// What the probe reads from one device report.
    struct ReportedDevice
    {
        std::uint32_t mApiVersion = 0;
        DeviceFeatures mFeatures;
        DeviceLimits mLimits;
    };

    /// Radeon RX 580, AMD Windows driver 26.1.1.
    ReportedDevice radeonRx580()
    {
        ReportedDevice device;
        device.mApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 260);
        // A 1.3 driver leaves the 1.4 feature struct unread.
        for (bool DeviceFeatures::*member :
            { &DeviceFeatures::mMultiDrawIndirect, &DeviceFeatures::mDrawIndirectFirstInstance,
                &DeviceFeatures::mSamplerAnisotropy, &DeviceFeatures::mIndependentBlend,
                &DeviceFeatures::mFragmentStoresAndAtomics, &DeviceFeatures::mShaderClipDistance,
                &DeviceFeatures::mShaderDemoteToHelper, &DeviceFeatures::mShaderDrawParameters,
                &DeviceFeatures::mTimelineSemaphore, &DeviceFeatures::mBufferDeviceAddress,
                &DeviceFeatures::mSynchronization2, &DeviceFeatures::mDynamicRendering, &DeviceFeatures::mMaintenance4,
                &DeviceFeatures::mRuntimeDescriptorArray, &DeviceFeatures::mSampledImageNonUniform,
                &DeviceFeatures::mPartiallyBound, &DeviceFeatures::mVariableDescriptorCount,
                &DeviceFeatures::mSampledImageUpdateAfterBind, &DeviceFeatures::mUpdateUnusedWhilePending,
                &DeviceFeatures::mStorageImageDynamicIndexing, &DeviceFeatures::mSampledImageDynamicIndexing,
                &DeviceFeatures::mDrawIndirectCount, &DeviceFeatures::mFillModeNonSolid, &DeviceFeatures::mDepthClamp,
                &DeviceFeatures::mShaderInt64, &DeviceFeatures::mBufferInt64Atomics })
            device.mFeatures.*member = true;

        DeviceLimits& limits = device.mLimits;
        for (std::uint32_t DeviceLimits::*member :
            { &DeviceLimits::mStageUniformBuffers, &DeviceLimits::mStageStorageBuffers, &DeviceLimits::mStageSamplers,
                &DeviceLimits::mStageSampledImages, &DeviceLimits::mStageStorageImages, &DeviceLimits::mStageResources,
                &DeviceLimits::mSetUniformBuffers, &DeviceLimits::mSetStorageBuffers, &DeviceLimits::mSetSamplers,
                &DeviceLimits::mSetSampledImages, &DeviceLimits::mSetStorageImages,
                &DeviceLimits::mAfterBindStageSamplers, &DeviceLimits::mAfterBindStageSampledImages,
                &DeviceLimits::mAfterBindStageResources, &DeviceLimits::mAfterBindSetSamplers,
                &DeviceLimits::mAfterBindSetSampledImages, &DeviceLimits::mAfterBindPoolDescriptors })
            limits.*member = 4294967295u;
        limits.mPushConstantsSize = 128;
        limits.mComputeInvocations = 1024;
        limits.mComputeSizeX = 1024;
        limits.mBoundSets = 32;
        limits.mVertexOutputComponents = 128;
        limits.mFragmentInputComponents = 128;
        limits.mColorAttachments = 8;
        limits.mFragmentOutputAttachments = 8;
        limits.mPushDescriptors = 32;
        return device;
    }

    /// Adreno 830, Qualcomm driver 512.800.80, gpuinfo.org report 52024.
    ReportedDevice adreno830()
    {
        ReportedDevice device;
        device.mApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 284);
        // A 1.3 driver leaves the 1.4 feature struct unread.
        for (bool DeviceFeatures::*member :
            { &DeviceFeatures::mMultiDrawIndirect, &DeviceFeatures::mDrawIndirectFirstInstance,
                &DeviceFeatures::mSamplerAnisotropy, &DeviceFeatures::mIndependentBlend,
                &DeviceFeatures::mFragmentStoresAndAtomics, &DeviceFeatures::mShaderClipDistance,
                &DeviceFeatures::mShaderDemoteToHelper, &DeviceFeatures::mShaderDrawParameters,
                &DeviceFeatures::mTimelineSemaphore, &DeviceFeatures::mBufferDeviceAddress,
                &DeviceFeatures::mSynchronization2, &DeviceFeatures::mDynamicRendering, &DeviceFeatures::mMaintenance4,
                &DeviceFeatures::mRuntimeDescriptorArray, &DeviceFeatures::mSampledImageNonUniform,
                &DeviceFeatures::mPartiallyBound, &DeviceFeatures::mVariableDescriptorCount,
                &DeviceFeatures::mSampledImageUpdateAfterBind, &DeviceFeatures::mUpdateUnusedWhilePending,
                &DeviceFeatures::mStorageImageDynamicIndexing, &DeviceFeatures::mSampledImageDynamicIndexing,
                &DeviceFeatures::mDrawIndirectCount, &DeviceFeatures::mFillModeNonSolid, &DeviceFeatures::mDepthClamp,
                &DeviceFeatures::mShaderInt64, &DeviceFeatures::mBufferInt64Atomics })
            device.mFeatures.*member = true;

        DeviceLimits& limits = device.mLimits;
        for (std::uint32_t DeviceLimits::*member :
            { &DeviceLimits::mStageUniformBuffers, &DeviceLimits::mStageStorageBuffers, &DeviceLimits::mStageSamplers,
                &DeviceLimits::mStageSampledImages, &DeviceLimits::mStageStorageImages,
                &DeviceLimits::mSetUniformBuffers, &DeviceLimits::mSetStorageBuffers, &DeviceLimits::mSetSamplers,
                &DeviceLimits::mSetSampledImages, &DeviceLimits::mSetStorageImages,
                &DeviceLimits::mAfterBindStageSamplers, &DeviceLimits::mAfterBindStageSampledImages,
                &DeviceLimits::mAfterBindSetSamplers, &DeviceLimits::mAfterBindSetSampledImages })
            limits.*member = 16777216;
        limits.mStageResources = 50331648;
        limits.mAfterBindStageResources = 50331648;
        limits.mAfterBindPoolDescriptors = 83886088;
        limits.mPushConstantsSize = 256;
        limits.mComputeInvocations = 1024;
        limits.mComputeSizeX = 1024;
        limits.mBoundSets = 7;
        limits.mVertexOutputComponents = 128;
        limits.mFragmentInputComponents = 112;
        limits.mColorAttachments = 8;
        limits.mFragmentOutputAttachments = 8;
        limits.mPushDescriptors = 32;
        return device;
    }

    /// Adreno 830, Turnip from Mesa 26.1.0-devel, gpuinfo.org report 47558.
    ReportedDevice adreno830OnTurnip()
    {
        ReportedDevice device = adreno830();
        device.mApiVersion = VK_MAKE_API_VERSION(0, 1, 4, 346);
        for (bool DeviceFeatures::*member : { &DeviceFeatures::mMaintenance5, &DeviceFeatures::mPushDescriptor,
                 &DeviceFeatures::mHostImageCopy, &DeviceFeatures::mLocalRead, &DeviceFeatures::mVertexDivisor })
            device.mFeatures.*member = true;
        device.mLimits.mStageResources = 16777216;
        device.mLimits.mAfterBindStageResources = 16777216;
        device.mLimits.mAfterBindPoolDescriptors = 16777216;
        // Turnip since Mesa 42694cb110 reports 128.
        device.mLimits.mFragmentInputComponents = 124;
        return device;
    }

    std::vector<std::string> missingFor(Entry entry, const ReportedDevice& device)
    {
        return missingRequirements(entry, device.mApiVersion, device.mFeatures, device.mLimits);
    }

    TEST(VulkanDeviceRequirements, admits_an_adreno_830_on_turnip)
    {
        const ReportedDevice device = adreno830OnTurnip();
        for (const Entry entry : { Entry::Vulkan14, Entry::Vulkan13, Entry::Vulkan12 })
            EXPECT_EQ(missingFor(entry, device), std::vector<std::string>{}) << entryName(entry);
    }

    TEST(VulkanDeviceRequirements, admits_an_adreno_830_on_the_qualcomm_driver)
    {
        const ReportedDevice device = adreno830();
        EXPECT_EQ(missingFor(Entry::Vulkan13, device), std::vector<std::string>{});
        EXPECT_EQ(missingFor(Entry::Vulkan12, device), std::vector<std::string>{});
    }

    TEST(VulkanDeviceRequirements, admits_an_rx_580_to_1_3_and_1_2)
    {
        const ReportedDevice device = radeonRx580();
        EXPECT_EQ(missingFor(Entry::Vulkan13, device), std::vector<std::string>{});
        EXPECT_EQ(missingFor(Entry::Vulkan12, device), std::vector<std::string>{});
    }

    TEST(VulkanDeviceRequirements, refuses_an_rx_580_1_4_by_what_it_reports)
    {
        const ReportedDevice device = radeonRx580();
        const std::vector<std::string> refused{ "vulkan 1.4", "maxPushConstantsSize 256 (has 128)" };
        EXPECT_EQ(missingFor(Entry::Vulkan14, device), refused);

        // A 1.4 device reports the rows it lacks.
        ReportedDevice newer = device;
        newer.mApiVersion = VK_API_VERSION_1_4;
        newer.mLimits.mPushConstantsSize = 256;
        const std::vector<std::string> rows{ "maintenance5", "pushDescriptor", "dynamicRenderingLocalRead",
            "vertexAttributeInstanceRateDivisor" };
        EXPECT_EQ(missingFor(Entry::Vulkan14, newer), rows);
    }

    TEST(VulkanEntry, reports_vulkan_1_2)
    {
        EXPECT_EQ(entryVersion(Entry::Vulkan12), VK_API_VERSION_1_2);
        EXPECT_EQ(entryName(Entry::Vulkan12), "vulkan 1.2");
    }

    TEST(VulkanDeviceLimits, refuses_one_below_each_row_by_name)
    {
        for (const Entry entry : { Entry::Vulkan14, Entry::Vulkan13, Entry::Vulkan12 })
        {
            DeviceLimits floor;
            for (const LimitRequirement& row : requiredLimits(entry))
                floor.*row.mMember = row.mMinimum;
            EXPECT_TRUE(missingLimits(entry, floor).empty());
            for (const LimitRequirement& row : requiredLimits(entry))
            {
                DeviceLimits below = floor;
                below.*row.mMember = row.mMinimum - 1;
                const std::vector<std::string> expected{ std::format(
                    "{} {} (has {})", row.mName, row.mMinimum, row.mMinimum - 1) };
                EXPECT_EQ(missingLimits(entry, below), expected);
            }
        }
    }

    TEST(VulkanDeviceLimits, reserves_the_frame_layouts_beside_the_image_array)
    {
        DeviceLimits floor;
        for (const LimitRequirement& row : requiredLimits(Entry::Vulkan13))
            floor.*row.mMember = row.mMinimum;
        const LayoutNeeds needs = layoutNeeds();
        EXPECT_EQ(imageArrayCapacity(floor), floor.mAfterBindStageResources - needs.mStageResources);

        for (std::uint32_t DeviceLimits::*member :
            { &DeviceLimits::mAfterBindStageSamplers, &DeviceLimits::mAfterBindStageSampledImages,
                &DeviceLimits::mAfterBindStageResources, &DeviceLimits::mAfterBindSetSamplers,
                &DeviceLimits::mAfterBindSetSampledImages, &DeviceLimits::mAfterBindPoolDescriptors })
            floor.*member = 1u << 20;
        EXPECT_EQ(imageArrayCapacity(floor), 65536u);
    }

    TEST(VulkanDeviceLimits, keeps_promoted_features_off_the_1_3_list)
    {
        for (const FeatureRequirement& requirement : requiredFeatures(Entry::Vulkan13))
            for (const std::string_view promoted : { "maintenance5", "pushDescriptor", "hostImageCopy",
                     "dynamicRenderingLocalRead", "vertexAttributeInstanceRateDivisor" })
                EXPECT_NE(requirement.mName, promoted);
    }

    TEST(VulkanDeviceFeatures, keeps_1_2_core)
    {
        for (const std::string_view required : { "timelineSemaphore", "bufferDeviceAddress", "runtimeDescriptorArray",
                 "shaderSampledImageArrayNonUniformIndexing" })
            EXPECT_TRUE(hasFeature(Entry::Vulkan12, required)) << required;
        for (const std::string_view fallback :
            { "synchronization2", "dynamicRendering", "maintenance4", "shaderDemoteToHelperInvocation", "maintenance5",
                "pushDescriptor", "dynamicRenderingLocalRead", "vertexAttributeInstanceRateDivisor" })
            EXPECT_FALSE(hasFeature(Entry::Vulkan12, fallback)) << fallback;
    }

    TEST(VulkanDevice, creates_an_instance)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mInstance == nullptr)
            GTEST_SKIP() << vulkan.mError;
        EXPECT_NE(vulkan.mInstance->handle(), VK_NULL_HANDLE);
        EXPECT_TRUE(vulkan.mInstance->debugUtils());
        std::uint32_t count = 0;
        ASSERT_EQ(vkEnumerateInstanceLayerProperties(&count, nullptr), VK_SUCCESS);
        std::vector<VkLayerProperties> layers(count);
        ASSERT_EQ(vkEnumerateInstanceLayerProperties(&count, layers.data()), VK_SUCCESS);
        const bool installed = std::any_of(layers.begin(), layers.end(), [](const VkLayerProperties& layer) {
            return std::string_view(layer.layerName) == "VK_LAYER_KHRONOS_validation";
        });
        // Without the layer the instance runs unvalidated.
        EXPECT_EQ(vulkan.mInstance->validation(), installed);
    }

    TEST(VulkanDevice, reports_a_lost_device_once)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        // Its own device: the report is once per device.
        Device device(*vulkan.mInstance);
        int calls = 0;
        device.setLostCallback([&] { ++calls; });
        EXPECT_FALSE(device.checkLost(VK_SUCCESS));
        EXPECT_TRUE(device.checkLost(VK_ERROR_DEVICE_LOST));
        EXPECT_TRUE(device.checkLost(VK_ERROR_DEVICE_LOST));
        EXPECT_EQ(calls, 1);
    }

    TEST(VulkanDevice, reads_the_memory_budget_per_heap)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        const bool budget = vulkan.mDevice->caps().mBudgetExtension;
        const std::vector<MemoryHeapInfo> heaps = memoryHeaps(vulkan.mDevice->physical(), budget);
        ASSERT_FALSE(heaps.empty());
        bool local = false;
        for (const MemoryHeapInfo& heap : heaps)
        {
            if ((heap.mFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0)
                continue;
            local = true;
            EXPECT_GT(heap.mSize, 0u);
            if (budget)
            {
                EXPECT_GT(heap.mBudget, 0u);
            }
        }
        EXPECT_TRUE(local);
    }

    TEST(VulkanDevice, lists_physical_devices)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mInstance == nullptr)
            GTEST_SKIP() << vulkan.mError;
        EXPECT_FALSE(vulkan.mInstance->devices().empty());
    }

    TEST(VulkanDevice, meets_the_requirements_of_1_4)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan14);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const DeviceProbe probe = probeDevice(*vulkan.mInstance, vulkan.mDevice->physical(), VK_NULL_HANDLE);
        RecordProperty("requirements", requirementTable(Entry::Vulkan14, probe));
        RecordProperty("caps", vulkan.mDevice->describe());
        EXPECT_TRUE(probe.mMissing.empty()) << probe.mMissing.front();
        EXPECT_EQ(vulkan.mDevice->caps().mEntry, Entry::Vulkan14);
        EXPECT_TRUE(vulkan.mDevice->caps().mDynamicRendering);
        EXPECT_TRUE(vulkan.mDevice->caps().mSynchronization2);
        EXPECT_TRUE(vulkan.mDevice->caps().mCopyCommands2);
        EXPECT_TRUE(vulkan.mDevice->caps().mMaintenance4);
        // The memory budget can shrink the descriptor table.
        EXPECT_GE(vulkan.mDevice->caps().mSet1Capacity, 1024u);
        EXPECT_LE(vulkan.mDevice->caps().mSet1Capacity, imageArrayCapacity(probe.mLimits));
        EXPECT_NE(vulkan.mDevice->allocator(), VK_NULL_HANDLE);
        EXPECT_GT(vulkan.mDevice->caps().mBudget, 0u);
    }

    TEST(VulkanDevice, meets_the_requirements_of_1_3)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan13);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const DeviceProbe probe = probeDevice(*vulkan.mInstance, vulkan.mDevice->physical(), VK_NULL_HANDLE);
        RecordProperty("requirements", requirementTable(Entry::Vulkan13, probe));
        RecordProperty("caps", vulkan.mDevice->describe());
        EXPECT_TRUE(probe.mMissing.empty()) << probe.mMissing.front();
        const VulkanCaps& caps = vulkan.mDevice->caps();
        EXPECT_EQ(caps.mEntry, Entry::Vulkan13);
        // Pooled sets and staging, even where the driver offers more.
        EXPECT_FALSE(caps.mPushDescriptor);
        EXPECT_FALSE(caps.mHostImageCopy);
        EXPECT_FALSE(caps.mLocalRead);
        EXPECT_FALSE(caps.mVertexDivisor);
        EXPECT_FALSE(caps.mMaintenance5);
        const std::vector<std::string>& enabled = vulkan.mDevice->enabledExtensions();
        for (const std::string_view promoted : { VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
                 VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME,
                 VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME })
            EXPECT_EQ(std::find(enabled.begin(), enabled.end(), promoted), enabled.end()) << promoted;
        EXPECT_TRUE(vulkan.mDevice->caps().mDynamicRendering);
        EXPECT_TRUE(vulkan.mDevice->caps().mSynchronization2);
        EXPECT_TRUE(vulkan.mDevice->caps().mCopyCommands2);
        EXPECT_TRUE(vulkan.mDevice->caps().mMaintenance4);
    }

    TEST(VulkanDevice, uses_1_2_fallback_caps)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const DeviceProbe probe = probeDevice(*vulkan.mInstance, vulkan.mDevice->physical(), VK_NULL_HANDLE);
        RecordProperty("requirements", requirementTable(Entry::Vulkan12, probe));
        RecordProperty("caps", vulkan.mDevice->describe());
        EXPECT_TRUE(probe.mMissing.empty()) << (probe.mMissing.empty() ? "" : probe.mMissing.front());
        EXPECT_EQ(vulkan.mDevice->caps().mEntry, Entry::Vulkan12);
        EXPECT_FALSE(vulkan.mDevice->caps().mDynamicRendering);
        EXPECT_FALSE(vulkan.mDevice->caps().mSynchronization2);
        EXPECT_FALSE(vulkan.mDevice->caps().mCopyCommands2);
        EXPECT_FALSE(vulkan.mDevice->caps().mMaintenance4);
        EXPECT_FALSE(vulkan.mDevice->caps().mPushDescriptor);
        EXPECT_FALSE(vulkan.mDevice->caps().mHostImageCopy);
        EXPECT_FALSE(vulkan.mDevice->caps().mMaintenance5);
        EXPECT_FALSE(vulkan.mDevice->caps().mLocalRead);
        EXPECT_FALSE(vulkan.mDevice->caps().mVertexDivisor);
        EXPECT_FALSE(vulkan.mDevice->caps().mCalibratedTimestamps);
        EXPECT_FALSE(vulkan.mDevice->caps().mDeviceFault);
        EXPECT_FALSE(vulkan.mDevice->caps().mCheckpoints);
        EXPECT_FALSE(vulkan.mDevice->caps().mBufferMarker);
        EXPECT_FALSE(vulkan.mDevice->caps().mToolingInfo);
        EXPECT_FALSE(vulkan.mDevice->caps().mAddressBinding);
        EXPECT_GT(vulkan.mDevice->caps().mBudget, 0u);
        const DeviceDescription description = vulkan.mInstance->describe(vulkan.mDevice->index());
        const bool portability
            = std::ranges::find(description.mExtensions, "VK_KHR_portability_subset") != description.mExtensions.end();
        const bool budget = std::ranges::find(description.mExtensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)
            != description.mExtensions.end();
        EXPECT_EQ(vulkan.mDevice->caps().mPortabilitySubset, portability);
        // Render passes link the libraries on this entry too.
        const bool libraries = pipelineLibraries(vulkan.mDevice->physical(), description);
        EXPECT_EQ(vulkan.mDevice->caps().mPipelineLibrary, libraries);
        // Layer stores keep occluded samples out with it.
        const bool coverage = std::ranges::find(description.mExtensions, VK_EXT_POST_DEPTH_COVERAGE_EXTENSION_NAME)
            != description.mExtensions.end();
        EXPECT_EQ(vulkan.mDevice->caps().mPostDepthCoverage, coverage);
        // Layer insertion orders its stores with it.
        const bool interlock = pixelInterlock(vulkan.mDevice->physical(), description);
        EXPECT_EQ(vulkan.mDevice->caps().mPixelInterlock, interlock);
        // Draws set the winding where the extension allows.
        const bool winding = extendedDynamicState(vulkan.mDevice->physical(), description);
        EXPECT_EQ(vulkan.mDevice->caps().mDynamicFrontFace, winding);
        // Front particle twins demote dropped texels with it.
        const bool demote = helperDemote(vulkan.mDevice->physical(), description);
        EXPECT_EQ(vulkan.mDevice->caps().mHelperDemote, demote);
        const std::size_t expected = (portability ? 1u : 0u) + (budget ? 1u : 0u) + (libraries ? 2u : 0u)
            + (coverage ? 1u : 0u) + (interlock ? 1u : 0u) + (winding ? 1u : 0u) + (demote ? 1u : 0u);
        EXPECT_EQ(probe.mExtensions.size(), expected);
        EXPECT_EQ(vulkan.mDevice->enabledExtensions().size(), expected);
        // Budget, libraries, coverage, interlock, winding and demote are optional.
        const auto allowed = [](std::string_view extension) {
            return extension == "VK_KHR_portability_subset" || extension == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME
                || extension == VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME
                || extension == VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME
                || extension == VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME
                || extension == VK_EXT_POST_DEPTH_COVERAGE_EXTENSION_NAME
                || extension == VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME
                || extension == VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME;
        };
        for (const std::string_view extension : probe.mExtensions)
            EXPECT_TRUE(allowed(extension)) << extension;
        for (const std::string& extension : vulkan.mDevice->enabledExtensions())
            EXPECT_TRUE(allowed(extension)) << extension;
    }

    /// The value a device description prints for one cap.
    std::string capValue(const std::string& text, std::string_view name)
    {
        const std::string key = std::format("\n  {:<28}", name);
        const std::size_t at = text.find(key);
        if (at == std::string::npos)
            return {};
        const std::size_t begin = at + key.size();
        return text.substr(begin, text.find('\n', begin) - begin);
    }

    TEST(VulkanDevice, names_caps_an_older_entry_leaves_off)
    {
        TestingVulkan::Shared& older = TestingVulkan::shared(Entry::Vulkan12);
        if (older.mDevice == nullptr)
            GTEST_SKIP() << older.mError;
        const DeviceDescription description = older.mInstance->describe(older.mDevice->index());
        if (description.mApiVersion < VK_API_VERSION_1_3)
            GTEST_SKIP() << "The device reports Vulkan 1.2";

        // Core in 1.3, so the entry turned them off.
        const std::string text = older.mDevice->describe();
        EXPECT_EQ(capValue(text, "dynamic rendering"), "false, device has it") << text;
        EXPECT_EQ(capValue(text, "synchronization2"), "false, device has it") << text;
        EXPECT_EQ(capValue(text, "draw indirect count"), "true") << text;

        TestingVulkan::Shared& newer = TestingVulkan::shared(Entry::Vulkan13);
        if (newer.mDevice == nullptr
            || std::ranges::find(description.mExtensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
                == description.mExtensions.end())
            return;
        EXPECT_EQ(capValue(newer.mDevice->describe(), "push descriptor"), "false, device has it");
    }

    TEST(VulkanDevice, reads_the_heap_budget)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const DeviceDescription description = vulkan.mInstance->describe(vulkan.mDevice->index());
        const bool offered = std::ranges::find(description.mExtensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)
            != description.mExtensions.end();
        EXPECT_EQ(vulkan.mDevice->caps().mBudgetExtension, offered);
        EXPECT_EQ(description.mBudgetKnown, offered);
        // Textures and the mesh pool scale with this.
        VkDeviceSize largest = 0;
        VkDeviceSize size = 0;
        VkDeviceSize total = 0;
        for (const MemoryHeapInfo& heap : description.mHeaps)
            if ((heap.mFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
            {
                largest = std::max(largest, heap.mSize);
                size += heap.mSize;
                total += heap.mBudget;
            }
        const VulkanCaps& caps = vulkan.mDevice->caps();
        EXPECT_EQ(caps.mBudget, plannedBudget(caps.mHeapBudget, Misc::getPhysicalMemoryBytes(), caps.mDiscrete));
        if (!offered)
        {
            EXPECT_EQ(caps.mHeapBudget, largest / 4 * 3);
            return;
        }
        // Other processes move readings; heap sizes bound each one.
        EXPECT_GT(total, VkDeviceSize{ 0 });
        EXPECT_LE(total, size);
        EXPECT_GT(caps.mHeapBudget, VkDeviceSize{ 0 });
        EXPECT_LE(caps.mHeapBudget, size);
        // A reading, not the fallback.
        EXPECT_NE(caps.mHeapBudget, largest / 4 * 3);
    }

    constexpr VkDeviceSize sMib = VkDeviceSize{ 1 } << 20;
    constexpr VkDeviceSize sGib = VkDeviceSize{ 1 } << 30;

    VkPhysicalDeviceMemoryProperties heapLayout(std::initializer_list<VkMemoryHeap> heaps)
    {
        VkPhysicalDeviceMemoryProperties memory{};
        for (const VkMemoryHeap& heap : heaps)
            memory.memoryHeaps[memory.memoryHeapCount++] = heap;
        return memory;
    }

    TEST(VulkanDevice, sizes_image_slots_by_heap)
    {
        // The RX 9060 XT; its budget moved between launches.
        const VkPhysicalDeviceMemoryProperties radeon
            = heapLayout({ { 16005 * sMib, 0 }, { 16304 * sMib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT } });
        EXPECT_EQ(localHeapSize(radeon), 16304 * sMib);
        EXPECT_EQ(set1ImageSlots(16304 * sMib), 65216u);
        EXPECT_EQ(set1ImageSlots(24 * sGib), 65536u);
        EXPECT_EQ(set1ImageSlots(2 * sGib), 8192u);
        EXPECT_EQ(set1ImageSlots(64 * sMib), 1024u);
    }

    TEST(VulkanDevice, keeps_discrete_budgets)
    {
        // The 4090: VRAM, host memory, the BAR window.
        const VkPhysicalDeviceMemoryProperties rtx = heapLayout({ { 24 * sGib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT },
            { 32 * sGib, 0 }, { 256 * sMib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT } });
        const std::vector<VkDeviceSize> rtxReadings{ 22712 * sMib, 30 * sGib, 240 * sMib };
        EXPECT_EQ(heapBudget(rtx, rtxReadings), 22952 * sMib);
        EXPECT_EQ(plannedBudget(22952 * sMib, 64 * sGib, true), 22952 * sMib);
        // The R9 290X reads 3461 MiB.
        EXPECT_EQ(plannedBudget(3461 * sMib, 16 * sGib, true), 3461 * sMib);
        // A 2 GiB card on an 8 GiB laptop.
        EXPECT_EQ(plannedBudget(1800 * sMib, 8 * sGib, true), 1800 * sMib);
        EXPECT_EQ(plannedBudget(1800 * sMib, 4 * sGib, true), 1800 * sMib);
    }

    TEST(VulkanDevice, shares_ram_on_integrated_devices)
    {
        // The Steam Deck: RADV reports two thirds as device-local.
        const VkPhysicalDeviceMemoryProperties deck
            = heapLayout({ { 2816 * sMib, 0 }, { 5632 * sMib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT } });
        const std::vector<VkDeviceSize> deckReadings{ 2 * sGib, 4800 * sMib };
        const VkDeviceSize heap = heapBudget(deck, deckReadings);
        EXPECT_EQ(heap, 4800 * sMib);
        const VkDeviceSize deckRam = 14848 * sMib;
        EXPECT_EQ(plannedBudget(heap, deckRam, false), deckRam / 4);
        // An 8 GiB laptop: a quarter of the visible RAM.
        EXPECT_EQ(plannedBudget(5 * sGib, 7500 * sMib, false), 1875 * sMib);
        // A heap below the share stays the limit.
        EXPECT_EQ(plannedBudget(1 * sGib, 16 * sGib, false), 1 * sGib);
        // Unknown RAM keeps the heap reading.
        EXPECT_EQ(plannedBudget(heap, 0, false), heap);
    }

    TEST(VulkanDevice, budgets_without_the_extension)
    {
        const VkPhysicalDeviceMemoryProperties card = heapLayout({ { 4 * sGib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT },
            { 16 * sGib, 0 }, { 256 * sMib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT } });
        EXPECT_EQ(heapBudget(card, {}), 3 * sGib);
        EXPECT_EQ(plannedBudget(heapBudget(card, {}), 8 * sGib, true), 3 * sGib);
        // Readings of zero count as none.
        const std::vector<VkDeviceSize> zeros(3, 0);
        EXPECT_EQ(heapBudget(card, zeros), 3 * sGib);
        const VkPhysicalDeviceMemoryProperties deck
            = heapLayout({ { 2816 * sMib, 0 }, { 5632 * sMib, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT } });
        EXPECT_EQ(heapBudget(deck, {}), 4224 * sMib);
        EXPECT_EQ(plannedBudget(heapBudget(deck, {}), 14848 * sMib, false), 3712 * sMib);
    }

    TEST(VulkanDevice, picks_one_device_for_both)
    {
        TestingVulkan::Shared& newer = TestingVulkan::shared(Entry::Vulkan14);
        TestingVulkan::Shared& older = TestingVulkan::shared(Entry::Vulkan13);
        if (newer.mDevice == nullptr || older.mDevice == nullptr)
            GTEST_SKIP() << "One entry has no device here";
        EXPECT_EQ(newer.mDevice->index(), older.mDevice->index());
    }

    TEST(VulkanDevice, falls_back_from_a_bad_index)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const int previous = Settings::video().mVulkanDevice.get();
        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Warning;
        Settings::video().mVulkanDevice.set(999);
        testing::internal::CaptureStdout();
        const Device device(*vulkan.mInstance);
        const std::string logged = testing::internal::GetCapturedStdout();
        Settings::video().mVulkanDevice.set(previous);
        Log::sMinDebugLevel = level;

        EXPECT_EQ(device.index(), vulkan.mDevice->index());
        EXPECT_NE(logged.find("Vulkan device 999 is unusable"), std::string::npos) << logged;
    }

    TEST(VulkanDevice, halves_a_sample_count_until_supported)
    {
        constexpr VkSampleCountFlags nvidia
            = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
        constexpr VkSampleCountFlags lavapipe = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
        EXPECT_EQ(sampleCount(16, nvidia), VK_SAMPLE_COUNT_8_BIT);
        EXPECT_EQ(sampleCount(8, nvidia), VK_SAMPLE_COUNT_8_BIT);
        EXPECT_EQ(sampleCount(6, nvidia), VK_SAMPLE_COUNT_4_BIT);
        EXPECT_EQ(sampleCount(2, lavapipe), VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(sampleCount(1, nvidia), VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(sampleCount(0, nvidia), VK_SAMPLE_COUNT_1_BIT);
    }

    TEST(VulkanDevice, clamps_a_requested_16_with_one_line)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const int previous = Settings::video().mAntialiasing.get();
        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Warning;
        Settings::video().mAntialiasing.set(16);
        testing::internal::CaptureStdout();
        const Device device(*vulkan.mInstance);
        const std::string logged = testing::internal::GetCapturedStdout();
        Settings::video().mAntialiasing.set(previous);
        Log::sMinDebugLevel = level;

        const VkSampleCountFlags supported = device.caps().mSampleCounts;
        VkSampleCountFlagBits largest = VK_SAMPLE_COUNT_1_BIT;
        for (unsigned count = 1; count <= VK_SAMPLE_COUNT_16_BIT; count *= 2)
            if ((supported & count) != 0)
                largest = static_cast<VkSampleCountFlagBits>(count);
        ASSERT_LT(largest, VK_SAMPLE_COUNT_16_BIT) << "This device takes 16 samples";
        EXPECT_EQ(device.caps().mSamples, largest);
        std::size_t lines = 0;
        for (std::size_t at = logged.find("is unsupported"); at != std::string::npos;
             at = logged.find("is unsupported", at + 1))
            ++lines;
        EXPECT_EQ(lines, 1u) << logged;
        const std::string line
            = std::format("Antialiasing 16x is unsupported, using {}x", static_cast<unsigned>(largest));
        EXPECT_NE(logged.find(line), std::string::npos) << logged;
    }

    TEST(VulkanDevice, describes_every_field)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const DeviceDescription description = vulkan.mInstance->describe(vulkan.mDevice->index());
        EXPECT_FALSE(description.mName.empty());
        EXPECT_FALSE(description.mDriverName.empty());
        EXPECT_FALSE(description.mDriverInfo.empty());
        EXPECT_FALSE(description.mConformance.empty());
        EXPECT_EQ(description.mPipelineCacheUuid.size(), VK_UUID_SIZE * 2);
        EXPECT_FALSE(description.mExtensions.empty());
        EXPECT_FALSE(description.mHeaps.empty());
        EXPECT_FALSE(description.mMemoryTypes.empty());
        EXPECT_NE(description.mVendorId, 0u);
        EXPECT_GE(description.mApiVersion, VK_API_VERSION_1_3);
        EXPECT_NE(description.mDriverId, VK_DRIVER_ID_MAX_ENUM);
    }
}
