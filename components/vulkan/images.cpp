#include "images.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include <osg/Image>
#include <osg/Texture>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>

#include "blockdecode.hpp"
#include "commands.hpp"

namespace Vulkan
{
    namespace
    {
        /// Packed sources the CPU widens to bytes.
        enum class Widen
        {
            None,
            Rgb332,
            Bgra4444,
            Luminance16,
            LuminanceAlpha16,
        };

        /// What a source image becomes here.
        struct SourceFormat
        {
            VkFormat mFormat = VK_FORMAT_UNDEFINED;
            std::uint32_t mBlockWidth = 1;
            std::uint32_t mBlockBytes = 4;
            bool mExpand = false;
            bool mSwapRedBlue = false;
            VkComponentMapping mComponents{};
            Widen mWiden = Widen::None;
        };

        /// An RGB texture reads alpha as one.
        SourceFormat readOpaque(const osg::Image& image, SourceFormat format)
        {
            const unsigned pixels = image.getPixelFormat();
            if (image.getInternalTextureFormat() == GL_RGB && (pixels == GL_RGBA || pixels == GL_BGRA))
                format.mComponents.a = VK_COMPONENT_SWIZZLE_ONE;
            return format;
        }

        /// The packed and 16-bit types OSG's DDS reader emits.
        SourceFormat pickPacked(unsigned pixels, unsigned type)
        {
            const VkComponentMapping luminance{ VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                VK_COMPONENT_SWIZZLE_ONE };
            if (type == GL_UNSIGNED_SHORT_5_6_5 && pixels == GL_RGB)
                return SourceFormat{ VK_FORMAT_R5G6B5_UNORM_PACK16, 1, 2, false, false };
            if (type == GL_UNSIGNED_SHORT_1_5_5_5_REV && pixels == GL_BGRA)
                return SourceFormat{ VK_FORMAT_A1R5G5B5_UNORM_PACK16, 1, 2, false, false };
            if (type == GL_UNSIGNED_INT_2_10_10_10_REV && pixels == GL_RGBA)
                return SourceFormat{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, 1, 4, false, false };
            if (type == GL_UNSIGNED_INT_2_10_10_10_REV && pixels == GL_BGRA)
            {
                // Blue sits in the low bits here.
                SourceFormat format{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, 1, 4, false, false };
                format.mComponents.r = VK_COMPONENT_SWIZZLE_B;
                format.mComponents.b = VK_COMPONENT_SWIZZLE_R;
                return format;
            }
            if (type == GL_UNSIGNED_SHORT_4_4_4_4_REV && pixels == GL_BGRA)
                return SourceFormat{ VK_FORMAT_R8G8B8A8_UNORM, 1, 4, false, false, {}, Widen::Bgra4444 };
            if (type == GL_UNSIGNED_BYTE_3_3_2 && pixels == GL_RGB)
                return SourceFormat{ VK_FORMAT_R8G8B8A8_UNORM, 1, 4, false, false, {}, Widen::Rgb332 };
            if (type == GL_UNSIGNED_SHORT && pixels == GL_LUMINANCE)
                return SourceFormat{ VK_FORMAT_R8_UNORM, 1, 1, false, false, luminance, Widen::Luminance16 };
            if (type == GL_UNSIGNED_SHORT && pixels == GL_LUMINANCE_ALPHA)
            {
                SourceFormat format{ VK_FORMAT_R8G8_UNORM, 1, 2, false, false, luminance, Widen::LuminanceAlpha16 };
                format.mComponents.a = VK_COMPONENT_SWIZZLE_G;
                return format;
            }
            return SourceFormat{};
        }

        SourceFormat pickFormat(const osg::Image& image, bool colour)
        {
            const unsigned pixels = image.getPixelFormat();
            const unsigned type = image.getDataType();
            const auto plain = [&](VkFormat linear, VkFormat srgb, std::uint32_t bytes) {
                return SourceFormat{ colour ? srgb : linear, 1, bytes, false, false };
            };
            const auto block = [&](VkFormat linear, VkFormat srgb, std::uint32_t bytes) {
                return SourceFormat{ colour ? srgb : linear, 4, bytes, false, false };
            };

            switch (pixels)
            {
                case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
                    return block(VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_FORMAT_BC1_RGB_SRGB_BLOCK, 8);
                case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
                    return block(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8);
                case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
                    return block(VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK, 16);
                case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
                    return block(VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK, 16);
                case GL_COMPRESSED_RGBA_BPTC_UNORM:
                case GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM:
                    return block(VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK, 16);
                case GL_COMPRESSED_RGB8_ETC2:
                    return block(VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, 8);
                case GL_COMPRESSED_RGBA8_ETC2_EAC:
                    return block(VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, 16);
                case GL_COMPRESSED_RGBA_ASTC_4x4_KHR:
                    return block(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 16);
                // No sRGB form exists for these.
                case GL_COMPRESSED_RED_RGTC1_EXT:
                    return block(VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, 8);
                case GL_COMPRESSED_RED_GREEN_RGTC2_EXT:
                    return block(VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK, 16);
                default:
                    break;
            }

            if (const SourceFormat packed = pickPacked(pixels, type); packed.mFormat != VK_FORMAT_UNDEFINED)
                return readOpaque(image, packed);

            if (type == GL_UNSIGNED_BYTE)
            {
                switch (pixels)
                {
                    case GL_RGBA:
                        return readOpaque(image, plain(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4));
                    case GL_BGRA:
                    {
                        SourceFormat format = plain(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4);
                        format.mSwapRedBlue = true;
                        return readOpaque(image, format);
                    }
                    case GL_RGB:
                    case GL_BGR:
                    {
                        // R8G8B8 is not a required format.
                        SourceFormat format = plain(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4);
                        format.mExpand = true;
                        format.mSwapRedBlue = pixels == GL_BGR;
                        return format;
                    }
                    case GL_RED:
                        return plain(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, 1);
                    case GL_LUMINANCE:
                    {
                        SourceFormat format = plain(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, 1);
                        // Luminance reads r,r,r,1.
                        format.mComponents = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                            VK_COMPONENT_SWIZZLE_ONE };
                        return format;
                    }
                    case GL_ALPHA:
                    {
                        SourceFormat format{ VK_FORMAT_R8_UNORM, 1, 1, false, false };
                        format.mComponents = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                            VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
                        return format;
                    }
                    case GL_RG:
                        return plain(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB, 2);
                    case GL_LUMINANCE_ALPHA:
                    {
                        SourceFormat format = plain(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB, 2);
                        // Luminance alpha reads r,r,r,g.
                        format.mComponents = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                            VK_COMPONENT_SWIZZLE_G };
                        return format;
                    }
                    default:
                        break;
                }
            }
            if (type == GL_HALF_FLOAT && pixels == GL_RGBA)
                return SourceFormat{ VK_FORMAT_R16G16B16A16_SFLOAT, 1, 8, false, false };
            if (type == GL_FLOAT && (pixels == GL_RED || pixels == GL_LUMINANCE))
                return SourceFormat{ VK_FORMAT_R32_SFLOAT, 1, 4, false, false };

            return SourceFormat{};
        }

        VkDeviceSize levelSize(const SourceFormat& format, std::uint32_t width, std::uint32_t height)
        {
            const VkDeviceSize blocks = (width + format.mBlockWidth - 1) / format.mBlockWidth;
            const VkDeviceSize rows = (height + format.mBlockWidth - 1) / format.mBlockWidth;
            return blocks * rows * format.mBlockBytes;
        }

        std::uint32_t mipLevels(std::uint32_t width, std::uint32_t height)
        {
            std::uint32_t levels = 1;
            while (width > 1 || height > 1)
            {
                width = std::max(1u, width / 2);
                height = std::max(1u, height / 2);
                ++levels;
            }
            return levels;
        }

        std::uint16_t readShort(const std::byte* source)
        {
            std::uint16_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return value;
        }

        std::byte widenField(unsigned value, unsigned bits)
        {
            const unsigned top = (1u << bits) - 1u;
            return static_cast<std::byte>((value * 255u + top / 2u) / top);
        }

        std::vector<std::byte> widenPixels(Widen widen, const std::byte* source, std::size_t pixels)
        {
            const std::size_t outputs = widen == Widen::Luminance16 ? 1 : widen == Widen::LuminanceAlpha16 ? 2 : 4;
            std::vector<std::byte> result(pixels * outputs);
            for (std::size_t pixel = 0; pixel < pixels; ++pixel)
            {
                std::byte* out = result.data() + pixel * outputs;
                switch (widen)
                {
                    case Widen::Rgb332:
                    {
                        const unsigned value = std::to_integer<unsigned>(source[pixel]);
                        out[0] = widenField(value >> 5, 3);
                        out[1] = widenField((value >> 2) & 7u, 3);
                        out[2] = widenField(value & 3u, 2);
                        out[3] = std::byte{ 255 };
                        break;
                    }
                    case Widen::Bgra4444:
                    {
                        const unsigned value = readShort(source + pixel * 2);
                        out[0] = widenField((value >> 8) & 15u, 4);
                        out[1] = widenField((value >> 4) & 15u, 4);
                        out[2] = widenField(value & 15u, 4);
                        out[3] = widenField(value >> 12, 4);
                        break;
                    }
                    case Widen::Luminance16:
                        out[0] = widenField(readShort(source + pixel * 2), 16);
                        break;
                    case Widen::LuminanceAlpha16:
                        out[0] = widenField(readShort(source + pixel * 4), 16);
                        out[1] = widenField(readShort(source + pixel * 4 + 2), 16);
                        break;
                    case Widen::None:
                        break;
                }
            }
            return result;
        }

        /// Widens three channels and swaps the ends.
        std::vector<std::byte> convertPixels(const std::byte* source, std::size_t pixels, bool expand, bool swap)
        {
            const std::size_t sourceStep = expand ? 3 : 4;
            std::vector<std::byte> result(pixels * 4);
            for (std::size_t pixel = 0; pixel < pixels; ++pixel)
            {
                const std::byte* in = source + pixel * sourceStep;
                std::byte* out = result.data() + pixel * 4;
                out[0] = swap ? in[2] : in[0];
                out[1] = in[1];
                out[2] = swap ? in[0] : in[2];
                out[3] = expand ? std::byte{ 255 } : in[3];
            }
            return result;
        }

        void barrierImage(const Commands& dispatch, VkCommandBuffer commands, VkImage image, VkImageLayout from,
            VkImageLayout to, std::uint32_t level, std::uint32_t levels, VkPipelineStageFlags2 sourceStage,
            VkAccessFlags2 sourceAccess, VkPipelineStageFlags2 destinationStage, VkAccessFlags2 destinationAccess)
        {
            dispatch.barrier(commands,
                imageBarrier(image, { VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1 }, from, to, sourceStage,
                    sourceAccess, destinationStage, destinationAccess));
        }

        void barrierImage(const Commands& dispatch, VkCommandBuffer commands, VkImage image, VkImageLayout from,
            VkImageLayout to, std::uint32_t level, std::uint32_t levels)
        {
            barrierImage(dispatch, commands, image, from, to, level, levels, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        }

        void blitMips(const Commands& dispatch, VkCommandBuffer commands, const ImageHandle& handle)
        {
            for (std::uint32_t level = 1; level < handle.mLevels; ++level)
            {
                const VkImageBlit2 blit = imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 },
                    { static_cast<std::int32_t>(std::max(1u, handle.mWidth >> (level - 1))),
                        static_cast<std::int32_t>(std::max(1u, handle.mHeight >> (level - 1))),
                        static_cast<std::int32_t>(std::max(1u, handle.mDepth >> (level - 1))) },
                    { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 },
                    { static_cast<std::int32_t>(std::max(1u, handle.mWidth >> level)),
                        static_cast<std::int32_t>(std::max(1u, handle.mHeight >> level)),
                        static_cast<std::int32_t>(std::max(1u, handle.mDepth >> level)) });
                dispatch.blitImage(commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, handle.mImage,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit, VK_FILTER_LINEAR);
                barrierImage(dispatch, commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, level, 1, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            }
        }

        osg::ref_ptr<osg::Image> makeMagenta()
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE);
            unsigned char* data = image->data();
            data[0] = 255;
            data[1] = 0;
            data[2] = 255;
            data[3] = 255;
            return image;
        }
    }

    Images::Images(const Device& device, Set1& set, FrameRing& ring)
        : mDevice(device)
        , mSet(set)
        , mRing(ring)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device.physical(), &properties);
        mMaxDimension = properties.limits.maxImageDimension2D;
        mMaxVolume = properties.limits.maxImageDimension3D;
        mDecodesBlocks = !samples(VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
        if (!device.caps().mHostImageCopy)
            return;
        mCopyMemory
            = reinterpret_cast<PFN_vkCopyMemoryToImage>(vkGetDeviceProcAddr(device.handle(), "vkCopyMemoryToImage"));
        mTransition = reinterpret_cast<PFN_vkTransitionImageLayout>(
            vkGetDeviceProcAddr(device.handle(), "vkTransitionImageLayout"));

        // Host copies need their layouts listed.
        VkPhysicalDeviceHostImageCopyProperties copy{};
        copy.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES;
        VkPhysicalDeviceProperties2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        query.pNext = &copy;
        vkGetPhysicalDeviceProperties2(device.physical(), &query);
        std::vector<VkImageLayout> sources(copy.copySrcLayoutCount);
        std::vector<VkImageLayout> targets(copy.copyDstLayoutCount);
        copy.pCopySrcLayouts = sources.data();
        copy.pCopyDstLayouts = targets.data();
        vkGetPhysicalDeviceProperties2(device.physical(), &query);
        const auto listed = [](const std::vector<VkImageLayout>& layouts, VkImageLayout layout) {
            return std::find(layouts.begin(), layouts.end(), layout) != layouts.end();
        };
        if (!listed(targets, VK_IMAGE_LAYOUT_GENERAL) || !listed(targets, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            || !listed(sources, VK_IMAGE_LAYOUT_GENERAL))
        {
            Log(Debug::Info) << "Host image copy lacks the layouts, uploading through staging";
            mCopyMemory = nullptr;
            mTransition = nullptr;
        }
    }

    Images::~Images()
    {
        if (mDecoded != 0)
            Log(Debug::Info) << "Decoded " << mDecoded << " block textures in "
                             << std::chrono::duration_cast<std::chrono::milliseconds>(mDecodeTime).count() << " ms";
        for (const auto& [options, sampler] : mSamplers)
            vkDestroySampler(mDevice.handle(), sampler, nullptr);
    }

    bool Images::samples(VkFormat format)
    {
        const auto [found, inserted] = mSampled.try_emplace(format, false);
        if (inserted)
        {
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(mDevice.physical(), format, &properties);
            constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            found->second = (properties.optimalTilingFeatures & needed) == needed;
        }
        return found->second;
    }

    VkSampler Images::sampler(const SamplerOptions& options)
    {
        const auto found = mSamplers.find(options);
        if (found != mSamplers.end())
            return found->second;

        const float limit = mDevice.caps().mMaxAnisotropy;
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = options.mMagFilter;
        info.minFilter = options.mMinFilter;
        info.mipmapMode = options.mMipmaps;
        info.addressModeU = options.mWrapS;
        info.addressModeV = options.mWrapT;
        info.addressModeW = options.mWrapR;
        info.anisotropyEnable = options.mAnisotropy > 1 ? VK_TRUE : VK_FALSE;
        info.maxAnisotropy = std::min(options.mAnisotropy, limit);
        info.maxLod = options.mMaxLod;
        VkSampler sampler = VK_NULL_HANDLE;
        check(vkCreateSampler(mDevice.handle(), &info, nullptr, &sampler), "vkCreateSampler");
        mDevice.setName(objectHandle(sampler), VK_OBJECT_TYPE_SAMPLER, "texture sampler");
        mSamplers.emplace(options, sampler);
        mSamplerCount.fetch_add(1, std::memory_order_relaxed);
        return sampler;
    }

    VkImageAspectFlags depthAspects(VkFormat format)
    {
        VkImageAspectFlags result = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (format == VK_FORMAT_D16_UNORM_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT
            || format == VK_FORMAT_D32_SFLOAT_S8_UINT)
            result |= VK_IMAGE_ASPECT_STENCIL_BIT;
        return result;
    }

    ImageHandle createTarget(const Device& device, const TargetOptions& options, std::string_view name)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = options.mType;
        imageInfo.format = options.mFormat;
        imageInfo.extent = { options.mWidth, options.mHeight, options.mDepth };
        imageInfo.mipLevels = options.mLevels;
        imageInfo.arrayLayers = options.mLayers;
        imageInfo.samples = options.mSamples;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = options.mUsage;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        const std::array formats{ options.mFormat, options.mSampleFormat };
        VkImageFormatListCreateInfo formatList{};
        if (options.mSampleFormat != VK_FORMAT_UNDEFINED)
        {
            imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            formatList.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
            formatList.viewFormatCount = static_cast<std::uint32_t>(formats.size());
            formatList.pViewFormats = formats.data();
            imageInfo.pNext = &formatList;
        }

        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
        if (options.mTransient)
        {
            imageInfo.usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
            memoryInfo.usage = VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED;
        }

        ImageHandle handle;
        handle.mSamples = options.mSamples;
        handle.mFormat = options.mFormat;
        handle.mLevels = options.mLevels;
        handle.mLayers = options.mLayers;
        handle.mWidth = options.mWidth;
        handle.mHeight = options.mHeight;
        handle.mDepth = options.mDepth;
        const Diagnostics::InFlightCall call(
            Diagnostics::DriverCall::Allocation, name, options.mWidth, options.mHeight);
        VkResult result
            = vmaCreateImage(device.allocator(), &imageInfo, &memoryInfo, &handle.mImage, &handle.mMemory, nullptr);
        handle.mLazy = options.mTransient && result == VK_SUCCESS;
        // Without lazy memory the image takes device memory.
        if (options.mTransient && result != VK_SUCCESS)
        {
            memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
            result
                = vmaCreateImage(device.allocator(), &imageInfo, &memoryInfo, &handle.mImage, &handle.mMemory, nullptr);
        }
        check(result, "vmaCreateImage");
        device.commands().addImage(handle.mImage, imageInfo);
        device.setName(objectHandle(handle.mImage), VK_OBJECT_TYPE_IMAGE, name);

        VkImageViewType type = options.mLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        if (options.mType == VK_IMAGE_TYPE_3D)
            type = VK_IMAGE_VIEW_TYPE_3D;
        VkImageSubresourceRange range{ options.mAspect, 0, options.mLevels, 0, options.mLayers };
        handle.mView = createView(device, handle.mImage, type, options.mFormat, range);
        device.setName(objectHandle(handle.mView), VK_OBJECT_TYPE_IMAGE_VIEW, name);

        handle.mSampleView = handle.mView;
        VkComponentMapping components{};
        // A sampler takes one aspect.
        if ((options.mAspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 && (options.mAspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0)
            range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        else if (options.mOpaqueSample)
            components.a = VK_COMPONENT_SWIZZLE_ONE;
        else if (options.mSampleFormat == VK_FORMAT_UNDEFINED)
            return handle;
        const VkFormat sampled = options.mSampleFormat != VK_FORMAT_UNDEFINED ? options.mSampleFormat : options.mFormat;
        handle.mSampleView = createView(device, handle.mImage, type, sampled, range, components);
        device.setName(objectHandle(handle.mSampleView), VK_OBJECT_TYPE_IMAGE_VIEW, name);
        return handle;
    }

    void destroyTarget(const Device& device, const ImageHandle& handle)
    {
        if (handle.mImage == VK_NULL_HANDLE)
            return;
        if (handle.mSampleView != handle.mView)
            device.commands().destroyView(handle.mSampleView, nullptr);
        device.commands().destroyView(handle.mView, nullptr);
        device.commands().removeImage(handle.mImage);
        vmaDestroyImage(device.allocator(), handle.mImage, handle.mMemory);
    }

    void resetTarget(const Device& device, ImageHandle& handle)
    {
        destroyTarget(device, handle);
        handle = {};
    }

    void growDepthTarget(const Device& device, VkCommandBuffer commands, const ImageHandle& from, const ImageHandle& to)
    {
        const Commands& dispatch = device.commands();
        const VkImageAspectFlags aspects = depthAspects(to.mFormat);
        const bool fits = from.mImage != VK_NULL_HANDLE && from.mWidth == to.mWidth && from.mHeight == to.mHeight;
        const std::uint32_t kept = fits ? std::min(from.mLayers, to.mLayers) : 0;
        constexpr VkPipelineStageFlags2 readers
            = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr VkPipelineStageFlags2 transfers = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
        const std::array open{
            imageBarrier(to.mImage, { aspects, 0, 1, 0, to.mLayers }, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, transfers,
                VK_ACCESS_2_TRANSFER_WRITE_BIT),
            imageBarrier(from.mImage, { aspects, 0, 1, 0, kept }, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT),
        };
        dispatch.barrier(commands, std::span<const VkImageMemoryBarrier2>(open.data(), kept > 0 ? 2 : 1));
        if (kept > 0)
            dispatch.copyImage(commands, from.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                imageCopy({ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, kept }, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, kept },
                    { to.mWidth, to.mHeight, 1 }));
        if (kept < to.mLayers)
        {
            // Grown layers read the far plane.
            const VkClearDepthStencilValue far{ 1.f, 0 };
            const VkImageSubresourceRange range{ aspects, 0, 1, kept, to.mLayers - kept };
            vkCmdClearDepthStencilImage(commands, to.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &range);
        }
        dispatch.barrier(commands,
            imageBarrier(to.mImage, { aspects, 0, 1, 0, to.mLayers }, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, transfers, VK_ACCESS_2_TRANSFER_WRITE_BIT, readers,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
    }

    VkImageView createView(const Device& device, VkImage image, VkImageViewType type, VkFormat format,
        const VkImageSubresourceRange& range, const VkComponentMapping& components)
    {
        VkImageViewCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.image = image;
        info.viewType = type;
        info.format = format;
        info.components = components;
        info.subresourceRange = range;
        VkImageView view = VK_NULL_HANDLE;
        check(device.commands().createView(&info, nullptr, &view), "vkCreateImageView");
        return view;
    }

    void destroyViews(const Device& device, std::span<VkImageView> views)
    {
        for (VkImageView& view : views)
            if (view != VK_NULL_HANDLE)
                device.commands().destroyView(std::exchange(view, VK_NULL_HANDLE), nullptr);
    }

    ImageHandle Images::upload(const osg::Image& image, const ImageOptions& options)
    {
        SourceFormat format = pickFormat(image, options.mColour);
        // Blocks the device cannot sample decode to texels.
        VkFormat blocks = VK_FORMAT_UNDEFINED;
        if (format.mBlockWidth > 1 && !samples(format.mFormat))
        {
            blocks = format.mFormat;
            const VkFormat decoded = decodedFormat(blocks);
            const std::uint32_t texel = decoded == VK_FORMAT_R8_UNORM ? 1 : decoded == VK_FORMAT_R8G8_UNORM ? 2 : 4;
            format = SourceFormat{ decoded, 1, texel, false, false };
            if (decoded != VK_FORMAT_UNDEFINED && mDecoded == 0)
                Log(Debug::Info) << "The device lacks BC formats; decoding them on the CPU";
        }
        const osg::Image* source = &image;
        osg::ref_ptr<osg::Image> replacement;
        if (format.mFormat == VK_FORMAT_UNDEFINED)
        {
            if (mReported.insert(image.getPixelFormat()).second)
                Log(Debug::Warning) << "Unsupported texture format " << image.getPixelFormat();
            replacement = makeMagenta();
            source = replacement.get();
            format = pickFormat(*source, false);
            blocks = VK_FORMAT_UNDEFINED;
        }
        else if (image.s() <= 0 || image.t() <= 0 || image.r() <= 0
            || static_cast<std::uint32_t>(std::max(image.s(), image.t())) > mMaxDimension
            || (options.mType == VK_IMAGE_TYPE_3D
                && static_cast<std::uint32_t>(std::max({ image.s(), image.t(), image.r() })) > mMaxVolume))
        {
            Log(Debug::Warning) << "Texture size " << image.s() << "x" << image.t() << " exceeds the device limit";
            replacement = makeMagenta();
            source = replacement.get();
            format = pickFormat(*source, false);
            blocks = VK_FORMAT_UNDEFINED;
        }

        const std::uint32_t width = static_cast<std::uint32_t>(source->s());
        const std::uint32_t height = static_cast<std::uint32_t>(source->t());
        const std::uint32_t depth
            = options.mType == VK_IMAGE_TYPE_3D ? static_cast<std::uint32_t>(std::max(source->r(), 1)) : 1;
        const std::uint32_t chain = mipLevels(std::max(width, depth), height);
        // NiPixelData can list more levels than the chain holds.
        const std::uint32_t supplied = std::clamp(static_cast<std::uint32_t>(source->getNumMipmapLevels()), 1u, chain);
        const bool blittable = format.mBlockWidth == 1;
        const std::uint32_t levels = options.mSingleLevel ? 1 : (supplied > 1 ? supplied : (blittable ? chain : 1));

        bool hostable = false;
        if (mCopyMemory != nullptr && mTransition != nullptr && !options.mStaging)
        {
            VkFormatProperties3 properties3{};
            properties3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
            VkFormatProperties2 properties{};
            properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
            properties.pNext = &properties3;
            vkGetPhysicalDeviceFormatProperties2(mDevice.physical(), format.mFormat, &properties);
            hostable = (properties3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT) != 0;
        }

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = options.mType;
        imageInfo.format = format.mFormat;
        imageInfo.extent = { width, height, depth };
        imageInfo.mipLevels = levels;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | (hostable ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT : 0);
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;

        ImageHandle handle;
        handle.mFormat = format.mFormat;
        handle.mLevels = levels;
        handle.mWidth = width;
        handle.mHeight = height;
        handle.mDepth = depth;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Allocation, "scene texture", width, height);
        check(vmaCreateImage(mDevice.allocator(), &imageInfo, &memoryInfo, &handle.mImage, &handle.mMemory, nullptr),
            "vmaCreateImage");
        mDevice.commands().addImage(handle.mImage, imageInfo);
        mDevice.setName(objectHandle(handle.mImage), VK_OBJECT_TYPE_IMAGE, "scene texture");

        // Recorded commands may still name a half-built image.
        const auto retire = [this](ImageHandle* built) {
            Commands* const dispatch = &mDevice.commands();
            const VmaAllocator allocator = mDevice.allocator();
            const VkImageView view = built->mView;
            const VkImage retiredImage = built->mImage;
            const VmaAllocation memory = built->mMemory;
            mRing.retire(
                [dispatch, allocator, view, retiredImage, memory] {
                    if (view != VK_NULL_HANDLE)
                        dispatch->destroyView(view, nullptr);
                    dispatch->removeImage(retiredImage);
                    vmaDestroyImage(allocator, retiredImage, memory);
                },
                mRing.submitted() + 1);
        };
        std::unique_ptr<ImageHandle, decltype(retire)> unwind(&handle, retire);

        const VkCommandBuffer commands = mRing.commands();
        const std::uint32_t written = std::min(levels, supplied);
        if (hostable)
        {
            VkHostImageLayoutTransitionInfo entry{};
            entry.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO;
            entry.image = handle.mImage;
            entry.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            entry.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            entry.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
            check(mTransition(mDevice.handle(), 1, &entry), "vkTransitionImageLayout");
        }
        else
            barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, levels);

        for (std::uint32_t level = 0; level < written; ++level)
        {
            const std::uint32_t levelWidth = std::max(1u, width >> level);
            const std::uint32_t levelHeight = std::max(1u, height >> level);
            const std::uint32_t levelDepth = std::max(1u, depth >> level);
            const std::size_t count = std::size_t{ levelWidth } * levelHeight * levelDepth;
            const std::byte* pixels
                = reinterpret_cast<const std::byte*>(supplied > 1 ? source->getMipmapData(level) : source->data());
            std::vector<std::byte> converted;
            if (blocks != VK_FORMAT_UNDEFINED)
            {
                const auto start = std::chrono::steady_clock::now();
                converted = decodeBlocks(blocks, pixels, levelWidth, levelHeight, levelDepth);
                mDecodeTime += std::chrono::steady_clock::now() - start;
                pixels = converted.data();
            }
            else if (format.mWiden != Widen::None)
            {
                converted = widenPixels(format.mWiden, pixels, count);
                pixels = converted.data();
            }
            else if (format.mExpand || format.mSwapRedBlue)
            {
                converted = convertPixels(pixels, count, format.mExpand, format.mSwapRedBlue);
                pixels = converted.data();
            }
            const VkDeviceSize bytes = levelSize(format, levelWidth, levelHeight) * levelDepth;

            if (hostable)
            {
                VkMemoryToImageCopy region{};
                region.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY;
                region.pHostPointer = pixels;
                region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
                region.imageExtent = { levelWidth, levelHeight, levelDepth };

                VkCopyMemoryToImageInfo copy{};
                copy.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO;
                copy.dstImage = handle.mImage;
                copy.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
                copy.regionCount = 1;
                copy.pRegions = &region;
                check(mCopyMemory(mDevice.handle(), &copy), "vkCopyMemoryToImage");
                continue;
            }

            const StagingAllocation staging = mRing.allocate(bytes, 16);
            std::memcpy(staging.mMapped, pixels, static_cast<std::size_t>(bytes));
            mStagedBytes += bytes;

            mDevice.commands().copyBufferToImage(commands, staging.mBuffer, handle.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                bufferImageCopy(staging.mOffset, { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 }, {},
                    { levelWidth, levelHeight, levelDepth }));
        }

        if (blocks != VK_FORMAT_UNDEFINED)
            ++mDecoded;

        if (levels > written)
        {
            const VkImageLayout filled = hostable ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrierImage(
                mDevice.commands(), commands, handle.mImage, filled, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
            if (hostable)
                barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, levels - 1);

            blitMips(mDevice.commands(), commands, handle);
            barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, levels);
        }
        else if (hostable)
        {
            VkHostImageLayoutTransitionInfo entry{};
            entry.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO;
            entry.image = handle.mImage;
            entry.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            entry.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            entry.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
            check(mTransition(mDevice.handle(), 1, &entry), "vkTransitionImageLayout");
        }
        else
            barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, levels);

        handle.mView = createView(mDevice, handle.mImage,
            options.mType == VK_IMAGE_TYPE_1D
                ? VK_IMAGE_VIEW_TYPE_1D
                : (options.mType == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D),
            format.mFormat, { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 }, format.mComponents);
        mDevice.setName(objectHandle(handle.mView), VK_OBJECT_TYPE_IMAGE_VIEW, "scene texture view");

        handle.mSampler = sampler(options.mSampler);
        handle.mSlot = mSet.acquire();
        mSet.write(handle.mSlot, handle.mView, handle.mSampler);
        unwind.release();
        return handle;
    }

    void Images::update(const ImageHandle& handle, const osg::Image& image)
    {
        SourceFormat format = pickFormat(image, false);
        // A colour texture may hold the sRGB form.
        if (format.mFormat != handle.mFormat)
            format = pickFormat(image, true);
        // One level is copied; a mip chain would go stale.
        if (format.mFormat != handle.mFormat || handle.mImage == VK_NULL_HANDLE || handle.mLevels != 1
            || static_cast<std::uint32_t>(image.s()) != handle.mWidth
            || static_cast<std::uint32_t>(image.t()) != handle.mHeight)
        {
            Log(Debug::Warning) << "A texture update does not fit its image";
            return;
        }

        const std::byte* pixels = reinterpret_cast<const std::byte*>(image.data());
        std::vector<std::byte> converted;
        if (format.mWiden != Widen::None)
        {
            converted = widenPixels(format.mWiden, pixels, std::size_t{ handle.mWidth } * handle.mHeight);
            pixels = converted.data();
        }
        else if (format.mExpand || format.mSwapRedBlue)
        {
            converted = convertPixels(
                pixels, std::size_t{ handle.mWidth } * handle.mHeight, format.mExpand, format.mSwapRedBlue);
            pixels = converted.data();
        }
        const VkDeviceSize bytes = levelSize(format, handle.mWidth, handle.mHeight);
        const StagingAllocation staging = mRing.allocate(bytes, 16);
        std::memcpy(staging.mMapped, pixels, static_cast<std::size_t>(bytes));

        const VkCommandBuffer commands = mRing.commands();
        // A queued frame may still sample the image.
        barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, handle.mLevels, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        mDevice.commands().copyBufferToImage(commands, staging.mBuffer, handle.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            bufferImageCopy(
                staging.mOffset, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {}, { handle.mWidth, handle.mHeight, 1 }));

        barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, handle.mLevels, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    ImageHandle Images::renderTarget(std::uint32_t width, std::uint32_t height, const SamplerOptions& options)
    {
        TargetOptions target;
        target.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        target.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        target.mWidth = width;
        target.mHeight = height;
        target.mLevels = mipLevels(width, height);

        ImageHandle handle = createTarget(mDevice, target, "sampled render target");
        handle.mSampler = sampler(options);
        handle.mSlot = mSet.acquire();
        mSet.write(handle.mSlot, handle.mView, handle.mSampler);
        return handle;
    }

    void Images::finishTarget(const ImageHandle& handle)
    {
        const VkCommandBuffer commands = mRing.commands();
        if (handle.mLevels == 1)
        {
            barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            return;
        }
        barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, handle.mLevels - 1, VK_PIPELINE_STAGE_2_NONE, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        blitMips(mDevice.commands(), commands, handle);
        barrierImage(mDevice.commands(), commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, handle.mLevels, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    void Images::release(const ImageHandle& handle, std::uint64_t value)
    {
        mSet.release(handle.mSlot, value);
        Commands* const dispatch = &mDevice.commands();
        const VmaAllocator allocator = mDevice.allocator();
        const VkImageView view = handle.mView;
        const VkImage image = handle.mImage;
        const VmaAllocation memory = handle.mMemory;
        mRing.retire(
            [dispatch, allocator, view, image, memory] {
                dispatch->destroyView(view, nullptr);
                dispatch->removeImage(image);
                vmaDestroyImage(allocator, image, memory);
            },
            value);
    }
}
