#ifndef OPENMW_COMPONENTS_VULKAN_DEVICE_H
#define OPENMW_COMPONENTS_VULKAN_DEVICE_H

#include "instance.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <vk_mem_alloc.h>

namespace Vulkan
{
    /// The compute group size the requirements admit.
    inline constexpr std::uint32_t sComputeGroupLimit = 512;

    /// The push block size every entry allows.
    inline constexpr std::uint32_t sPushBlockBytes = 128;

    /// Every feature the requirement lists name.
    struct DeviceFeatures
    {
        bool mMultiDrawIndirect = false;
        bool mDrawIndirectFirstInstance = false;
        bool mSamplerAnisotropy = false;
        bool mIndependentBlend = false;
        bool mFragmentStoresAndAtomics = false;
        bool mShaderClipDistance = false;
        bool mShaderDemoteToHelper = false;
        bool mShaderDrawParameters = false;
        bool mTimelineSemaphore = false;
        bool mBufferDeviceAddress = false;
        bool mSynchronization2 = false;
        bool mDynamicRendering = false;
        bool mMaintenance4 = false;
        bool mRuntimeDescriptorArray = false;
        bool mSampledImageNonUniform = false;
        bool mPartiallyBound = false;
        bool mVariableDescriptorCount = false;
        bool mSampledImageUpdateAfterBind = false;
        bool mUpdateUnusedWhilePending = false;
        bool mStorageImageDynamicIndexing = false;
        bool mSampledImageDynamicIndexing = false;
        bool mMaintenance5 = false;
        bool mPushDescriptor = false;
        bool mHostImageCopy = false;
        bool mLocalRead = false;
        bool mVertexDivisor = false;
        bool mDrawIndirectCount = false;
        bool mFillModeNonSolid = false;
        bool mSampleRateShading = false;
        bool mDepthClamp = false;
        bool mShaderInt64 = false;
        bool mBufferInt64Atomics = false;
    };

    struct DeviceLimits
    {
        std::uint32_t mPushConstantsSize = 0;
        std::uint32_t mComputeInvocations = 0;
        std::uint32_t mComputeSizeX = 0;
        std::uint32_t mBoundSets = 0;
        std::uint32_t mStageUniformBuffers = 0;
        std::uint32_t mStageStorageBuffers = 0;
        std::uint32_t mStageSamplers = 0;
        std::uint32_t mStageSampledImages = 0;
        std::uint32_t mStageStorageImages = 0;
        std::uint32_t mStageResources = 0;
        std::uint32_t mSetUniformBuffers = 0;
        std::uint32_t mSetStorageBuffers = 0;
        std::uint32_t mSetSamplers = 0;
        std::uint32_t mSetSampledImages = 0;
        std::uint32_t mSetStorageImages = 0;
        /// Update-after-bind limits count every layout.
        std::uint32_t mAfterBindStageSamplers = 0;
        std::uint32_t mAfterBindStageSampledImages = 0;
        std::uint32_t mAfterBindStageResources = 0;
        std::uint32_t mAfterBindSetSamplers = 0;
        std::uint32_t mAfterBindSetSampledImages = 0;
        std::uint32_t mAfterBindPoolDescriptors = 0;
        std::uint32_t mVertexOutputComponents = 0;
        std::uint32_t mFragmentInputComponents = 0;
        std::uint32_t mColorAttachments = 0;
        std::uint32_t mFragmentOutputAttachments = 0;
        std::uint32_t mPushDescriptors = 0;
    };

    struct FeatureRequirement
    {
        std::string_view mName;
        bool DeviceFeatures::*mMember;
    };

    struct LimitRequirement
    {
        std::string_view mName;
        std::uint32_t DeviceLimits::*mMember;
        std::uint32_t mMinimum;
    };

    /// Later entry features sit at the end.
    std::span<const FeatureRequirement> requiredFeatures(Entry entry);

    std::span<const LimitRequirement> requiredLimits(Entry entry);

    /// Names each limit below its minimum, with the device's value.
    std::vector<std::string> missingLimits(Entry entry, const DeviceLimits& limits);

    /// Names what a device of this version misses.
    std::vector<std::string> missingRequirements(
        Entry entry, std::uint32_t apiVersion, const DeviceFeatures& features, const DeviceLimits& limits);

    /// Image array slots the limits leave after the frame's layouts.
    std::uint32_t imageArrayCapacity(const DeviceLimits& limits);

    /// What the frame code asks the device.
    struct VulkanCaps
    {
        Entry mEntry = Entry::Vulkan14;
        std::uint32_t mSet1Capacity = 0;
        std::uint32_t mPushConstants = 0;
        /// Device memory the renderer plans with.
        VkDeviceSize mBudget = 0;
        /// What the device-local heaps report.
        VkDeviceSize mHeapBudget = 0;
        float mTimestampPeriod = 0;
        float mMaxAnisotropy = 1;
        bool mBudgetExtension = false;
        bool mDynamicRendering = false;
        bool mSynchronization2 = false;
        bool mCopyCommands2 = false;
        bool mMaintenance4 = false;
        bool mPushDescriptor = false;
        bool mHostImageCopy = false;
        bool mLocalRead = false;
        bool mVertexDivisor = false;
        bool mMaintenance5 = false;
        bool mDrawIndirectCount = false;
        /// llvmpipe's plain indirect draws keep the last count.
        bool mCountedDraws = false;
        bool mFillModeNonSolid = false;
        bool mSampleRateShading = false;
        bool mDepthClamp = false;
        /// AMD's proprietary OpenGL driver averages stored sample values.
        bool mLinearGuiResolve = true;
        /// Mesa anv Gen9 in-place generated draws hang; pending upstream fix.
        bool mRingDraws = false;
        /// Draws set the winding; pipelines leave it out.
        bool mDynamicFrontFace = false;
        /// Fragments keep sorted layers with 64-bit atomics.
        bool mLayerAtomics = false;
        bool mPixelInterlock = false;
        /// A fragment's sample mask follows the depth test.
        bool mPostDepthCoverage = false;
        /// A demoted fragment keeps its quad's derivatives.
        bool mHelperDemote = false;
        /// Fragment shaders reduce and ballot across a subgroup.
        bool mFragmentSubgroups = false;
        /// Non-uniform image indexing may loop over its handles.
        bool mImageIndexLoops = false;
        /// Pipelines link from separately compiled stages.
        bool mPipelineLibrary = false;
        /// Single-channel float targets blend.
        bool mFloatBlend = false;
        bool mStorageExtended = false;
        /// A discrete GPU runs the costly lighting tiers.
        bool mDiscrete = false;
        /// Counts the scene's colour and sampled depth both take.
        VkSampleCountFlags mSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        VkSampleCountFlags mStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        /// Counts integer colour attachments draw and compute samples.
        VkSampleCountFlags mIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        /// The antialiasing setting, clamped by the device.
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        bool mCalibratedTimestamps = false;
        bool mPresentId = false;
        bool mPresentWait = false;
        bool mPresentTiming = false;
        bool mDisplayTiming = false;
        bool mDeviceFault = false;
        bool mCheckpoints = false;
        bool mBufferMarker = false;
        bool mAddressBinding = false;
        bool mToolingInfo = false;
        bool mHeadlessSurface = false;
        bool mTimestamps = false;
        bool mPipelineStatistics = false;
        bool mOcclusionPrecise = false;
        bool mPortabilitySubset = false;
        /// The portability bits Metal does not carry.
        bool mImageViewSwizzle = true;
        bool mConstantAlphaBlend = true;
        bool mSeparateStencilMask = true;
        bool mPointPolygons = true;
        /// Caps the device offers and the entry leaves off.
        std::vector<std::string_view> mWithheld;
    };

    std::string describeCaps(const VulkanCaps& caps);

    /// Sums device-local readings; without any, three quarters of the largest.
    VkDeviceSize heapBudget(const VkPhysicalDeviceMemoryProperties& memory, std::span<const VkDeviceSize> readings);

    /// Non-discrete devices take at most a quarter of RAM.
    VkDeviceSize plannedBudget(VkDeviceSize heap, std::uint64_t memory, bool discrete);

    /// The largest device-local heap.
    VkDeviceSize localHeapSize(const VkPhysicalDeviceMemoryProperties& memory);

    /// Bindless image slots for this much planned memory.
    std::uint32_t set1ImageSlots(VkDeviceSize planned);

    /// The largest supported count at or below the request.
    VkSampleCountFlagBits sampleCount(int requested, VkSampleCountFlags supported);

    /// One physical device measured against one entry.
    struct DeviceProbe
    {
        DeviceFeatures mFeatures;
        DeviceLimits mLimits;
        VulkanCaps mCaps;
        std::vector<std::string> mMissing;
        std::vector<const char*> mExtensions;
        std::optional<std::uint32_t> mQueueFamily;

        bool suitable() const { return mMissing.empty() && mQueueFamily.has_value(); }
    };

    DeviceProbe probeDevice(const Instance& instance, VkPhysicalDevice device, VkSurfaceKHR surface);

    /// Debug builds assert this thread named its last pipeline.
    void expectName(std::uint64_t object);

    class Breadcrumbs;
    class Commands;

    class Device
    {
    public:
        /// @param surface Present support is tested against it.
        explicit Device(const Instance& instance, VkSurfaceKHR surface = VK_NULL_HANDLE);

        ~Device();

        Device(const Device&) = delete;

        Device& operator=(const Device&) = delete;

        VkDevice handle() const { return mDevice; }

        VkPhysicalDevice physical() const { return mPhysical; }

        VkQueue queue() const { return mQueue; }

        std::uint32_t queueFamily() const { return mQueueFamily; }

        VmaAllocator allocator() const { return mAllocator; }

        const VulkanCaps& caps() const { return mCaps; }

        Commands& commands() const { return *mCommands; }

        const std::vector<std::string>& enabledExtensions() const { return mEnabled; }

        const Instance& instance() const { return mInstance; }

        std::size_t index() const { return mIndex; }

        void setName(std::uint64_t object, VkObjectType type, std::string_view name) const;

        void label(VkCommandBuffer buffer, std::string_view name) const;

        void endLabel(VkCommandBuffer buffer) const;

        void waitIdle() const;

        /// @note Only with the dynamic front face cap.
        void setFrontFace(VkCommandBuffer buffer, VkFrontFace face) const { mSetFrontFace(buffer, face); }

        void setDrawTests(VkCommandBuffer buffer, VkCullModeFlags cull, VkCompareOp depth) const
        {
            mSetCullMode(buffer, cull);
            mSetDepthCompare(buffer, depth);
        }

        void setLostCallback(std::function<void()> callback) { mLost = std::move(callback); }

        /// @note Reports a lost device once.
        bool checkLost(VkResult result, std::string_view call = "a driver call");

        /// Reports a loss the driver returned no error for.
        void reportLost(std::string_view cause);

        const std::string& faultReport() const { return mFault; }

        /// Null unless full diagnostics found a vendor extension.
        Breadcrumbs* breadcrumbs() const { return mBreadcrumbs.get(); }

        /// Swapchains report display times; full diagnostics only.
        bool presentTiming() const { return mPresentTiming; }

        std::string describe() const;

    private:
        const Instance& mInstance;
        VkPhysicalDevice mPhysical = VK_NULL_HANDLE;
        VkDevice mDevice = VK_NULL_HANDLE;
        VkQueue mQueue = VK_NULL_HANDLE;
        VmaAllocator mAllocator = VK_NULL_HANDLE;
        VulkanCaps mCaps;
        std::vector<std::string> mEnabled;
        std::function<void()> mLost;
        std::string mFault;
        std::unique_ptr<Commands> mCommands;
        std::unique_ptr<Breadcrumbs> mBreadcrumbs;
        PFN_vkCmdSetFrontFace mSetFrontFace = nullptr;
        PFN_vkCmdSetCullMode mSetCullMode = nullptr;
        PFN_vkCmdSetDepthCompareOp mSetDepthCompare = nullptr;
        bool mPresentTiming = false;
        std::size_t mIndex = 0;
        std::uint32_t mQueueFamily = 0;
        bool mReported = false;
    };
}

#endif
