#include "renderpasses.hpp"

#include "device.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <tuple>

namespace Vulkan
{
    namespace
    {
        constexpr std::size_t sMaxColours = 3;
        constexpr std::size_t sMaxAttachments = sMaxColours * 2 + 2;

        struct ImageInfo
        {
            VkImageType mType = VK_IMAGE_TYPE_2D;
            VkExtent3D mExtent{};
            std::uint32_t mLevels = 0;
            std::uint32_t mLayers = 0;
            VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        };

        struct ViewInfo
        {
            VkImage mImage = VK_NULL_HANDLE;
            VkImageViewType mType = VK_IMAGE_VIEW_TYPE_2D;
            VkFormat mFormat = VK_FORMAT_UNDEFINED;
            VkImageAspectFlags mAspects = 0;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            std::uint32_t mLevels = 0;
            std::uint32_t mLayers = 0;
            VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        };

        struct AttachmentKey
        {
            VkFormat mFormat = VK_FORMAT_UNDEFINED;
            VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
            VkAttachmentLoadOp mLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            VkAttachmentStoreOp mStore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            VkAttachmentLoadOp mStencilLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            VkAttachmentStoreOp mStencilStore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            VkImageLayout mLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImageAspectFlags mAspects = 0;

            auto fields() const
            {
                return std::tie(mFormat, mSamples, mLoad, mStore, mStencilLoad, mStencilStore, mLayout, mAspects);
            }

            bool operator<(const AttachmentKey& other) const { return fields() < other.fields(); }
        };

        struct PassKey
        {
            std::array<AttachmentKey, sMaxAttachments> mAttachments;
            std::array<std::uint32_t, sMaxColours> mColours{};
            std::array<std::uint32_t, sMaxColours> mResolves{};
            std::uint32_t mAttachmentCount = 0;
            std::uint32_t mColourCount = 0;
            std::uint32_t mDepth = VK_ATTACHMENT_UNUSED;
            std::uint32_t mDepthResolve = VK_ATTACHMENT_UNUSED;
            VkResolveModeFlagBits mDepthMode = VK_RESOLVE_MODE_NONE;
            VkResolveModeFlagBits mStencilMode = VK_RESOLVE_MODE_NONE;

            PassKey()
            {
                mColours.fill(VK_ATTACHMENT_UNUSED);
                mResolves.fill(VK_ATTACHMENT_UNUSED);
            }

            auto fields() const
            {
                return std::tie(mAttachments, mColours, mResolves, mAttachmentCount, mColourCount, mDepth,
                    mDepthResolve, mDepthMode, mStencilMode);
            }

            bool operator<(const PassKey& other) const { return fields() < other.fields(); }
        };

        struct FrameKey
        {
            std::uint64_t mPass = 0;
            std::array<std::uint64_t, sMaxAttachments> mViews{};
            std::uint32_t mAttachmentCount = 0;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            std::uint32_t mLayers = 0;

            auto fields() const { return std::tie(mPass, mViews, mAttachmentCount, mWidth, mHeight, mLayers); }

            bool operator<(const FrameKey& other) const { return fields() < other.fields(); }
        };

        struct PassBuild
        {
            PassKey mKey;
            std::array<VkImageView, sMaxAttachments> mViews{};
            std::array<VkClearValue, sMaxAttachments> mClears{};
            std::uint32_t mWidth = std::numeric_limits<std::uint32_t>::max();
            std::uint32_t mHeight = std::numeric_limits<std::uint32_t>::max();
            std::uint32_t mLayers = 0;
            VkSampleCountFlagBits mSamples = static_cast<VkSampleCountFlagBits>(0);
        };

        [[noreturn]] void fail(const char* message)
        {
            throw std::runtime_error(message);
        }

        bool validLoad(VkAttachmentLoadOp operation)
        {
            return operation == VK_ATTACHMENT_LOAD_OP_LOAD || operation == VK_ATTACHMENT_LOAD_OP_CLEAR
                || operation == VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        }

        bool validStore(VkAttachmentStoreOp operation)
        {
            return operation == VK_ATTACHMENT_STORE_OP_STORE || operation == VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }

        bool hasDepth(VkFormat format)
        {
            switch (format)
            {
                case VK_FORMAT_D16_UNORM:
                case VK_FORMAT_X8_D24_UNORM_PACK32:
                case VK_FORMAT_D32_SFLOAT:
                case VK_FORMAT_D16_UNORM_S8_UINT:
                case VK_FORMAT_D24_UNORM_S8_UINT:
                case VK_FORMAT_D32_SFLOAT_S8_UINT:
                    return true;
                default:
                    return false;
            }
        }

        bool hasStencil(VkFormat format)
        {
            return format == VK_FORMAT_S8_UINT || format == VK_FORMAT_D16_UNORM_S8_UINT
                || format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
        }

        VkImageLayout imageLayout(VkImageLayout layout, bool depth)
        {
            if (layout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)
                return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                             : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL)
                return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            return layout;
        }

        std::uint32_t mipExtent(std::uint32_t extent, std::uint32_t level)
        {
            while (level-- > 0 && extent > 1)
                extent >>= 1;
            return std::max(extent, 1u);
        }

        bool hasRendering(const void* chain)
        {
            const auto* item = static_cast<const VkBaseInStructure*>(chain);
            while (item != nullptr)
            {
                if (item->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
                    return true;
                item = item->pNext;
            }
            return false;
        }
    }

    struct RenderPasses::Impl
    {
        explicit Impl(const Device& device)
            : mDevice(device)
        {
            mProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
            VkPhysicalDeviceProperties2 properties{};
            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties.pNext = &mProperties;
            vkGetPhysicalDeviceProperties2(device.physical(), &properties);
        }

        ~Impl()
        {
            for (const auto& item : mFrames)
                vkDestroyFramebuffer(mDevice.handle(), item.second, nullptr);
            for (const auto& item : mPasses)
                vkDestroyRenderPass(mDevice.handle(), item.second, nullptr);
        }

        ViewInfo view(VkImageView handle) const
        {
            const auto found = mViews.find(handle);
            if (found == mViews.end())
                fail("Unknown rendering image view");
            return found->second;
        }

        void include(PassBuild& build, const ViewInfo& info) const
        {
            if ((info.mType != VK_IMAGE_VIEW_TYPE_2D && info.mType != VK_IMAGE_VIEW_TYPE_2D_ARRAY) || info.mLevels != 1)
                fail("Unsupported attachment view");
            if (info.mLayers < build.mLayers)
                fail("Rendering layers exceed attachment");
            build.mWidth = std::min(build.mWidth, info.mWidth);
            build.mHeight = std::min(build.mHeight, info.mHeight);
        }

        std::uint32_t add(PassBuild& build, const AttachmentKey& key, VkImageView view, const VkClearValue& clear)
        {
            if (build.mKey.mAttachmentCount == sMaxAttachments)
                fail("Too many rendering attachments");
            const std::uint32_t index = build.mKey.mAttachmentCount++;
            build.mKey.mAttachments[index] = key;
            build.mViews[index] = view;
            build.mClears[index] = clear;
            return index;
        }

        ViewInfo attachment(
            PassBuild& build, const VkRenderingAttachmentInfo& attachment, VkImageAspectFlags aspect) const
        {
            if (attachment.sType != VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO || attachment.pNext != nullptr
                || attachment.imageView == VK_NULL_HANDLE || !validLoad(attachment.loadOp)
                || !validStore(attachment.storeOp))
                fail("Unsupported rendering attachment");
            const ViewInfo result = view(attachment.imageView);
            if ((result.mAspects & aspect) == 0)
                fail("Mismatched attachment aspect");
            include(build, result);
            if (build.mSamples == 0)
                build.mSamples = result.mSamples;
            else if (build.mSamples != result.mSamples)
                fail("Mismatched attachment samples");
            return result;
        }

        ViewInfo resolve(PassBuild& build, const VkRenderingAttachmentInfo& attachment, VkImageAspectFlags aspect) const
        {
            if (attachment.resolveImageView == VK_NULL_HANDLE)
                fail("Missing resolve attachment");
            const ViewInfo result = view(attachment.resolveImageView);
            if ((result.mAspects & aspect) == 0 || result.mSamples != VK_SAMPLE_COUNT_1_BIT)
                fail("Unsupported resolve attachment");
            include(build, result);
            return result;
        }

        void addColours(PassBuild& build, const VkRenderingInfo& info)
        {
            if (info.colorAttachmentCount > sMaxColours
                || (info.colorAttachmentCount != 0 && info.pColorAttachments == nullptr))
                fail("Too many color attachments");
            build.mKey.mColourCount = info.colorAttachmentCount;
            for (std::uint32_t slot = 0; slot < info.colorAttachmentCount; ++slot)
            {
                const VkRenderingAttachmentInfo& attachment = info.pColorAttachments[slot];
                // A null view leaves the slot unused.
                if (attachment.imageView == VK_NULL_HANDLE)
                    continue;
                const ViewInfo source = this->attachment(build, attachment, VK_IMAGE_ASPECT_COLOR_BIT);
                if (hasDepth(source.mFormat) || hasStencil(source.mFormat))
                    fail("Unsupported color attachment");
                AttachmentKey key;
                key.mFormat = source.mFormat;
                key.mSamples = source.mSamples;
                key.mLoad = attachment.loadOp;
                key.mStore = attachment.storeOp;
                key.mLayout = imageLayout(attachment.imageLayout, false);
                key.mAspects = VK_IMAGE_ASPECT_COLOR_BIT;
                build.mKey.mColours[slot] = add(build, key, attachment.imageView, attachment.clearValue);

                if (attachment.resolveMode == VK_RESOLVE_MODE_NONE)
                    continue;
                if (attachment.resolveMode != VK_RESOLVE_MODE_AVERAGE_BIT || source.mSamples == VK_SAMPLE_COUNT_1_BIT)
                    fail("Unsupported color resolve mode");
                const ViewInfo target = resolve(build, attachment, VK_IMAGE_ASPECT_COLOR_BIT);
                if (target.mFormat != source.mFormat)
                    fail("Mismatched resolve format");
                key.mSamples = VK_SAMPLE_COUNT_1_BIT;
                key.mLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                key.mStore = VK_ATTACHMENT_STORE_OP_STORE;
                key.mLayout = imageLayout(attachment.resolveImageLayout, false);
                build.mKey.mResolves[slot] = add(build, key, attachment.resolveImageView, {});
            }
        }

        void checkModes(
            VkResolveModeFlagBits depth, VkResolveModeFlagBits stencil, bool depthAspect, bool stencilAspect) const
        {
            const VkResolveModeFlags depthFlag = static_cast<VkResolveModeFlags>(depth);
            const VkResolveModeFlags stencilFlag = static_cast<VkResolveModeFlags>(stencil);
            if (depth != VK_RESOLVE_MODE_NONE && (mProperties.supportedDepthResolveModes & depthFlag) != depthFlag)
                fail("Unsupported depth resolve mode");
            if (stencil != VK_RESOLVE_MODE_NONE
                && (mProperties.supportedStencilResolveModes & stencilFlag) != stencilFlag)
                fail("Unsupported stencil resolve mode");
            if (!depthAspect || !stencilAspect || depth == stencil)
                return;
            const bool oneNone = depth == VK_RESOLVE_MODE_NONE || stencil == VK_RESOLVE_MODE_NONE;
            if ((oneNone && !mProperties.independentResolveNone) || (!oneNone && !mProperties.independentResolve))
                fail("Unsupported independent resolve modes");
        }

        void addDepth(PassBuild& build, const VkRenderingInfo& info)
        {
            const VkRenderingAttachmentInfo* depth = info.pDepthAttachment;
            const VkRenderingAttachmentInfo* stencil = info.pStencilAttachment;
            if (depth == nullptr && stencil == nullptr)
                return;
            if ((depth != nullptr && depth->imageView == VK_NULL_HANDLE)
                || (stencil != nullptr && stencil->imageView == VK_NULL_HANDLE))
                fail("Missing depth stencil attachment");
            if (depth != nullptr && stencil != nullptr && depth->imageView != stencil->imageView)
                fail("Unsupported depth stencil pairing");

            const VkRenderingAttachmentInfo& primary = depth != nullptr ? *depth : *stencil;
            const bool depthAspect = depth != nullptr;
            const bool stencilAspect = stencil != nullptr;
            const VkImageAspectFlags primaryAspect
                = depthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
            const ViewInfo source = attachment(build, primary, primaryAspect);
            if ((depthAspect && !hasDepth(source.mFormat)) || (stencilAspect && !hasStencil(source.mFormat)))
                fail("Mismatched depth stencil format");
            if (stencil != nullptr)
            {
                if (stencil->sType != VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO || stencil->pNext != nullptr
                    || !validLoad(stencil->loadOp) || !validStore(stencil->storeOp)
                    || (source.mAspects & VK_IMAGE_ASPECT_STENCIL_BIT) == 0)
                    fail("Unsupported stencil attachment");
                if (depth != nullptr
                    && imageLayout(depth->imageLayout, true) != imageLayout(stencil->imageLayout, true))
                    fail("Unsupported depth stencil layouts");
            }

            AttachmentKey key;
            key.mFormat = source.mFormat;
            key.mSamples = source.mSamples;
            key.mLoad = depth != nullptr ? depth->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            key.mStore = depth != nullptr ? depth->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            key.mStencilLoad = stencil != nullptr ? stencil->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            key.mStencilStore = stencil != nullptr ? stencil->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            key.mLayout = imageLayout(primary.imageLayout, true);
            key.mAspects
                = (depthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencilAspect ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            VkClearValue clear{};
            if (depth != nullptr)
                clear.depthStencil.depth = depth->clearValue.depthStencil.depth;
            if (stencil != nullptr)
                clear.depthStencil.stencil = stencil->clearValue.depthStencil.stencil;
            build.mKey.mDepth = add(build, key, primary.imageView, clear);

            const VkResolveModeFlagBits depthMode = depth != nullptr ? depth->resolveMode : VK_RESOLVE_MODE_NONE;
            const VkResolveModeFlagBits stencilMode = stencil != nullptr ? stencil->resolveMode : VK_RESOLVE_MODE_NONE;
            checkModes(depthMode, stencilMode, depthAspect, stencilAspect);
            build.mKey.mDepthMode = depthMode;
            build.mKey.mStencilMode = stencilMode;
            if (depthMode == VK_RESOLVE_MODE_NONE && stencilMode == VK_RESOLVE_MODE_NONE)
                return;
            if (source.mSamples == VK_SAMPLE_COUNT_1_BIT)
                fail("Unsupported depth resolve samples");

            const VkRenderingAttachmentInfo& resolving = depthMode != VK_RESOLVE_MODE_NONE ? *depth : *stencil;
            if (depthMode != VK_RESOLVE_MODE_NONE && stencilMode != VK_RESOLVE_MODE_NONE
                && (depth->resolveImageView != stencil->resolveImageView
                    || imageLayout(depth->resolveImageLayout, true) != imageLayout(stencil->resolveImageLayout, true)))
                fail("Unsupported resolve pairing");
            const VkImageAspectFlags resolveAspect
                = depthMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
            const ViewInfo target = resolve(build, resolving, resolveAspect);
            if (target.mFormat != source.mFormat
                || (depthMode != VK_RESOLVE_MODE_NONE && (target.mAspects & VK_IMAGE_ASPECT_DEPTH_BIT) == 0)
                || (stencilMode != VK_RESOLVE_MODE_NONE && (target.mAspects & VK_IMAGE_ASPECT_STENCIL_BIT) == 0))
                fail("Mismatched resolve format");
            key.mSamples = VK_SAMPLE_COUNT_1_BIT;
            key.mLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            key.mStore
                = depthMode != VK_RESOLVE_MODE_NONE ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            key.mStencilLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            key.mStencilStore
                = stencilMode != VK_RESOLVE_MODE_NONE ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            key.mLayout = imageLayout(resolving.resolveImageLayout, true);
            key.mAspects = (depthMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                | (stencilMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            build.mKey.mDepthResolve = add(build, key, resolving.resolveImageView, {});
        }

        PassBuild buildPass(const VkRenderingInfo& info)
        {
            if (info.sType != VK_STRUCTURE_TYPE_RENDERING_INFO || info.pNext != nullptr)
                fail("Unsupported rendering chain");
            if (info.flags != 0)
                fail("Unsupported rendering flags");
            if (info.viewMask != 0)
                fail("Unsupported rendering view mask");
            if (info.layerCount == 0)
                fail("Missing rendering layers");
            PassBuild result;
            result.mLayers = info.layerCount;
            addColours(result, info);
            addDepth(result, info);
            if (result.mKey.mAttachmentCount == 0)
                fail("Rendering has no attachments");
            if (info.renderArea.offset.x < 0 || info.renderArea.offset.y < 0 || info.renderArea.extent.width == 0
                || info.renderArea.extent.height == 0
                || static_cast<std::uint64_t>(info.renderArea.offset.x) + info.renderArea.extent.width > result.mWidth
                || static_cast<std::uint64_t>(info.renderArea.offset.y) + info.renderArea.extent.height
                    > result.mHeight)
                fail("Rendering area exceeds attachment");
            return result;
        }

        PassKey pipelinePass(const VkGraphicsPipelineCreateInfo& info, const VkPipelineRenderingCreateInfo& rendering,
            bool& supported) const
        {
            PassKey result;
            supported = false;
            if (rendering.viewMask != 0 || rendering.colorAttachmentCount > sMaxColours
                || (rendering.colorAttachmentCount != 0 && rendering.pColorAttachmentFormats == nullptr)
                || info.pMultisampleState == nullptr)
                return result;
            const VkSampleCountFlagBits samples = info.pMultisampleState->rasterizationSamples;
            result.mColourCount = rendering.colorAttachmentCount;
            for (std::uint32_t slot = 0; slot < rendering.colorAttachmentCount; ++slot)
            {
                const VkFormat format = rendering.pColorAttachmentFormats[slot];
                if (format == VK_FORMAT_UNDEFINED)
                    continue;
                if (hasDepth(format) || hasStencil(format))
                    return result;
                AttachmentKey key;
                key.mFormat = format;
                key.mSamples = samples;
                key.mLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                key.mAspects = VK_IMAGE_ASPECT_COLOR_BIT;
                const std::uint32_t index = result.mAttachmentCount++;
                result.mAttachments[index] = key;
                result.mColours[slot] = index;
            }

            const VkFormat depth = rendering.depthAttachmentFormat;
            const VkFormat stencil = rendering.stencilAttachmentFormat;
            if (depth != VK_FORMAT_UNDEFINED && !hasDepth(depth))
                return result;
            if (stencil != VK_FORMAT_UNDEFINED && !hasStencil(stencil))
                return result;
            if (depth != VK_FORMAT_UNDEFINED && stencil != VK_FORMAT_UNDEFINED && depth != stencil)
                return result;
            const VkFormat format = depth != VK_FORMAT_UNDEFINED ? depth : stencil;
            if (format != VK_FORMAT_UNDEFINED)
            {
                AttachmentKey key;
                key.mFormat = format;
                key.mSamples = samples;
                key.mLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                key.mAspects = (depth != VK_FORMAT_UNDEFINED ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                    | (stencil != VK_FORMAT_UNDEFINED ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                result.mDepth = result.mAttachmentCount++;
                result.mAttachments[result.mDepth] = key;
            }
            if (result.mAttachmentCount == 0)
                return result;
            supported = true;
            return result;
        }

        VkResult getPass(const PassKey& key, VkRenderPass& pass)
        {
            const auto found = mPasses.find(key);
            if (found != mPasses.end())
            {
                pass = found->second;
                return VK_SUCCESS;
            }

            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            std::array<VkAttachmentDescription2, sMaxAttachments> attachments{};
            for (std::uint32_t index = 0; index < key.mAttachmentCount; ++index)
            {
                const AttachmentKey& source = key.mAttachments[index];
                VkAttachmentDescription2& target = attachments[index];
                target.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
                target.format = source.mFormat;
                target.samples = source.mSamples;
                target.loadOp = source.mLoad;
                target.storeOp = source.mStore;
                target.stencilLoadOp = source.mStencilLoad;
                target.stencilStoreOp = source.mStencilStore;
                target.initialLayout = source.mLayout;
                target.finalLayout = source.mLayout;
            }

            std::array<VkAttachmentReference2, sMaxColours> colours{};
            std::array<VkAttachmentReference2, sMaxColours> resolves{};
            bool hasResolve = false;
            for (std::uint32_t slot = 0; slot < key.mColourCount; ++slot)
            {
                VkAttachmentReference2& colour = colours[slot];
                colour.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
                colour.attachment = key.mColours[slot];
                colour.layout = key.mColours[slot] == VK_ATTACHMENT_UNUSED
                    ? VK_IMAGE_LAYOUT_UNDEFINED
                    : key.mAttachments[key.mColours[slot]].mLayout;
                colour.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                VkAttachmentReference2& resolve = resolves[slot];
                resolve.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
                resolve.attachment = key.mResolves[slot];
                resolve.layout = key.mResolves[slot] == VK_ATTACHMENT_UNUSED
                    ? VK_IMAGE_LAYOUT_UNDEFINED
                    : key.mAttachments[key.mResolves[slot]].mLayout;
                resolve.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                hasResolve = hasResolve || resolve.attachment != VK_ATTACHMENT_UNUSED;
            }

            VkAttachmentReference2 depth{};
            depth.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
            depth.attachment = key.mDepth;
            depth.layout
                = key.mDepth == VK_ATTACHMENT_UNUSED ? VK_IMAGE_LAYOUT_UNDEFINED : key.mAttachments[key.mDepth].mLayout;
            depth.aspectMask = key.mDepth == VK_ATTACHMENT_UNUSED ? 0 : key.mAttachments[key.mDepth].mAspects;
            VkAttachmentReference2 depthResolve{};
            depthResolve.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
            depthResolve.attachment = key.mDepthResolve;
            depthResolve.layout = key.mDepthResolve == VK_ATTACHMENT_UNUSED
                ? VK_IMAGE_LAYOUT_UNDEFINED
                : key.mAttachments[key.mDepthResolve].mLayout;
            depthResolve.aspectMask
                = key.mDepthResolve == VK_ATTACHMENT_UNUSED ? 0 : key.mAttachments[key.mDepthResolve].mAspects;

            VkSubpassDescriptionDepthStencilResolve depthInfo{};
            depthInfo.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
            depthInfo.depthResolveMode = key.mDepthMode;
            depthInfo.stencilResolveMode = key.mStencilMode;
            depthInfo.pDepthStencilResolveAttachment
                = key.mDepthResolve == VK_ATTACHMENT_UNUSED ? nullptr : &depthResolve;
            VkSubpassDescription2 subpass{};
            subpass.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
            subpass.pNext = key.mDepthResolve == VK_ATTACHMENT_UNUSED ? nullptr : &depthInfo;
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = key.mColourCount;
            subpass.pColorAttachments = key.mColourCount == 0 ? nullptr : colours.data();
            subpass.pResolveAttachments = hasResolve ? resolves.data() : nullptr;
            subpass.pDepthStencilAttachment = key.mDepth == VK_ATTACHMENT_UNUSED ? nullptr : &depth;

            VkRenderPassCreateInfo2 createInfo{};
            createInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
            createInfo.attachmentCount = key.mAttachmentCount;
            createInfo.pAttachments = key.mAttachmentCount == 0 ? nullptr : attachments.data();
            createInfo.subpassCount = 1;
            createInfo.pSubpasses = &subpass;
            VkRenderPass created = VK_NULL_HANDLE;
            const VkResult result = vkCreateRenderPass2(mDevice.handle(), &createInfo, nullptr, &created);
            if (result != VK_SUCCESS)
                return result;
            pass = mPasses.emplace(key, created).first->second;
            return VK_SUCCESS;
        }

        VkResult getFrame(VkRenderPass pass, const PassBuild& build, VkFramebuffer& frame, FrameKey& frameKey)
        {
            frameKey.mPass = objectHandle(pass);
            frameKey.mAttachmentCount = build.mKey.mAttachmentCount;
            frameKey.mWidth = build.mWidth;
            frameKey.mHeight = build.mHeight;
            frameKey.mLayers = build.mLayers;
            for (std::uint32_t index = 0; index < frameKey.mAttachmentCount; ++index)
                frameKey.mViews[index] = objectHandle(build.mViews[index]);
            const auto found = mFrames.find(frameKey);
            if (found != mFrames.end())
            {
                frame = found->second;
                return VK_SUCCESS;
            }

            VkFramebufferCreateInfo createInfo{};
            createInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            createInfo.renderPass = pass;
            createInfo.attachmentCount = frameKey.mAttachmentCount;
            createInfo.pAttachments = build.mViews.data();
            createInfo.width = frameKey.mWidth;
            createInfo.height = frameKey.mHeight;
            createInfo.layers = frameKey.mLayers;
            VkFramebuffer created = VK_NULL_HANDLE;
            const VkResult result = vkCreateFramebuffer(mDevice.handle(), &createInfo, nullptr, &created);
            if (result != VK_SUCCESS)
                return result;
            frame = mFrames.emplace(frameKey, created).first->second;
            return VK_SUCCESS;
        }

        void dropFrames(VkImageView view)
        {
            const std::uint64_t handle = objectHandle(view);
            for (auto frame = mFrames.begin(); frame != mFrames.end();)
            {
                const auto begin = frame->first.mViews.begin();
                const auto end = begin + frame->first.mAttachmentCount;
                if (std::find(begin, end, handle) == end)
                {
                    ++frame;
                    continue;
                }
                vkDestroyFramebuffer(mDevice.handle(), frame->second, nullptr);
                frame = mFrames.erase(frame);
            }
        }

        const Device& mDevice;
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPhysicalDeviceVulkan12Properties mProperties{};
        std::mutex mMutex;
        std::map<VkImage, ImageInfo> mImages;
        std::map<VkImageView, ViewInfo> mViews;
        std::map<PassKey, VkRenderPass> mPasses;
        std::map<FrameKey, VkFramebuffer> mFrames;
    };

    RenderPasses::RenderPasses(const Device& device)
        : mImpl(std::make_unique<Impl>(device))
    {
    }

    RenderPasses::~RenderPasses() = default;

    void RenderPasses::addImage(VkImage image, const VkImageCreateInfo& info)
    {
        const ImageInfo found{ info.imageType, info.extent, info.mipLevels, info.arrayLayers, info.samples };
        std::lock_guard lock(mImpl->mMutex);
        mImpl->mImages[image] = found;
    }

    void RenderPasses::removeImage(VkImage image)
    {
        std::lock_guard lock(mImpl->mMutex);
        for (auto view = mImpl->mViews.begin(); view != mImpl->mViews.end();)
        {
            if (view->second.mImage != image)
            {
                ++view;
                continue;
            }
            mImpl->dropFrames(view->first);
            view = mImpl->mViews.erase(view);
        }
        mImpl->mImages.erase(image);
    }

    VkResult RenderPasses::createView(
        const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
    {
        std::lock_guard lock(mImpl->mMutex);
        const auto image = mImpl->mImages.find(info->image);
        if (image == mImpl->mImages.end())
            return VK_ERROR_INITIALIZATION_FAILED;
        const VkResult result = vkCreateImageView(mImpl->mDevice.handle(), info, allocator, view);
        if (result != VK_SUCCESS)
            return result;

        const ImageInfo& source = image->second;
        const std::uint32_t level = info->subresourceRange.baseMipLevel;
        const std::uint32_t levels = info->subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS
            ? source.mLevels - level
            : info->subresourceRange.levelCount;
        const std::uint32_t totalLayers
            = source.mType == VK_IMAGE_TYPE_3D ? mipExtent(source.mExtent.depth, level) : source.mLayers;
        const std::uint32_t layers = info->subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS
            ? totalLayers - info->subresourceRange.baseArrayLayer
            : info->subresourceRange.layerCount;
        const ViewInfo found{ info->image, info->viewType, info->format, info->subresourceRange.aspectMask,
            mipExtent(source.mExtent.width, level), mipExtent(source.mExtent.height, level), levels, layers,
            source.mSamples };
        mImpl->mViews.emplace(*view, found);
        return VK_SUCCESS;
    }

    void RenderPasses::destroyView(VkImageView view, const VkAllocationCallbacks* allocator)
    {
        std::lock_guard lock(mImpl->mMutex);
        mImpl->dropFrames(view);
        mImpl->mViews.erase(view);
        vkDestroyImageView(mImpl->mDevice.handle(), view, allocator);
    }

    VkResult RenderPasses::createPipeline(
        VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& info, VkPipeline* pipeline)
    {
        const auto* first = static_cast<const VkBaseInStructure*>(info.pNext);
        if (first == nullptr || first->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
        {
            if (hasRendering(info.pNext) || info.renderPass == VK_NULL_HANDLE)
                return VK_ERROR_FEATURE_NOT_PRESENT;
            return vkCreateGraphicsPipelines(mImpl->mDevice.handle(), cache, 1, &info, nullptr, pipeline);
        }
        if (info.renderPass != VK_NULL_HANDLE)
            return VK_ERROR_FEATURE_NOT_PRESENT;
        const auto& rendering = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(first);
        bool supported = false;
        const PassKey key = mImpl->pipelinePass(info, rendering, supported);
        if (!supported)
            return VK_ERROR_FEATURE_NOT_PRESENT;

        VkRenderPass pass = VK_NULL_HANDLE;
        {
            std::lock_guard lock(mImpl->mMutex);
            const VkResult result = mImpl->getPass(key, pass);
            if (result != VK_SUCCESS)
                return result;
        }
        VkGraphicsPipelineCreateInfo chained = info;
        chained.pNext = rendering.pNext;
        chained.renderPass = pass;
        chained.subpass = 0;
        return vkCreateGraphicsPipelines(mImpl->mDevice.handle(), cache, 1, &chained, nullptr, pipeline);
    }

    void RenderPasses::begin(VkCommandBuffer commands, const VkRenderingInfo& info)
    {
        std::lock_guard lock(mImpl->mMutex);
        const PassBuild build = mImpl->buildPass(info);
        VkRenderPass pass = VK_NULL_HANDLE;
        check(mImpl->getPass(build.mKey, pass), "vkCreateRenderPass2");
        FrameKey frameKey;
        VkFramebuffer frame = VK_NULL_HANDLE;
        check(mImpl->getFrame(pass, build, frame, frameKey), "vkCreateFramebuffer");

        VkRenderPassBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        beginInfo.renderPass = pass;
        beginInfo.framebuffer = frame;
        beginInfo.renderArea = info.renderArea;
        beginInfo.clearValueCount = build.mKey.mAttachmentCount;
        beginInfo.pClearValues = build.mClears.data();
        VkSubpassBeginInfo subpass{};
        subpass.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO;
        subpass.contents = VK_SUBPASS_CONTENTS_INLINE;
        vkCmdBeginRenderPass2(commands, &beginInfo, &subpass);
    }

    void RenderPasses::end(VkCommandBuffer commands)
    {
        VkSubpassEndInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO;
        vkCmdEndRenderPass2(commands, &info);
    }
}
