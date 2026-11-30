#include "swapchain.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <utility>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>

#include "commands.hpp"

namespace Vulkan
{
    namespace
    {
        constexpr std::uint32_t sWantedImages = 3;

        /// The longest wait for the last present before teardown.
        constexpr std::uint64_t sSettleNanoseconds = 100'000'000;
        /// Past presents the driver keeps for timing reads.
        constexpr std::uint32_t sTimingQueue = 16;

        /// The latest display stage the surface reports.
        VkPresentStageFlagsEXT surfaceStage(const Device& device, VkSurfaceKHR surface)
        {
            const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
                vkGetInstanceProcAddr(device.instance().handle(), "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
            if (query == nullptr)
                return 0;
            VkPresentTimingSurfaceCapabilitiesEXT timing{};
            timing.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
            VkPhysicalDeviceSurfaceInfo2KHR info{};
            info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
            info.surface = surface;
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            VkSurfaceCapabilities2KHR capabilities{};
            capabilities.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
            capabilities.pNext = &timing;
            if (query(device.physical(), &info, &capabilities) != VK_SUCCESS
                || timing.presentTimingSupported != VK_TRUE)
                return 0;
            for (const VkPresentStageFlagBitsEXT stage :
                { VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT, VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
                    VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT, VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT })
                if ((timing.presentStageQueries & stage) != 0)
                    return stage;
            return 0;
        }

        VkPresentModeKHR wantedMode(PresentMode mode)
        {
            switch (mode)
            {
                case PresentMode::Immediate:
                    return VK_PRESENT_MODE_IMMEDIATE_KHR;
                case PresentMode::Mailbox:
                    return VK_PRESENT_MODE_MAILBOX_KHR;
                case PresentMode::FifoRelaxed:
                    return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
                default:
                    return VK_PRESENT_MODE_FIFO_KHR;
            }
        }

        bool isSrgb(VkFormat format)
        {
            return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB
                || format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
        }

        /// The formats the readback decodes.
        bool readsBack(VkFormat format)
        {
            return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB
                || format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
        }

        VkSurfaceFormatKHR pickFormat(VkPhysicalDevice device, VkSurfaceKHR surface)
        {
            std::uint32_t count = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &count, nullptr);
            std::vector<VkSurfaceFormatKHR> formats(count);
            vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &count, formats.data());
            return chooseFormat(formats);
        }

        VkPresentModeKHR pickMode(const Device& device, VkSurfaceKHR surface, PresentMode mode)
        {
            std::uint32_t count = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(device.physical(), surface, &count, nullptr);
            std::vector<VkPresentModeKHR> modes(count);
            vkGetPhysicalDeviceSurfacePresentModesKHR(device.physical(), surface, &count, modes.data());
            return chooseMode(modes, mode, device.caps().mPresentWait);
        }

        VkCompositeAlphaFlagBitsKHR pickAlpha(VkCompositeAlphaFlagsKHR supported)
        {
            for (const VkCompositeAlphaFlagBitsKHR alpha :
                { VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                    VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR })
                if ((supported & alpha) != 0)
                    return alpha;
            return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
    }

    std::string_view swapchainStateName(SwapchainState state)
    {
        switch (state)
        {
            case SwapchainState::Stale:
                return "stale";
            case SwapchainState::Suspended:
                return "suspended";
            case SwapchainState::Lost:
                return "lost";
            default:
                return "ready";
        }
    }

    bool presentShown(VkResult result)
    {
        return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
    }

    VkExtent2D fitExtent(const VkSurfaceCapabilitiesKHR& capabilities, VkExtent2D wanted)
    {
        // An explicit zero area suspends presentation even when X11 still
        // reports the window's previous nonzero surface extent.
        if (wanted.width == 0 || wanted.height == 0)
            return {};
        // Wayland leaves the extent to the swapchain.
        VkExtent2D size = capabilities.currentExtent.width != UINT32_MAX ? capabilities.currentExtent : wanted;
        if (size.width == 0 || size.height == 0)
            return {};
        size.width = std::clamp(size.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        size.height = std::clamp(size.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
        return size;
    }

    SurfaceFit fitSurface(const VkSurfaceCapabilitiesKHR& capabilities, VkExtent2D wanted)
    {
        SurfaceFit fit;
        fit.mExtent = fitExtent(capabilities, wanted);
        fit.mSurface = capabilities.currentTransform;
        // Images stay upright; the compositor rotates them.
        const bool upright = (capabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0;
        fit.mTransform = upright ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : capabilities.currentTransform;
        return fit;
    }

    bool surfaceMoved(const VkSurfaceCapabilitiesKHR& capabilities, const SurfaceFit& built)
    {
        const SurfaceFit now = fitSurface(capabilities, built.mExtent);
        return now.mExtent.width != built.mExtent.width || now.mExtent.height != built.mExtent.height
            || now.mSurface != built.mSurface || now.mTransform != built.mTransform;
    }

    VkSurfaceFormatKHR chooseFormat(std::span<const VkSurfaceFormatKHR> formats)
    {
        if (formats.empty())
            throw std::runtime_error("The surface offers no format");
        // Colours stay display encoded; an sRGB format would encode twice.
        for (const VkFormat wanted : { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM })
            for (const VkSurfaceFormatKHR& format : formats)
                if (format.format == wanted && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                    return format;
        const auto linear = std::find_if(formats.begin(), formats.end(), [](const VkSurfaceFormatKHR& format) {
            return !isSrgb(format.format) && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        });
        const VkSurfaceFormatKHR chosen = linear != formats.end() ? *linear : formats.front();
        Log(Debug::Warning) << "The surface offers no 8-bit UNORM format, using format "
                            << static_cast<int>(chosen.format);
        return chosen;
    }

    VkPresentModeKHR chooseMode(std::span<const VkPresentModeKHR> modes, PresentMode mode, bool presentWait)
    {
        const auto offered
            = [&](VkPresentModeKHR wanted) { return std::find(modes.begin(), modes.end(), wanted) != modes.end(); };
        const VkPresentModeKHR wanted = wantedMode(mode);
        if (offered(wanted))
            return wanted;
        // Mailbox runs uncapped, or paced to the display for adaptive.
        const bool mailbox = offered(VK_PRESENT_MODE_MAILBOX_KHR)
            && (wanted == VK_PRESENT_MODE_IMMEDIATE_KHR || (wanted == VK_PRESENT_MODE_FIFO_RELAXED_KHR && presentWait));
        const VkPresentModeKHR fallback = mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
        Log(Debug::Warning) << "Present mode " << static_cast<int>(wanted) << " is unavailable, using "
                            << static_cast<int>(fallback);
        return fallback;
    }

    Swapchain::Swapchain(Device& device, const SwapchainOptions& options)
        : mDevice(device)
        , mSurface(options.mSurface)
        , mWanted(options.mMode)
        , mRequestedSize(options.mSize)
        , mSize(options.mSize)
    {
        mFormat = pickFormat(device.physical(), mSurface);
        mPresent = pickMode(device, mSurface, mWanted);

        try
        {
            for (std::size_t slot = 0; slot < mAcquired.size(); ++slot)
            {
                VkSemaphoreCreateInfo info{};
                info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
                check(vkCreateSemaphore(device.handle(), &info, nullptr, &mAcquired[slot]), "vkCreateSemaphore");
                device.setName(
                    objectHandle(mAcquired[slot]), VK_OBJECT_TYPE_SEMAPHORE, std::format("acquire {}", slot));
            }
            build(VK_NULL_HANDLE);
        }
        catch (...)
        {
            // No destructor runs for a failed constructor.
            dropImages();
            if (mSwapchain != VK_NULL_HANDLE)
                vkDestroySwapchainKHR(device.handle(), mSwapchain, nullptr);
            for (VkSemaphore semaphore : mAcquired)
                if (semaphore != VK_NULL_HANDLE)
                    vkDestroySemaphore(device.handle(), semaphore, nullptr);
            throw;
        }
    }

    Swapchain::~Swapchain()
    {
        settle();
        dropImages();
        if (mSwapchain != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(mDevice.handle(), mSwapchain, nullptr);
        for (VkSemaphore semaphore : mAcquired)
            if (semaphore != VK_NULL_HANDLE)
                vkDestroySemaphore(mDevice.handle(), semaphore, nullptr);
    }

    bool Swapchain::build(VkSwapchainKHR old)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkSurfaceCapabilitiesKHR capabilities{};
        const VkResult asked = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mDevice.physical(), mSurface, &capabilities);
        if (asked == VK_ERROR_SURFACE_LOST_KHR)
        {
            mState = SwapchainState::Lost;
            return false;
        }
        check(asked, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");

        const SurfaceFit fit = fitSurface(capabilities, mRequestedSize);
        mSize = fit.mExtent;
        // A minimised window reports no area.
        if (mSize.width == 0 || mSize.height == 0)
        {
            mState = SwapchainState::Suspended;
            return false;
        }

        std::uint32_t count = std::max(sWantedImages, capabilities.minImageCount);
        if (capabilities.maxImageCount > 0)
            count = std::min(count, capabilities.maxImageCount);

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkSwapchainCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        createInfo.surface = mSurface;
        createInfo.minImageCount = count;
        createInfo.imageFormat = mFormat.format;
        createInfo.imageColorSpace = mFormat.colorSpace;
        createInfo.imageExtent = mSize;
        createInfo.imageArrayLayers = 1;
        mReadable
            = (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0 && readsBack(mFormat.format);
        createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if ((capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0)
            createInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (mReadable)
            createInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        mFit = fit;
        createInfo.preTransform = fit.mTransform;
        createInfo.compositeAlpha = pickAlpha(capabilities.supportedCompositeAlpha);
        createInfo.presentMode = mPresent;
        createInfo.clipped = VK_TRUE;
        createInfo.oldSwapchain = old;
        mTimedStage = mDevice.presentTiming() ? surfaceStage(mDevice, mSurface) : 0;
        if (mTimedStage != 0)
            createInfo.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
        VkSwapchainKHR created = VK_NULL_HANDLE;
        {
            const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Swapchain, {}, mSize.width, mSize.height);
            check(vkCreateSwapchainKHR(mDevice.handle(), &createInfo, nullptr, &created), "vkCreateSwapchainKHR");
        }
        mSwapchain = created;
        mDevice.setName(objectHandle(mSwapchain), VK_OBJECT_TYPE_SWAPCHAIN_KHR, "present swapchain");
        Log(Debug::Info) << std::format("Swapchain {}x{} transform {:#x}; surface {}x{} transform {:#x} of {:#x}",
            mSize.width, mSize.height, static_cast<std::uint32_t>(fit.mTransform), capabilities.currentExtent.width,
            capabilities.currentExtent.height, static_cast<std::uint32_t>(capabilities.currentTransform),
            capabilities.supportedTransforms);
        mLastDisplayed = 0;
        if (mTimedStage != 0)
        {
            const auto size = reinterpret_cast<PFN_vkSetSwapchainPresentTimingQueueSizeEXT>(
                vkGetDeviceProcAddr(mDevice.handle(), "vkSetSwapchainPresentTimingQueueSizeEXT"));
            mPastTiming = reinterpret_cast<PFN_vkGetPastPresentationTimingEXT>(
                vkGetDeviceProcAddr(mDevice.handle(), "vkGetPastPresentationTimingEXT"));
            const auto domains = reinterpret_cast<PFN_vkGetSwapchainTimeDomainPropertiesEXT>(
                vkGetDeviceProcAddr(mDevice.handle(), "vkGetSwapchainTimeDomainPropertiesEXT"));
            // Any of the swapchain's domains; intervals take differences.
            VkSwapchainTimeDomainPropertiesEXT domain{};
            domain.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
            domain.timeDomainCount = 1;
            VkTimeDomainKHR kind = VK_TIME_DOMAIN_DEVICE_KHR;
            domain.pTimeDomains = &kind;
            domain.pTimeDomainIds = &mTimeDomain;
            std::uint64_t counter = 0;
            if (size == nullptr || mPastTiming == nullptr || domains == nullptr
                || size(mDevice.handle(), mSwapchain, sTimingQueue) != VK_SUCCESS
                || domains(mDevice.handle(), mSwapchain, &domain, &counter) < VK_SUCCESS || domain.timeDomainCount == 0)
                mTimedStage = 0;
        }

        std::uint32_t found = 0;
        check(vkGetSwapchainImagesKHR(mDevice.handle(), mSwapchain, &found, nullptr), "vkGetSwapchainImagesKHR");
        mImages.resize(found);
        check(vkGetSwapchainImagesKHR(mDevice.handle(), mSwapchain, &found, mImages.data()), "vkGetSwapchainImagesKHR");

        mViews.resize(found);
        mReady.resize(found);
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = createInfo.imageFormat;
        imageInfo.extent = { createInfo.imageExtent.width, createInfo.imageExtent.height, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = createInfo.imageArrayLayers;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = createInfo.imageUsage;
        imageInfo.sharingMode = createInfo.imageSharingMode;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        for (std::uint32_t index = 0; index < found; ++index)
        {
            mDevice.commands().addImage(mImages[index], imageInfo);
            mDevice.setName(objectHandle(mImages[index]), VK_OBJECT_TYPE_IMAGE, std::format("present {}", index));

            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = mImages[index];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = mFormat.format;
            viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            check(mDevice.commands().createView(&viewInfo, nullptr, &mViews[index]), "vkCreateImageView");
            mDevice.setName(
                objectHandle(mViews[index]), VK_OBJECT_TYPE_IMAGE_VIEW, std::format("present view {}", index));

            VkSemaphoreCreateInfo semaphoreInfo{};
            semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            check(vkCreateSemaphore(mDevice.handle(), &semaphoreInfo, nullptr, &mReady[index]), "vkCreateSemaphore");
            mDevice.setName(objectHandle(mReady[index]), VK_OBJECT_TYPE_SEMAPHORE, std::format("ready {}", index));
        }
        ++mBuilds;
        mState = SwapchainState::Ready;
        mPresented = false;
        mKept = false;
        remember(Diagnostics::DriverCall::Swapchain, VK_SUCCESS);
        return true;
    }

    void Swapchain::dropImages()
    {
        for (VkImageView view : mViews)
            mDevice.commands().destroyView(view, nullptr);
        for (VkImage image : mImages)
            mDevice.commands().removeImage(image);
        for (VkSemaphore semaphore : mReady)
            vkDestroySemaphore(mDevice.handle(), semaphore, nullptr);
        mViews.clear();
        mReady.clear();
        mImages.clear();
    }

    std::optional<std::uint32_t> Swapchain::acquire(std::size_t slot, std::uint64_t timeout)
    {
        if (mState == SwapchainState::Lost)
            return std::nullopt;
        if (mState != SwapchainState::Ready)
        {
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            VkSurfaceCapabilitiesKHR capabilities{};
            const VkResult asked
                = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mDevice.physical(), mSurface, &capabilities);
            if (asked != VK_SUCCESS && noteResult(asked, Diagnostics::DriverCall::Acquire))
                return std::nullopt;
            check(asked, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            // A minimised window has nothing to present.
            if (capabilities.currentExtent.width == 0 || capabilities.currentExtent.height == 0)
            {
                mState = SwapchainState::Suspended;
                return std::nullopt;
            }
            if (mState == SwapchainState::Stale || mSwapchain == VK_NULL_HANDLE)
                recreate(mRequestedSize);
            else
                mState = SwapchainState::Ready;
            if (mState != SwapchainState::Ready)
                return std::nullopt;
        }

        std::uint32_t index = 0;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Acquire, {}, slot, timeout);
        const VkResult result
            = vkAcquireNextImageKHR(mDevice.handle(), mSwapchain, timeout, mAcquired[slot], VK_NULL_HANDLE, &index);
        if (result == VK_SUCCESS)
            return index;
        if (result == VK_SUBOPTIMAL_KHR)
        {
            noteResult(result, Diagnostics::DriverCall::Acquire);
            return index;
        }
        // A poll that finds no image is no suspension.
        if (timeout == 0 && (result == VK_NOT_READY || result == VK_TIMEOUT))
            return std::nullopt;
        if (!noteResult(result, Diagnostics::DriverCall::Acquire))
            check(result, "vkAcquireNextImageKHR");
        return std::nullopt;
    }

    std::uint64_t Swapchain::present(std::uint32_t index, VkSemaphore wait)
    {
        ++mPresentId;
        VkPresentIdKHR identity{};
        identity.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
        identity.swapchainCount = 1;
        identity.pPresentIds = &mPresentId;

        VkPresentTimingInfoEXT timing{};
        timing.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
        timing.presentStageQueries = mTimedStage;
        timing.timeDomainId = mTimeDomain;
        VkPresentTimingsInfoEXT timings{};
        timings.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
        timings.swapchainCount = 1;
        timings.pTimingInfos = &timing;
        identity.pNext = mTimedStage != 0 ? &timings : nullptr;

        VkPresentInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        info.pNext = mDevice.caps().mPresentId ? static_cast<const void*>(&identity) : identity.pNext;
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &wait;
        info.swapchainCount = 1;
        info.pSwapchains = &mSwapchain;
        info.pImageIndices = &index;

        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Present, {}, mPresentId, index);
        const VkResult result = vkQueuePresentKHR(mDevice.queue(), &info);
        mPresentResult = result;
        mPresented = true;
        if (result != VK_SUCCESS && !noteResult(result, Diagnostics::DriverCall::Present))
            check(result, "vkQueuePresentKHR");
        return mPresentId;
    }

    bool Swapchain::noteResult(VkResult result, Diagnostics::DriverCall call)
    {
        switch (result)
        {
            case VK_SUBOPTIMAL_KHR:
                // Decided once per build; the image still shows.
                if (mKept || mState != SwapchainState::Ready)
                    return true;
                if (rebuildHelps())
                    mState = SwapchainState::Stale;
                else
                    mKept = true;
                break;
            case VK_ERROR_OUT_OF_DATE_KHR:
                mState = SwapchainState::Stale;
                break;
            case VK_TIMEOUT:
            case VK_NOT_READY:
                mState = SwapchainState::Suspended;
                break;
            case VK_ERROR_SURFACE_LOST_KHR:
                mState = SwapchainState::Lost;
                break;
            default:
                // Kept before a lost device writes the crash capture.
                remember(call, result);
                return mDevice.checkLost(result);
        }
        remember(call, result);
        return true;
    }

    bool Swapchain::rebuildHelps()
    {
        // Drivers may pick better buffers on a rebuild.
        if (!std::exchange(mRetried, true))
            return true;
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkSurfaceCapabilitiesKHR capabilities{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mDevice.physical(), mSurface, &capabilities) != VK_SUCCESS)
            return true;
        return surfaceMoved(capabilities, mFit);
    }

    void Swapchain::recreate(VkExtent2D size)
    {
        settle();
        const VkSwapchainKHR old = mSwapchain;
        dropImages();
        mSwapchain = VK_NULL_HANDLE;
        mRequestedSize = size;
        try
        {
            build(old);
        }
        catch (...)
        {
            // vkCreateSwapchainKHR retires oldSwapchain even when it fails.
            dropImages();
            if (mSwapchain != VK_NULL_HANDLE)
                vkDestroySwapchainKHR(mDevice.handle(), mSwapchain, nullptr);
            if (old != VK_NULL_HANDLE)
                vkDestroySwapchainKHR(mDevice.handle(), old, nullptr);
            mSwapchain = VK_NULL_HANDLE;
            mState = SwapchainState::Stale;
            throw;
        }
        if (old != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(mDevice.handle(), old, nullptr);
    }

    void Swapchain::setMode(PresentMode mode, VkExtent2D size)
    {
        mWanted = mode;
        mPresent = pickMode(mDevice, mSurface, mode);
        recreate(size);
    }

    void Swapchain::rebind(VkSurfaceKHR surface)
    {
        settle();
        dropImages();
        // A handle never crosses surfaces as oldSwapchain.
        if (mSwapchain != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(mDevice.handle(), mSwapchain, nullptr);
        mSwapchain = VK_NULL_HANDLE;
        mSurface = surface;
        mFormat = pickFormat(mDevice.physical(), surface);
        mPresent = pickMode(mDevice, surface, mWanted);
        mPresented = false;
        mRetried = false;
        build(VK_NULL_HANDLE);
    }

    void Swapchain::settle()
    {
        // Device idle does not retire a present's semaphore wait.
        if (mPresented && mSwapchain != VK_NULL_HANDLE)
            waitForPresent(mPresentId, sSettleNanoseconds);
        mDevice.waitIdle();
    }

    void Swapchain::remember(Diagnostics::DriverCall call, VkResult result)
    {
        const std::lock_guard lock(mHistoryMutex);
        Diagnostics::RawSwapchainEvent& event = mHistory[mHistoryCount++ % mHistory.size()];
        event.mTime = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
        event.mResult = static_cast<std::int32_t>(result);
        event.mCall = static_cast<std::uint32_t>(call);
        event.mBuilds = mBuilds;
        event.mState = static_cast<std::uint32_t>(mState);
    }

    std::size_t Swapchain::copyHistory(std::span<char> room) const
    {
        const std::lock_guard lock(mHistoryMutex);
        const std::size_t kept = std::min<std::size_t>(mHistoryCount, mHistory.size());
        return Diagnostics::writeRaw<Diagnostics::RawSwapchainEvent>(
            room, kept, mHistoryCount, [&](std::size_t i, Diagnostics::RawSwapchainEvent& out) {
                out = mHistory[(mHistoryCount - kept + i) % mHistory.size()];
            });
    }

    std::string_view Swapchain::timedStage() const
    {
        switch (mTimedStage)
        {
            case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT:
                return "first pixel visible";
            case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT:
                return "first pixel out";
            case VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT:
                return "request dequeued";
            case VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT:
                return "queue operations end";
            default:
                return {};
        }
    }

    void Swapchain::displayIntervals(std::vector<std::uint64_t>& intervals)
    {
        intervals.clear();
        if (mTimedStage == 0 || mSwapchain == VK_NULL_HANDLE)
            return;
        std::array<VkPresentStageTimeEXT, sTimingQueue> stages{};
        std::array<VkPastPresentationTimingEXT, sTimingQueue> past{};
        for (std::uint32_t index = 0; index < sTimingQueue; ++index)
        {
            past[index].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
            past[index].presentStageCount = 1;
            past[index].pPresentStages = &stages[index];
        }
        VkPastPresentationTimingInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
        info.swapchain = mSwapchain;
        VkPastPresentationTimingPropertiesEXT properties{};
        properties.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
        properties.presentationTimingCount = sTimingQueue;
        properties.pPresentationTimings = past.data();
        const VkResult result = mPastTiming(mDevice.handle(), &info, &properties);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE)
            return;
        for (std::uint32_t index = 0; index < properties.presentationTimingCount; ++index)
        {
            if (past[index].reportComplete != VK_TRUE || past[index].presentStageCount == 0 || stages[index].time == 0)
                continue;
            if (mLastDisplayed != 0 && stages[index].time > mLastDisplayed)
                intervals.push_back(stages[index].time - mLastDisplayed);
            mLastDisplayed = stages[index].time;
        }
    }

    bool Swapchain::waitForPresent(std::uint64_t id, std::uint64_t timeout)
    {
        if (!mDevice.caps().mPresentWait || mSwapchain == VK_NULL_HANDLE)
            return false;
        const auto wait
            = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(mDevice.handle(), "vkWaitForPresentKHR"));
        if (wait == nullptr)
            return false;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Wait, "present", id, timeout);
        const VkResult result = wait(mDevice.handle(), mSwapchain, id, timeout);
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_DEVICE_LOST)
            noteResult(result, Diagnostics::DriverCall::Wait);
        return result == VK_SUCCESS;
    }
}
