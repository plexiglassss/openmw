#include "device.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <format>
#include <stdexcept>
#include <utility>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/misc/thread.hpp>
#include <components/settings/values.hpp>

#include <vulkan/vulkan_beta.h>

#include "breadcrumbs.hpp"
#include "commands.hpp"
#include "descriptors.hpp"

namespace Vulkan
{
    namespace
    {
        constexpr std::uint32_t sMaxSet1Images = 65536;

        constexpr const char* sPortabilitySubset = "VK_KHR_portability_subset";

        constexpr std::size_t sVulkan13Features = 4;

        constexpr std::size_t sVulkan14Features = 4;

        /// The core header names this type only in beta builds.
        constexpr auto sPortabilityFeaturesType = static_cast<VkStructureType>(1000163000);

        constexpr std::array sFeatures = {
            FeatureRequirement{ "multiDrawIndirect", &DeviceFeatures::mMultiDrawIndirect },
            FeatureRequirement{ "drawIndirectFirstInstance", &DeviceFeatures::mDrawIndirectFirstInstance },
            FeatureRequirement{ "samplerAnisotropy", &DeviceFeatures::mSamplerAnisotropy },
            FeatureRequirement{ "independentBlend", &DeviceFeatures::mIndependentBlend },
            FeatureRequirement{ "fragmentStoresAndAtomics", &DeviceFeatures::mFragmentStoresAndAtomics },
            FeatureRequirement{ "shaderClipDistance", &DeviceFeatures::mShaderClipDistance },
            FeatureRequirement{ "shaderDrawParameters", &DeviceFeatures::mShaderDrawParameters },
            FeatureRequirement{ "timelineSemaphore", &DeviceFeatures::mTimelineSemaphore },
            FeatureRequirement{ "bufferDeviceAddress", &DeviceFeatures::mBufferDeviceAddress },
            FeatureRequirement{ "runtimeDescriptorArray", &DeviceFeatures::mRuntimeDescriptorArray },
            FeatureRequirement{ "shaderSampledImageArrayNonUniformIndexing", &DeviceFeatures::mSampledImageNonUniform },
            FeatureRequirement{ "descriptorBindingPartiallyBound", &DeviceFeatures::mPartiallyBound },
            FeatureRequirement{ "descriptorBindingVariableDescriptorCount", &DeviceFeatures::mVariableDescriptorCount },
            FeatureRequirement{
                "descriptorBindingSampledImageUpdateAfterBind", &DeviceFeatures::mSampledImageUpdateAfterBind },
            FeatureRequirement{
                "descriptorBindingUpdateUnusedWhilePending", &DeviceFeatures::mUpdateUnusedWhilePending },
            FeatureRequirement{
                "shaderStorageImageArrayDynamicIndexing", &DeviceFeatures::mStorageImageDynamicIndexing },
            FeatureRequirement{
                "shaderSampledImageArrayDynamicIndexing", &DeviceFeatures::mSampledImageDynamicIndexing },
            FeatureRequirement{ "synchronization2", &DeviceFeatures::mSynchronization2 },
            FeatureRequirement{ "dynamicRendering", &DeviceFeatures::mDynamicRendering },
            FeatureRequirement{ "maintenance4", &DeviceFeatures::mMaintenance4 },
            FeatureRequirement{ "shaderDemoteToHelperInvocation", &DeviceFeatures::mShaderDemoteToHelper },
            FeatureRequirement{ "maintenance5", &DeviceFeatures::mMaintenance5 },
            FeatureRequirement{ "pushDescriptor", &DeviceFeatures::mPushDescriptor },
            FeatureRequirement{ "dynamicRenderingLocalRead", &DeviceFeatures::mLocalRead },
            FeatureRequirement{ "vertexAttributeInstanceRateDivisor", &DeviceFeatures::mVertexDivisor },
        };

        /// Components the widest program's varyings take, built-ins included.
        constexpr std::uint32_t sVertexOutputComponents = 110;
        constexpr std::uint32_t sFragmentInputComponents = 109;

        /// Main pass outputs the entries carry.
        constexpr std::uint32_t sColourOutputs = 4;

        /// The image array's floor, on every limit it counts against.
        constexpr std::uint32_t sImageArrayFloor = 16384;

        std::vector<LimitRequirement> limitRows(Entry entry)
        {
            const LayoutNeeds needs = layoutNeeds();
            std::vector<LimitRequirement> rows{
                { "maxPushConstantsSize", &DeviceLimits::mPushConstantsSize,
                    entry == Entry::Vulkan14 ? 256 : sPushBlockBytes },
                { "maxComputeWorkGroupInvocations", &DeviceLimits::mComputeInvocations, sComputeGroupLimit },
                { "maxComputeWorkGroupSize[0]", &DeviceLimits::mComputeSizeX, sComputeGroupLimit },
                { "maxBoundDescriptorSets", &DeviceLimits::mBoundSets, needs.mSets },
                { "maxPerStageDescriptorUniformBuffers", &DeviceLimits::mStageUniformBuffers,
                    needs.mStage.mUniformBuffers },
                { "maxPerStageDescriptorStorageBuffers", &DeviceLimits::mStageStorageBuffers,
                    needs.mStage.mStorageBuffers },
                { "maxPerStageDescriptorSamplers", &DeviceLimits::mStageSamplers, needs.mStage.mSamplers },
                { "maxPerStageDescriptorSampledImages", &DeviceLimits::mStageSampledImages,
                    needs.mStage.mSampledImages },
                { "maxPerStageDescriptorStorageImages", &DeviceLimits::mStageStorageImages,
                    needs.mStage.mStorageImages },
                { "maxPerStageResources", &DeviceLimits::mStageResources, needs.mStageResources },
                { "maxDescriptorSetUniformBuffers", &DeviceLimits::mSetUniformBuffers, needs.mLayout.mUniformBuffers },
                { "maxDescriptorSetStorageBuffers", &DeviceLimits::mSetStorageBuffers, needs.mLayout.mStorageBuffers },
                { "maxDescriptorSetSamplers", &DeviceLimits::mSetSamplers, needs.mLayout.mSamplers },
                { "maxDescriptorSetSampledImages", &DeviceLimits::mSetSampledImages, needs.mLayout.mSampledImages },
                { "maxDescriptorSetStorageImages", &DeviceLimits::mSetStorageImages, needs.mLayout.mStorageImages },
                { "maxPerStageDescriptorUpdateAfterBindSamplers", &DeviceLimits::mAfterBindStageSamplers,
                    sImageArrayFloor },
                { "maxPerStageDescriptorUpdateAfterBindSampledImages", &DeviceLimits::mAfterBindStageSampledImages,
                    sImageArrayFloor },
                { "maxPerStageUpdateAfterBindResources", &DeviceLimits::mAfterBindStageResources, sImageArrayFloor },
                { "maxDescriptorSetUpdateAfterBindSamplers", &DeviceLimits::mAfterBindSetSamplers, sImageArrayFloor },
                { "maxDescriptorSetUpdateAfterBindSampledImages", &DeviceLimits::mAfterBindSetSampledImages,
                    sImageArrayFloor },
                { "maxUpdateAfterBindDescriptorsInAllPools", &DeviceLimits::mAfterBindPoolDescriptors,
                    sImageArrayFloor },
                { "maxVertexOutputComponents", &DeviceLimits::mVertexOutputComponents, sVertexOutputComponents },
                { "maxFragmentInputComponents", &DeviceLimits::mFragmentInputComponents, sFragmentInputComponents },
                { "maxColorAttachments", &DeviceLimits::mColorAttachments, sColourOutputs },
                { "maxFragmentOutputAttachments", &DeviceLimits::mFragmentOutputAttachments, sColourOutputs },
            };
            // Older entries pool the pass set instead.
            if (entry == Entry::Vulkan14)
                rows.push_back({ "maxPushDescriptors", &DeviceLimits::mPushDescriptors, needs.mPassDescriptors });
            return rows;
        }

        std::vector<std::string> deviceExtensions(VkPhysicalDevice device)
        {
            std::uint32_t count = 0;
            vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
            std::vector<VkExtensionProperties> properties(count);
            vkEnumerateDeviceExtensionProperties(device, nullptr, &count, properties.data());
            std::vector<std::string> names;
            names.reserve(properties.size());
            for (const VkExtensionProperties& property : properties)
                names.emplace_back(property.extensionName);
            return names;
        }

        bool has(const std::vector<std::string>& names, std::string_view name)
        {
            return std::find(names.begin(), names.end(), name) != names.end();
        }

        template <class T>
        void* chainFeature(void* chain, T& structure, bool wanted)
        {
            if (!wanted)
                return chain;
            structure.pNext = chain;
            return &structure;
        }

        /// The extension's feature, for the 1.2 entry.
        bool extendedDynamicState(VkPhysicalDevice device)
        {
            VkPhysicalDeviceExtendedDynamicStateFeaturesEXT features{};
            features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
            VkPhysicalDeviceFeatures2 query{};
            query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            query.pNext = &features;
            vkGetPhysicalDeviceFeatures2(device, &query);
            return features.extendedDynamicState == VK_TRUE;
        }

        /// The feature, and links that skip a full compile.
        bool pipelineLibraries(VkPhysicalDevice device)
        {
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
            return features.graphicsPipelineLibrary == VK_TRUE
                && properties.graphicsPipelineLibraryFastLinking == VK_TRUE;
        }

        /// Gen9 PCI IDs from Mesa's iris table.
        bool intelGen9(std::uint32_t id)
        {
            constexpr std::array<std::uint32_t, 9> others{ 0x0a84, 0x1a84, 0x1a85, 0x5a84, 0x5a85, 0x3184, 0x3185,
                0x87c0, 0x87ca };
            const std::uint32_t family = id >> 8;
            return family == 0x19 || family == 0x3e || family == 0x59 || family == 0x9b
                || std::ranges::find(others, id) != others.end();
        }

        std::optional<std::uint32_t> pickQueueFamily(VkPhysicalDevice device, VkSurfaceKHR surface)
        {
            std::uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
            constexpr VkQueueFlags wanted = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            for (std::uint32_t family = 0; family < count; ++family)
            {
                if ((families[family].queueFlags & wanted) != wanted)
                    continue;
                if (surface != VK_NULL_HANDLE)
                {
                    VkBool32 present = VK_FALSE;
                    vkGetPhysicalDeviceSurfaceSupportKHR(device, family, surface, &present);
                    if (present != VK_TRUE)
                        continue;
                }
                return family;
            }
            return std::nullopt;
        }

        VkDeviceSize localHeapBudget(VkPhysicalDevice device, bool extension)
        {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
            budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
            VkPhysicalDeviceMemoryProperties2 memory{};
            memory.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            if (extension)
                memory.pNext = &budget;
            vkGetPhysicalDeviceMemoryProperties2(device, &memory);
            const std::span<const VkDeviceSize> readings(budget.heapBudget, memory.memoryProperties.memoryHeapCount);
            return heapBudget(memory.memoryProperties, extension ? readings : std::span<const VkDeviceSize>());
        }

        std::string missingList(const DeviceProbe& probe)
        {
            std::string text;
            for (const std::string& name : probe.mMissing)
                text += (text.empty() ? "" : ", ") + name;
            return text;
        }

        unsigned typeRank(VkPhysicalDeviceType type)
        {
            switch (type)
            {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                    return 0;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                    return 1;
                default:
                    return 2;
            }
        }

        std::string readFault(VkDevice device, const Instance& instance)
        {
            const auto getInfo = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
                vkGetInstanceProcAddr(instance.handle(), "vkGetDeviceFaultInfoEXT"));
            if (getInfo == nullptr)
                return {};

            VkDeviceFaultCountsEXT counts{};
            counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
            if (getInfo(device, &counts, nullptr) != VK_SUCCESS)
                return {};

            std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{};
            info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
            info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
            info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
            counts.vendorBinarySize = 0;
            if (getInfo(device, &counts, &info) != VK_SUCCESS)
                return {};

            std::string text = info.description;
            for (const VkDeviceFaultVendorInfoEXT& vendor : vendors)
                text
                    += std::format("; {} ({}, {})", vendor.description, vendor.vendorFaultCode, vendor.vendorFaultData);
            for (const VkDeviceFaultAddressInfoEXT& address : addresses)
            {
                text += std::format(
                    "; address {:#x} type {}", address.reportedAddress, static_cast<int>(address.addressType));
                const std::string owner
                    = instance.addresses() != nullptr ? instance.addresses()->describe(address.reportedAddress) : "";
                if (!owner.empty())
                    text += " in " + owner;
            }
            return text;
        }
    }

#ifndef NDEBUG
    namespace
    {
        // The pipeline this thread must name before its next.
        thread_local std::uint64_t sUnnamed = 0;
    }
#endif

    std::span<const FeatureRequirement> requiredFeatures(Entry entry)
    {
        std::size_t count = sFeatures.size();
        if (entry != Entry::Vulkan14)
            count -= sVulkan14Features;
        if (entry == Entry::Vulkan12)
            count -= sVulkan13Features;
        return std::span<const FeatureRequirement>(sFeatures.data(), count);
    }

    std::span<const LimitRequirement> requiredLimits(Entry entry)
    {
        static const std::vector<LimitRequirement> newer = limitRows(Entry::Vulkan14);
        static const std::vector<LimitRequirement> older = limitRows(Entry::Vulkan13);
        return entry == Entry::Vulkan14 ? newer : older;
    }

    std::vector<std::string> missingLimits(Entry entry, const DeviceLimits& limits)
    {
        std::vector<std::string> missing;
        for (const LimitRequirement& requirement : requiredLimits(entry))
            if (limits.*requirement.mMember < requirement.mMinimum)
                missing.push_back(std::format(
                    "{} {} (has {})", requirement.mName, requirement.mMinimum, limits.*requirement.mMember));
        return missing;
    }

    std::vector<std::string> missingRequirements(
        Entry entry, std::uint32_t apiVersion, const DeviceFeatures& features, const DeviceLimits& limits)
    {
        std::vector<std::string> missing;
        Entry reported = entry;
        if (apiVersion < entryVersion(entry))
        {
            missing.emplace_back(entryName(entry));
            // A lower device leaves newer core structs unread.
            reported = apiVersion >= VK_API_VERSION_1_3 ? Entry::Vulkan13 : Entry::Vulkan12;
        }
        for (const FeatureRequirement& requirement : requiredFeatures(reported))
            if (!(features.*requirement.mMember))
                missing.emplace_back(requirement.mName);
        for (std::string& row : missingLimits(entry, limits))
            missing.push_back(std::move(row));
        return missing;
    }

    std::uint32_t imageArrayCapacity(const DeviceLimits& limits)
    {
        const LayoutNeeds needs = layoutNeeds();
        const auto left = [](std::uint32_t limit, std::uint32_t taken) { return limit > taken ? limit - taken : 0; };
        return std::min({ sMaxSet1Images, left(limits.mAfterBindStageSampledImages, needs.mStage.mSampledImages),
            left(limits.mAfterBindStageSamplers, needs.mStage.mSamplers),
            left(limits.mAfterBindSetSampledImages, needs.mLayout.mSampledImages),
            left(limits.mAfterBindSetSamplers, needs.mLayout.mSamplers),
            left(limits.mAfterBindStageResources, needs.mStageResources), limits.mAfterBindPoolDescriptors });
    }

    VkDeviceSize heapBudget(const VkPhysicalDeviceMemoryProperties& memory, std::span<const VkDeviceSize> readings)
    {
        VkDeviceSize total = 0;
        VkDeviceSize largest = 0;
        for (std::uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap)
        {
            if ((memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0)
                continue;
            total += heap < readings.size() ? readings[heap] : 0;
            largest = std::max(largest, memory.memoryHeaps[heap].size);
        }
        if (total > 0)
            return total;
        // Without a budget reading, keep a quarter free.
        return largest / 4 * 3;
    }

    VkDeviceSize plannedBudget(VkDeviceSize heap, std::uint64_t memory, bool discrete)
    {
        // Shared memory leaves three quarters to the game.
        if (discrete || memory == 0)
            return heap;
        return std::min<VkDeviceSize>(heap, memory / 4);
    }

    VkDeviceSize localHeapSize(const VkPhysicalDeviceMemoryProperties& memory)
    {
        VkDeviceSize largest = 0;
        for (std::uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap)
            if ((memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
                largest = std::max(largest, memory.memoryHeaps[heap].size);
        return largest;
    }

    std::uint32_t set1ImageSlots(VkDeviceSize planned)
    {
        const VkDeviceSize slots = planned / (VkDeviceSize{ 256 } * 1024);
        return static_cast<std::uint32_t>(std::clamp(slots, VkDeviceSize{ 1024 }, VkDeviceSize{ sMaxSet1Images }));
    }

    std::string describeCaps(const VulkanCaps& caps)
    {
        const auto line = [&caps](std::string_view name, bool value) {
            const bool withheld = !value && std::ranges::find(caps.mWithheld, name) != caps.mWithheld.end();
            return std::format("  {:<28}{}{}\n", name, value, withheld ? ", device has it" : "");
        };
        std::string text = std::format("entry {}\n", entryName(caps.mEntry));
        text += std::format("  {:<28}{}\n", "set 1 capacity", caps.mSet1Capacity);
        text += std::format("  {:<28}{}\n", "push constants", caps.mPushConstants);
        text += std::format("  {:<28}{} MiB\n", "budget", caps.mBudget / (1024ull * 1024));
        text += std::format("  {:<28}{} MiB\n", "heap budget", caps.mHeapBudget / (1024ull * 1024));
        text += std::format("  {:<28}{}\n", "timestamp period", caps.mTimestampPeriod);
        text += std::format("  {:<28}{}\n", "max anisotropy", caps.mMaxAnisotropy);
        text += line("memory budget", caps.mBudgetExtension);
        text += line("dynamic rendering", caps.mDynamicRendering);
        text += line("synchronization2", caps.mSynchronization2);
        text += line("copy commands2", caps.mCopyCommands2);
        text += line("maintenance4", caps.mMaintenance4);
        text += line("push descriptor", caps.mPushDescriptor);
        text += line("host image copy", caps.mHostImageCopy);
        text += line("local read", caps.mLocalRead);
        text += line("vertex divisor", caps.mVertexDivisor);
        text += line("maintenance5", caps.mMaintenance5);
        text += line("draw indirect count", caps.mDrawIndirectCount);
        text += line("fill mode non solid", caps.mFillModeNonSolid);
        text += line("depth clamp", caps.mDepthClamp);
        text += line("dynamic front face", caps.mDynamicFrontFace);
        text += line("layer atomics", caps.mLayerAtomics);
        text += line("pixel interlock", caps.mPixelInterlock);
        text += line("post depth coverage", caps.mPostDepthCoverage);
        text += line("linear GUI resolve", caps.mLinearGuiResolve);
        text += line("helper demote", caps.mHelperDemote);
        text += line("fragment subgroups", caps.mFragmentSubgroups);
        text += line("image index loops", caps.mImageIndexLoops);
        text += line("pipeline library", caps.mPipelineLibrary);
        text += line("float blend", caps.mFloatBlend);
        text += std::format("  {:<28}{}\n", "samples", static_cast<unsigned>(caps.mSamples));
        text += line("calibrated timestamps", caps.mCalibratedTimestamps);
        text += line("present id", caps.mPresentId);
        text += line("present wait", caps.mPresentWait);
        text += line("present timing", caps.mPresentTiming);
        text += line("display timing", caps.mDisplayTiming);
        text += line("device fault", caps.mDeviceFault);
        text += line("checkpoints", caps.mCheckpoints);
        text += line("buffer marker", caps.mBufferMarker);
        text += line("address binding", caps.mAddressBinding);
        text += line("tooling info", caps.mToolingInfo);
        text += line("headless surface", caps.mHeadlessSurface);
        text += line("timestamps", caps.mTimestamps);
        text += line("pipeline statistics", caps.mPipelineStatistics);
        text += line("precise occlusion", caps.mOcclusionPrecise);
        text += line("portability subset", caps.mPortabilitySubset);
        if (caps.mPortabilitySubset)
        {
            text += line("image view swizzle", caps.mImageViewSwizzle);
            text += line("constant alpha blend", caps.mConstantAlphaBlend);
            text += line("separate stencil mask", caps.mSeparateStencilMask);
            text += line("point polygons", caps.mPointPolygons);
        }
        return text;
    }

    VkSampleCountFlagBits sampleCount(int requested, VkSampleCountFlags supported)
    {
        unsigned count = VK_SAMPLE_COUNT_64_BIT;
        while (count > 1 && (static_cast<int>(count) > requested || (supported & count) == 0))
            count /= 2;
        return static_cast<VkSampleCountFlagBits>(count);
    }

    DeviceProbe probeDevice(const Instance& instance, VkPhysicalDevice device, VkSurfaceKHR surface)
    {
        const Entry entry = instance.entry();
        const std::vector<std::string> extensions = deviceExtensions(device);

        DeviceProbe probe;
        probe.mCaps.mEntry = entry;
        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock{};
        interlock.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;

        VkPhysicalDeviceVulkan11Features features11{};
        features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        if (has(extensions, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME))
            features11.pNext = &interlock;
        // Core from 1.3; the 1.2 entry takes the extension.
        VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT demote{};
        demote.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT;
        if (entry == Entry::Vulkan12 && has(extensions, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME))
        {
            demote.pNext = features11.pNext;
            features11.pNext = &demote;
        }
        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        features12.pNext = &features11;
        VkPhysicalDeviceVulkan13Features features13{};
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features13.pNext = &features12;
        VkPhysicalDeviceVulkan14Features features14{};
        features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        features14.pNext = &features13;

        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = entry == Entry::Vulkan12 ? static_cast<void*>(&features12)
            : entry == Entry::Vulkan13            ? static_cast<void*>(&features13)
                                                  : static_cast<void*>(&features14);
        vkGetPhysicalDeviceFeatures2(device, &features);
        probe.mCaps.mPixelInterlock = interlock.fragmentShaderPixelInterlock == VK_TRUE;
        probe.mCaps.mHelperDemote = demote.shaderDemoteToHelperInvocation == VK_TRUE;

        probe.mFeatures.mMultiDrawIndirect = features.features.multiDrawIndirect == VK_TRUE;
        probe.mFeatures.mDrawIndirectFirstInstance = features.features.drawIndirectFirstInstance == VK_TRUE;
        probe.mFeatures.mSamplerAnisotropy = features.features.samplerAnisotropy == VK_TRUE;
        probe.mFeatures.mIndependentBlend = features.features.independentBlend == VK_TRUE;
        probe.mFeatures.mFragmentStoresAndAtomics = features.features.fragmentStoresAndAtomics == VK_TRUE;
        probe.mFeatures.mShaderClipDistance = features.features.shaderClipDistance == VK_TRUE;
        probe.mFeatures.mFillModeNonSolid = features.features.fillModeNonSolid == VK_TRUE;
        probe.mFeatures.mSampleRateShading = features.features.sampleRateShading == VK_TRUE;
        probe.mFeatures.mDepthClamp = features.features.depthClamp == VK_TRUE;
        probe.mFeatures.mShaderInt64 = features.features.shaderInt64 == VK_TRUE;
        probe.mFeatures.mStorageImageDynamicIndexing
            = features.features.shaderStorageImageArrayDynamicIndexing == VK_TRUE;
        probe.mFeatures.mSampledImageDynamicIndexing
            = features.features.shaderSampledImageArrayDynamicIndexing == VK_TRUE;
        probe.mFeatures.mShaderDrawParameters = features11.shaderDrawParameters == VK_TRUE;
        probe.mFeatures.mTimelineSemaphore = features12.timelineSemaphore == VK_TRUE;
        probe.mFeatures.mBufferDeviceAddress = features12.bufferDeviceAddress == VK_TRUE;
        probe.mFeatures.mDrawIndirectCount = features12.drawIndirectCount == VK_TRUE;
        probe.mFeatures.mBufferInt64Atomics = features12.shaderBufferInt64Atomics == VK_TRUE;
        probe.mFeatures.mRuntimeDescriptorArray = features12.runtimeDescriptorArray == VK_TRUE;
        probe.mFeatures.mSampledImageNonUniform = features12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE;
        probe.mFeatures.mPartiallyBound = features12.descriptorBindingPartiallyBound == VK_TRUE;
        probe.mFeatures.mVariableDescriptorCount = features12.descriptorBindingVariableDescriptorCount == VK_TRUE;
        probe.mFeatures.mSampledImageUpdateAfterBind
            = features12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
        probe.mFeatures.mUpdateUnusedWhilePending = features12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
        if (entry != Entry::Vulkan12)
        {
            probe.mFeatures.mSynchronization2 = features13.synchronization2 == VK_TRUE;
            probe.mFeatures.mDynamicRendering = features13.dynamicRendering == VK_TRUE;
            probe.mFeatures.mMaintenance4 = features13.maintenance4 == VK_TRUE;
            probe.mFeatures.mShaderDemoteToHelper = features13.shaderDemoteToHelperInvocation == VK_TRUE;
            probe.mCaps.mHelperDemote = probe.mFeatures.mShaderDemoteToHelper;
        }

        // 1.3 pools and stages, whatever the driver offers.
        if (entry == Entry::Vulkan14)
        {
            probe.mFeatures.mMaintenance5 = features14.maintenance5 == VK_TRUE;
            probe.mFeatures.mPushDescriptor = features14.pushDescriptor == VK_TRUE;
            probe.mFeatures.mHostImageCopy = features14.hostImageCopy == VK_TRUE;
            probe.mFeatures.mLocalRead = features14.dynamicRenderingLocalRead == VK_TRUE;
            probe.mFeatures.mVertexDivisor = features14.vertexAttributeInstanceRateDivisor == VK_TRUE;
        }

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPhysicalDeviceVulkan12Properties properties12{};
        properties12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
        VkPhysicalDevicePushDescriptorProperties pushProperties{};
        pushProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES;
        if (entry == Entry::Vulkan14)
            properties12.pNext = &pushProperties;
        VkPhysicalDeviceVulkan11Properties properties11{};
        properties11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
        properties11.pNext = &properties12;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &properties11;
        vkGetPhysicalDeviceProperties2(device, &properties);

        const VkPhysicalDeviceLimits& limits = properties.properties.limits;
        DeviceLimits& found = probe.mLimits;
        found.mPushConstantsSize = limits.maxPushConstantsSize;
        found.mComputeInvocations = limits.maxComputeWorkGroupInvocations;
        found.mComputeSizeX = limits.maxComputeWorkGroupSize[0];
        found.mBoundSets = limits.maxBoundDescriptorSets;
        found.mStageUniformBuffers = limits.maxPerStageDescriptorUniformBuffers;
        found.mStageStorageBuffers = limits.maxPerStageDescriptorStorageBuffers;
        found.mStageSamplers = limits.maxPerStageDescriptorSamplers;
        found.mStageSampledImages = limits.maxPerStageDescriptorSampledImages;
        found.mStageStorageImages = limits.maxPerStageDescriptorStorageImages;
        found.mStageResources = limits.maxPerStageResources;
        found.mSetUniformBuffers = limits.maxDescriptorSetUniformBuffers;
        found.mSetStorageBuffers = limits.maxDescriptorSetStorageBuffers;
        found.mSetSamplers = limits.maxDescriptorSetSamplers;
        found.mSetSampledImages = limits.maxDescriptorSetSampledImages;
        found.mSetStorageImages = limits.maxDescriptorSetStorageImages;
        found.mAfterBindStageSamplers = properties12.maxPerStageDescriptorUpdateAfterBindSamplers;
        found.mAfterBindStageSampledImages = properties12.maxPerStageDescriptorUpdateAfterBindSampledImages;
        found.mAfterBindStageResources = properties12.maxPerStageUpdateAfterBindResources;
        found.mAfterBindSetSamplers = properties12.maxDescriptorSetUpdateAfterBindSamplers;
        found.mAfterBindSetSampledImages = properties12.maxDescriptorSetUpdateAfterBindSampledImages;
        found.mAfterBindPoolDescriptors = properties12.maxUpdateAfterBindDescriptorsInAllPools;
        found.mVertexOutputComponents = limits.maxVertexOutputComponents;
        found.mFragmentInputComponents = limits.maxFragmentInputComponents;
        found.mColorAttachments = limits.maxColorAttachments;
        found.mFragmentOutputAttachments = limits.maxFragmentOutputAttachments;
        found.mPushDescriptors = pushProperties.maxPushDescriptors;

        probe.mMissing = missingRequirements(entry, properties.properties.apiVersion, probe.mFeatures, found);
        const bool swapchain
            = instance.enabled(VK_KHR_SURFACE_EXTENSION_NAME) && has(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (surface != VK_NULL_HANDLE && !swapchain)
            probe.mMissing.emplace_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        probe.mCaps.mPushConstants = std::min(found.mPushConstantsSize, 256u);
        probe.mCaps.mDynamicRendering = probe.mFeatures.mDynamicRendering;
        probe.mCaps.mSynchronization2 = probe.mFeatures.mSynchronization2;
        probe.mCaps.mCopyCommands2 = entry != Entry::Vulkan12;
        probe.mCaps.mMaintenance4 = probe.mFeatures.mMaintenance4;
        probe.mCaps.mPushDescriptor
            = probe.mFeatures.mPushDescriptor && found.mPushDescriptors >= layoutNeeds().mPassDescriptors;
        probe.mCaps.mHostImageCopy = probe.mFeatures.mHostImageCopy;
        probe.mCaps.mLocalRead = probe.mFeatures.mLocalRead;
        probe.mCaps.mVertexDivisor = probe.mFeatures.mVertexDivisor;
        probe.mCaps.mMaintenance5 = probe.mFeatures.mMaintenance5;
        probe.mCaps.mDrawIndirectCount = probe.mFeatures.mDrawIndirectCount;
        probe.mCaps.mCountedDraws
            = probe.mCaps.mDrawIndirectCount && properties12.driverID != VK_DRIVER_ID_MESA_LLVMPIPE;
        probe.mCaps.mFillModeNonSolid = probe.mFeatures.mFillModeNonSolid;
        probe.mCaps.mSampleRateShading = probe.mFeatures.mSampleRateShading;
        probe.mCaps.mDepthClamp = probe.mFeatures.mDepthClamp;
        probe.mCaps.mLinearGuiResolve = properties12.driverID != VK_DRIVER_ID_AMD_PROPRIETARY;
        // anv generates Gen9 indirect draws from Mesa 23.1.
        probe.mCaps.mRingDraws = properties12.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA
            && intelGen9(properties.properties.deviceID)
            && properties.properties.driverVersion >= VK_MAKE_API_VERSION(0, 23, 1, 0);
        // Core in 1.3; the 1.2 entry takes the extension.
        probe.mCaps.mDynamicFrontFace = entry != Entry::Vulkan12
            || (has(extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) && extendedDynamicState(device));
        probe.mCaps.mLayerAtomics = probe.mFeatures.mShaderInt64 && probe.mFeatures.mBufferInt64Atomics
            && probe.mFeatures.mFragmentStoresAndAtomics && probe.mFeatures.mBufferDeviceAddress;
        probe.mCaps.mFragmentSubgroups = (properties11.subgroupSupportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) != 0
            && (properties11.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0
            && (properties11.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_BALLOT_BIT) != 0;
        probe.mCaps.mImageIndexLoops = properties12.shaderSampledImageArrayNonUniformIndexingNative != VK_TRUE;
        const bool optionalExtensions = entry != Entry::Vulkan12;
        // Layer stores need it for edges on every entry.
        probe.mCaps.mPostDepthCoverage = has(extensions, VK_EXT_POST_DEPTH_COVERAGE_EXTENSION_NAME);
        const bool libraries = has(extensions, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)
            && has(extensions, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && pipelineLibraries(device);
        // The 1.2 entry links them through its render passes.
        probe.mCaps.mPipelineLibrary = libraries;
        // Every entry reads the budget; the query is read-only.
        probe.mCaps.mBudgetExtension = has(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        probe.mCaps.mDiscrete = properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        probe.mCaps.mHeapBudget = localHeapBudget(device, probe.mCaps.mBudgetExtension);
        probe.mCaps.mBudget
            = plannedBudget(probe.mCaps.mHeapBudget, Misc::getPhysicalMemoryBytes(), probe.mCaps.mDiscrete);
        // Pipeline layouts hold the count; budgets move between runs.
        VkPhysicalDeviceMemoryProperties heaps{};
        vkGetPhysicalDeviceMemoryProperties(device, &heaps);
        const VkDeviceSize slotMemory
            = plannedBudget(localHeapSize(heaps), Misc::getPhysicalMemoryBytes(), probe.mCaps.mDiscrete);
        probe.mCaps.mSet1Capacity = std::min(imageArrayCapacity(found), set1ImageSlots(slotMemory));
        probe.mCaps.mCalibratedTimestamps = optionalExtensions
            && (has(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
                || has(extensions, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME));
        probe.mCaps.mPresentId = optionalExtensions && swapchain && has(extensions, VK_KHR_PRESENT_ID_EXTENSION_NAME);
        probe.mCaps.mPresentWait = probe.mCaps.mPresentId && has(extensions, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        probe.mCaps.mPresentTiming = optionalExtensions && swapchain && probe.mCaps.mCalibratedTimestamps
            && has(extensions, VK_EXT_PRESENT_TIMING_EXTENSION_NAME)
            && has(extensions, VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
        probe.mCaps.mDisplayTiming
            = optionalExtensions && swapchain && has(extensions, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        probe.mCaps.mDeviceFault = optionalExtensions && has(extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        probe.mCaps.mCheckpoints
            = optionalExtensions && has(extensions, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        probe.mCaps.mBufferMarker = optionalExtensions && has(extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        probe.mCaps.mToolingInfo = entry != Entry::Vulkan12;
        probe.mCaps.mAddressBinding
            = optionalExtensions && has(extensions, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
        probe.mCaps.mHeadlessSurface = instance.hasExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
        probe.mCaps.mTimestamps = properties.properties.limits.timestampComputeAndGraphics == VK_TRUE;
        probe.mCaps.mTimestampPeriod = properties.properties.limits.timestampPeriod;
        probe.mCaps.mMaxAnisotropy = properties.properties.limits.maxSamplerAnisotropy;
        // Compute passes sample the multisampled depth.
        probe.mCaps.mSampleCounts = limits.framebufferColorSampleCounts & limits.framebufferDepthSampleCounts
            & limits.sampledImageDepthSampleCounts;
        probe.mCaps.mStencilSampleCounts = limits.framebufferStencilSampleCounts;
        probe.mCaps.mIntegerSampleCounts
            = properties12.framebufferIntegerColorSampleCounts & limits.sampledImageIntegerSampleCounts;
        probe.mCaps.mStorageExtended = features.features.shaderStorageImageExtendedFormats == VK_TRUE;
        probe.mCaps.mPipelineStatistics = features.features.pipelineStatisticsQuery == VK_TRUE;
        probe.mCaps.mOcclusionPrecise = features.features.occlusionQueryPrecise == VK_TRUE;
        probe.mCaps.mPortabilitySubset = has(extensions, sPortabilitySubset);
        VkFormatProperties single{};
        vkGetPhysicalDeviceFormatProperties(device, VK_FORMAT_R32_SFLOAT, &single);
        constexpr VkFormatFeatureFlags blended = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
            | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        probe.mCaps.mFloatBlend = (single.optimalTilingFeatures & blended) == blended;

        if (probe.mCaps.mPortabilitySubset)
        {
            VkPhysicalDevicePortabilitySubsetFeaturesKHR subset{};
            subset.sType = sPortabilityFeaturesType;
            VkPhysicalDeviceFeatures2 query{};
            query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            query.pNext = &subset;
            vkGetPhysicalDeviceFeatures2(device, &query);
            probe.mCaps.mImageViewSwizzle = subset.imageViewFormatSwizzle == VK_TRUE;
            probe.mCaps.mConstantAlphaBlend = subset.constantAlphaColorBlendFactors == VK_TRUE;
            probe.mCaps.mSeparateStencilMask = subset.separateStencilMaskRef == VK_TRUE;
            probe.mCaps.mPointPolygons = subset.pointPolygons == VK_TRUE;
        }

        // Offered by the device, off in older entries.
        const std::uint32_t api = properties.properties.apiVersion;
        const auto offered
            = [&](std::uint32_t version, std::string_view name) { return api >= version || has(extensions, name); };
        const bool before13 = entry == Entry::Vulkan12;
        const bool before14 = entry != Entry::Vulkan14;
        const auto withheld = std::to_array<std::pair<std::string_view, bool>>({
            { "memory budget", before13 && has(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) },
            { "dynamic rendering", before13 && offered(VK_API_VERSION_1_3, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) },
            { "synchronization2", before13 && offered(VK_API_VERSION_1_3, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME) },
            { "copy commands2", before13 && offered(VK_API_VERSION_1_3, VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME) },
            { "maintenance4", before13 && offered(VK_API_VERSION_1_3, VK_KHR_MAINTENANCE_4_EXTENSION_NAME) },
            { "push descriptor", before14 && offered(VK_API_VERSION_1_4, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) },
            { "host image copy", before14 && has(extensions, VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME) },
            { "local read",
                before14 && offered(VK_API_VERSION_1_4, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME) },
            { "vertex divisor",
                before14
                    && (offered(VK_API_VERSION_1_4, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME)
                        || has(extensions, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME)) },
            { "maintenance5", before14 && offered(VK_API_VERSION_1_4, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) },
            { "calibrated timestamps",
                before13
                    && (has(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
                        || has(extensions, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) },
            { "present id", before13 && has(extensions, VK_KHR_PRESENT_ID_EXTENSION_NAME) },
            { "present wait", before13 && has(extensions, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) },
            { "display timing", before13 && has(extensions, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) },
            { "device fault", before13 && has(extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) },
            { "checkpoints", before13 && has(extensions, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME) },
            { "buffer marker", before13 && has(extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME) },
            { "address binding", before13 && has(extensions, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME) },
            { "tooling info", before13 && offered(VK_API_VERSION_1_3, VK_EXT_TOOLING_INFO_EXTENSION_NAME) },
        });
        for (const auto& [name, left] : withheld)
            if (left)
                probe.mCaps.mWithheld.push_back(name);

        if (swapchain)
            probe.mExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (probe.mCaps.mBudgetExtension)
            probe.mExtensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        if (probe.mCaps.mCalibratedTimestamps && has(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
            probe.mExtensions.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        else if (probe.mCaps.mCalibratedTimestamps && has(extensions, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
            probe.mExtensions.push_back(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        if (probe.mCaps.mPresentId)
            probe.mExtensions.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        if (probe.mCaps.mPresentWait)
            probe.mExtensions.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        if (probe.mCaps.mDeviceFault)
            probe.mExtensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        if (probe.mCaps.mPortabilitySubset)
            probe.mExtensions.push_back(sPortabilitySubset);
        if (probe.mCaps.mPostDepthCoverage)
            probe.mExtensions.push_back(VK_EXT_POST_DEPTH_COVERAGE_EXTENSION_NAME);
        if (probe.mCaps.mPixelInterlock)
            probe.mExtensions.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
        if (entry == Entry::Vulkan12 && probe.mCaps.mDynamicFrontFace)
            probe.mExtensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        if (entry == Entry::Vulkan12 && probe.mCaps.mHelperDemote)
            probe.mExtensions.push_back(VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME);
        if (probe.mCaps.mPipelineLibrary)
        {
            probe.mExtensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            probe.mExtensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        }

        probe.mQueueFamily = pickQueueFamily(device, surface);
        if (!probe.mQueueFamily.has_value())
            probe.mMissing.emplace_back("graphics and compute queue");

        return probe;
    }

    Device::Device(const Instance& instance, VkSurfaceKHR surface)
        : mInstance(instance)
    {
        const Entry entry = instance.entry();
        std::vector<DeviceProbe> probes;
        probes.reserve(instance.devices().size());
        for (VkPhysicalDevice device : instance.devices())
            probes.push_back(probeDevice(instance, device, surface));

        std::optional<std::size_t> chosen;
        const int wanted = Settings::video().mVulkanDevice.get();
        if (wanted >= 0)
        {
            const std::size_t index = static_cast<std::size_t>(wanted);
            if (index < probes.size() && probes[index].suitable())
                chosen = index;
            else if (index < probes.size())
                Log(Debug::Warning) << "Vulkan device " << wanted << " is unusable, picking one; it lacks "
                                    << missingList(probes[index]);
            else
                Log(Debug::Warning) << "Vulkan device " << wanted << " is unusable, picking one";
        }
        if (!chosen.has_value())
        {
            unsigned best = 3;
            for (std::size_t i = 0; i < probes.size(); ++i)
            {
                if (!probes[i].suitable())
                    continue;
                VkPhysicalDeviceProperties properties;
                vkGetPhysicalDeviceProperties(instance.devices()[i], &properties);
                if (typeRank(properties.deviceType) < best)
                {
                    best = typeRank(properties.deviceType);
                    chosen = i;
                }
            }
        }
        if (!chosen.has_value())
        {
            // Name what each device lacks.
            std::string reasons;
            for (std::size_t i = 0; i < probes.size(); ++i)
                reasons += std::format("; device {} lacks {}", i, missingList(probes[i]));
            throw std::runtime_error(std::format("No device runs {}{}", entryName(entry), reasons));
        }

        const DeviceProbe& probe = probes[*chosen];
        mIndex = *chosen;
        mPhysical = instance.devices()[mIndex];
        mCaps = probe.mCaps;
        mQueueFamily = *probe.mQueueFamily;
        const int requested = Settings::video().mAntialiasing;
        mCaps.mSamples = sampleCount(requested, mCaps.mSampleCounts);
        if (requested > static_cast<int>(mCaps.mSamples))
            Log(Debug::Warning) << "Antialiasing " << requested << "x is unsupported, using "
                                << static_cast<unsigned>(mCaps.mSamples) << "x";

        VkPhysicalDeviceVulkan11Features features11{};
        features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        features11.shaderDrawParameters = VK_TRUE;
        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        features12.pNext = &features11;
        features12.timelineSemaphore = VK_TRUE;
        features12.bufferDeviceAddress = VK_TRUE;
        features12.runtimeDescriptorArray = VK_TRUE;
        features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        features12.descriptorBindingPartiallyBound = VK_TRUE;
        features12.descriptorBindingVariableDescriptorCount = VK_TRUE;
        features12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        features12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        features12.drawIndirectCount = probe.mFeatures.mDrawIndirectCount ? VK_TRUE : VK_FALSE;
        features12.shaderBufferInt64Atomics = mCaps.mLayerAtomics ? VK_TRUE : VK_FALSE;
        VkPhysicalDeviceVulkan13Features features13{};
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features13.pNext = &features12;
        features13.synchronization2 = VK_TRUE;
        features13.dynamicRendering = VK_TRUE;
        features13.maintenance4 = VK_TRUE;
        features13.shaderDemoteToHelperInvocation = VK_TRUE;

        void* chain = entry == Entry::Vulkan12 ? static_cast<void*>(&features12) : &features13;

        VkPhysicalDeviceVulkan14Features features14{};
        features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        features14.pNext = &features13;
        if (entry == Entry::Vulkan14)
        {
            features14.maintenance5 = VK_TRUE;
            features14.pushDescriptor = VK_TRUE;
            features14.hostImageCopy = probe.mFeatures.mHostImageCopy ? VK_TRUE : VK_FALSE;
            features14.dynamicRenderingLocalRead = VK_TRUE;
            features14.vertexAttributeInstanceRateDivisor = VK_TRUE;
            chain = &features14;
        }

        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock{};
        interlock.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
        interlock.fragmentShaderPixelInterlock = mCaps.mPixelInterlock ? VK_TRUE : VK_FALSE;
        chain = chainFeature(chain, interlock, mCaps.mPixelInterlock);
        VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT demote{};
        demote.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT;
        demote.shaderDemoteToHelperInvocation = VK_TRUE;
        chain = chainFeature(chain, demote, entry == Entry::Vulkan12 && mCaps.mHelperDemote);

        VkPhysicalDeviceFaultFeaturesEXT fault{};
        fault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
        fault.deviceFault = VK_TRUE;
        VkPhysicalDevicePresentIdFeaturesKHR presentId{};
        presentId.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
        presentId.presentId = VK_TRUE;
        VkPhysicalDevicePresentWaitFeaturesKHR presentWait{};
        presentWait.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
        presentWait.presentWait = VK_TRUE;
        // Display times only under full diagnostics.
        mPresentTiming = instance.fullDiagnostics() && mCaps.mPresentTiming
            && instance.enabled(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        VkPhysicalDevicePresentTimingFeaturesEXT presentTiming{};
        presentTiming.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
        presentTiming.presentTiming = VK_TRUE;
        chain = chainFeature(chain, fault, mCaps.mDeviceFault);
        chain = chainFeature(chain, presentId, mCaps.mPresentId);
        chain = chainFeature(chain, presentWait, mCaps.mPresentWait);
        chain = chainFeature(chain, presentTiming, mPresentTiming);
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries{};
        libraries.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
        libraries.graphicsPipelineLibrary = VK_TRUE;
        chain = chainFeature(chain, libraries, mCaps.mPipelineLibrary);
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynamicState{};
        dynamicState.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
        dynamicState.extendedDynamicState = VK_TRUE;
        chain = chainFeature(chain, dynamicState, entry == Entry::Vulkan12 && mCaps.mDynamicFrontFace);
        // Fault addresses then name their objects.
        const bool addresses = instance.addresses() != nullptr && mCaps.mAddressBinding;
        VkPhysicalDeviceAddressBindingReportFeaturesEXT binding{};
        binding.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT;
        binding.reportAddressBinding = VK_TRUE;
        chain = chainFeature(chain, binding, addresses);

        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = chain;
        features.features.multiDrawIndirect = VK_TRUE;
        features.features.drawIndirectFirstInstance = VK_TRUE;
        features.features.samplerAnisotropy = VK_TRUE;
        features.features.independentBlend = VK_TRUE;
        features.features.fragmentStoresAndAtomics = VK_TRUE;
        features.features.shaderClipDistance = VK_TRUE;
        features.features.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
        features.features.shaderStorageImageExtendedFormats = mCaps.mStorageExtended ? VK_TRUE : VK_FALSE;
        features.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
        features.features.fillModeNonSolid = mCaps.mFillModeNonSolid ? VK_TRUE : VK_FALSE;
        features.features.sampleRateShading = mCaps.mSampleRateShading ? VK_TRUE : VK_FALSE;
        features.features.depthClamp = mCaps.mDepthClamp ? VK_TRUE : VK_FALSE;
        features.features.shaderInt64 = mCaps.mLayerAtomics ? VK_TRUE : VK_FALSE;
        features.features.pipelineStatisticsQuery = mCaps.mPipelineStatistics ? VK_TRUE : VK_FALSE;
        features.features.occlusionQueryPrecise = mCaps.mOcclusionPrecise ? VK_TRUE : VK_FALSE;

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{};
        queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueInfo.queueFamilyIndex = mQueueFamily;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;

        VkDeviceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        createInfo.pNext = &features;
        createInfo.queueCreateInfoCount = 1;
        createInfo.pQueueCreateInfos = &queueInfo;
        // Vendor breadcrumbs only under full diagnostics.
        const bool checkpoints = instance.fullDiagnostics() && mCaps.mCheckpoints;
        const bool markers = instance.fullDiagnostics() && mCaps.mBufferMarker;
        std::vector<const char*> extensions = probe.mExtensions;
        if (checkpoints)
            extensions.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        if (markers)
            extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        if (addresses)
            extensions.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
        if (mPresentTiming)
        {
            extensions.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
            extensions.push_back(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
        }
        createInfo.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();
        check(vkCreateDevice(mPhysical, &createInfo, nullptr, &mDevice), "vkCreateDevice");
        mEnabled.assign(extensions.begin(), extensions.end());
        if (addresses)
            instance.hearBindings();

        // No destructor runs for a failed constructor.
        try
        {
            vkGetDeviceQueue(mDevice, mQueueFamily, 0, &mQueue);
            setName(objectHandle(mDevice), VK_OBJECT_TYPE_DEVICE, "clockwork device");
            setName(objectHandle(mQueue), VK_OBJECT_TYPE_QUEUE, "clockwork queue");
            mCommands = std::make_unique<Commands>(*this);
            if (mCaps.mDynamicFrontFace)
            {
                mSetFrontFace = reinterpret_cast<PFN_vkCmdSetFrontFace>(vkGetDeviceProcAddr(
                    mDevice, entry == Entry::Vulkan12 ? "vkCmdSetFrontFaceEXT" : "vkCmdSetFrontFace"));
                mSetCullMode = reinterpret_cast<PFN_vkCmdSetCullMode>(vkGetDeviceProcAddr(
                    mDevice, entry == Entry::Vulkan12 ? "vkCmdSetCullModeEXT" : "vkCmdSetCullMode"));
                mSetDepthCompare = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(vkGetDeviceProcAddr(
                    mDevice, entry == Entry::Vulkan12 ? "vkCmdSetDepthCompareOpEXT" : "vkCmdSetDepthCompareOp"));
            }

            VmaVulkanFunctions functions{};
            functions.vkGetInstanceProcAddr = &vkGetInstanceProcAddr;
            functions.vkGetDeviceProcAddr = &vkGetDeviceProcAddr;

            VmaAllocatorCreateInfo allocatorInfo{};
            allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
            if (mCaps.mBudgetExtension)
                allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
            allocatorInfo.physicalDevice = mPhysical;
            allocatorInfo.device = mDevice;
            allocatorInfo.instance = instance.handle();
            allocatorInfo.vulkanApiVersion = instance.version();
            allocatorInfo.pVulkanFunctions = &functions;
            check(vmaCreateAllocator(&allocatorInfo, &mAllocator), "vmaCreateAllocator");
            if (checkpoints || markers)
                mBreadcrumbs = std::make_unique<Breadcrumbs>(*this, checkpoints, markers);
        }
        catch (...)
        {
            mCommands.reset();
            if (mAllocator != VK_NULL_HANDLE)
                vmaDestroyAllocator(mAllocator);
            vkDestroyDevice(mDevice, nullptr);
            throw;
        }

        Log(Debug::Info) << "Vulkan device " << mIndex << " on " << entryName(entry);
    }

    Device::~Device()
    {
        mBreadcrumbs.reset();
        mCommands.reset();
        if (mAllocator != VK_NULL_HANDLE)
            vmaDestroyAllocator(mAllocator);
        if (mDevice != VK_NULL_HANDLE)
            vkDestroyDevice(mDevice, nullptr);
    }

    void expectName([[maybe_unused]] std::uint64_t object)
    {
#ifndef NDEBUG
        assert(sUnnamed == 0);
        sUnnamed = object;
#endif
    }

    void Device::setName(std::uint64_t object, VkObjectType type, std::string_view name) const
    {
#ifndef NDEBUG
        if (object == sUnnamed)
            sUnnamed = 0;
#endif
        mInstance.setName(mDevice, object, type, name);
    }

    void Device::label(VkCommandBuffer buffer, std::string_view name) const
    {
        mInstance.label(buffer, name);
    }

    void Device::endLabel(VkCommandBuffer buffer) const
    {
        mInstance.endLabel(buffer);
    }

    void Device::waitIdle() const
    {
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Wait, "device idle");
        const VkResult result = vkDeviceWaitIdle(mDevice);
        if (result != VK_SUCCESS)
            Log(Debug::Error) << "vkDeviceWaitIdle failed: " << resultName(result);
    }

    bool Device::checkLost(VkResult result, std::string_view call)
    {
        if (result != VK_ERROR_DEVICE_LOST)
            return false;
        // Fault queries need a device the driver reported lost.
        if (!mReported && mCaps.mDeviceFault)
            mFault = readFault(mDevice, mInstance);
        reportLost(std::format("{} returned {}", call, resultName(result)));
        return true;
    }

    void Device::reportLost(std::string_view cause)
    {
        if (mReported)
            return;
        mReported = true;
        if (mBreadcrumbs != nullptr)
            mBreadcrumbs->readLost(mQueue);
        Log(Debug::Error) << "Vulkan device lost: " << cause << ". " << mFault;
        if (mLost)
            mLost();
    }

    std::string Device::describe() const
    {
        const DeviceDescription description = mInstance.describe(mIndex);
        std::string text = std::format("{} ({:#06x}:{:#06x}) driver {} {} conformance {}\n", description.mName,
            description.mVendorId, description.mDeviceId, description.mDriverName, description.mDriverInfo,
            description.mConformance);
        text += std::format("api {}.{}.{} cache {}\n", VK_API_VERSION_MAJOR(description.mApiVersion),
            VK_API_VERSION_MINOR(description.mApiVersion), VK_API_VERSION_PATCH(description.mApiVersion),
            description.mPipelineCacheUuid);
        return text + describeCaps(mCaps);
    }
}
