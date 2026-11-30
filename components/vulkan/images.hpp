#ifndef OPENMW_COMPONENTS_VULKAN_IMAGES_H
#define OPENMW_COMPONENTS_VULKAN_IMAGES_H

#include "descriptors.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string_view>
#include <tuple>

namespace osg
{
    class Image;
}

namespace Vulkan
{
    struct SamplerOptions
    {
        VkFilter mMinFilter = VK_FILTER_LINEAR;
        VkFilter mMagFilter = VK_FILTER_LINEAR;
        VkSamplerMipmapMode mMipmaps = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        VkSamplerAddressMode mWrapS = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        VkSamplerAddressMode mWrapT = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        VkSamplerAddressMode mWrapR = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        float mAnisotropy = 1;
        /// 0.25 keeps a GL filter without mips on level zero.
        float mMaxLod = VK_LOD_CLAMP_NONE;

        auto fields() const
        {
            return std::tie(mMinFilter, mMagFilter, mMipmaps, mWrapS, mWrapT, mWrapR, mAnisotropy, mMaxLod);
        }

        bool operator<(const SamplerOptions& other) const { return fields() < other.fields(); }
    };

    struct ImageOptions
    {
        SamplerOptions mSampler;
        /// The caller says which images carry colour.
        bool mColour = false;
        /// Forces the staging path.
        bool mStaging = false;
        /// One level, whatever the source offers.
        bool mSingleLevel = false;
        /// A 3D image reads its slices from r().
        VkImageType mType = VK_IMAGE_TYPE_2D;
    };

    struct ImageHandle
    {
        VkImage mImage = VK_NULL_HANDLE;
        VkImageView mView = VK_NULL_HANDLE;
        /// What a shader samples: one aspect only.
        VkImageView mSampleView = VK_NULL_HANDLE;
        VkSampler mSampler = VK_NULL_HANDLE;
        VmaAllocation mMemory = VK_NULL_HANDLE;
        VkFormat mFormat = VK_FORMAT_UNDEFINED;
        std::uint32_t mSlot = 0;
        std::uint32_t mLevels = 1;
        std::uint32_t mLayers = 1;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::uint32_t mDepth = 1;
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        /// Backed by lazily allocated memory.
        bool mLazy = false;
    };

    /// One image a pass renders into.
    struct TargetOptions
    {
        VkFormat mFormat = VK_FORMAT_UNDEFINED;
        VkFormat mSampleFormat = VK_FORMAT_UNDEFINED;
        VkImageUsageFlags mUsage = 0;
        VkImageAspectFlags mAspect = VK_IMAGE_ASPECT_COLOR_BIT;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::uint32_t mLevels = 1;
        std::uint32_t mLayers = 1;
        /// Slices of a 3D image.
        std::uint32_t mDepth = 1;
        VkImageType mType = VK_IMAGE_TYPE_2D;
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        /// The sample view reads alpha as one.
        bool mOpaqueSample = false;
        /// Never loaded or stored: tile memory where offered.
        bool mTransient = false;
    };

    /// Every aspect a barrier must name.
    VkImageAspectFlags depthAspects(VkFormat format);

    ImageHandle createTarget(const Device& device, const TargetOptions& options, std::string_view name);

    /// @note The caller waits for the device first.
    void destroyTarget(const Device& device, const ImageHandle& handle);

    /// Destroys the target and empties its handle.
    void resetTarget(const Device& device, ImageHandle& handle);

    /// Copies the layers both hold, clearing the target's others.
    void growDepthTarget(
        const Device& device, VkCommandBuffer commands, const ImageHandle& from, const ImageHandle& to);

    VkImageView createView(const Device& device, VkImage image, VkImageViewType type, VkFormat format,
        const VkImageSubresourceRange& range, const VkComponentMapping& components = {});

    /// Destroys the views that exist and empties them.
    void destroyViews(const Device& device, std::span<VkImageView> views);

    /// Scene textures with their set 1 slots.
    class Images
    {
    public:
        Images(const Device& device, Set1& set, FrameRing& ring);

        ~Images();

        Images(const Images&) = delete;

        Images& operator=(const Images&) = delete;

        /// @note Records into the ring when staging.
        ImageHandle upload(const osg::Image& image, const ImageOptions& options);

        /// Rewrites a one-level image of equal extent and format.
        void update(const ImageHandle& handle, const osg::Image& image);

        ImageHandle renderTarget(std::uint32_t width, std::uint32_t height, const SamplerOptions& options);

        void finishTarget(const ImageHandle& handle);

        void release(const ImageHandle& handle, std::uint64_t value);

        /// Shared; the registry destroys it.
        VkSampler sampler(const SamplerOptions& options);

        std::uint32_t maxVolume() const { return mMaxVolume; }

        /// Texel bytes uploaded through the staging ring.
        std::uint64_t stagedBytes() const { return mStagedBytes; }

        /// Samplers made; any thread reads it.
        std::uint32_t samplers() const { return mSamplerCount.load(std::memory_order_relaxed); }

        /// BC textures upload as decoded texels.
        bool decodesBlocks() const { return mDecodesBlocks; }

    private:
        bool samples(VkFormat format);

        const Device& mDevice;
        Set1& mSet;
        FrameRing& mRing;
        PFN_vkCopyMemoryToImage mCopyMemory = nullptr;
        PFN_vkTransitionImageLayout mTransition = nullptr;
        std::uint32_t mMaxDimension = 0;
        std::uint32_t mMaxVolume = 0;
        std::uint64_t mStagedBytes = 0;
        std::map<SamplerOptions, VkSampler> mSamplers;
        std::atomic<std::uint32_t> mSamplerCount{ 0 };
        std::set<unsigned> mReported;
        std::map<VkFormat, bool> mSampled;
        bool mDecodesBlocks = false;
        std::uint32_t mDecoded = 0;
        std::chrono::steady_clock::duration mDecodeTime{};
    };
}

#endif
