#ifndef OPENMW_COMPONENTS_VULKAN_SWAPCHAIN_H
#define OPENMW_COMPONENTS_VULKAN_SWAPCHAIN_H

#include "frame.hpp"

#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/inflight.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Vulkan
{
    /// What the caller maps vsync onto.
    enum class PresentMode
    {
        Immediate,
        Mailbox,
        Fifo,
        FifoRelaxed,
    };

    enum class SwapchainState
    {
        Ready,
        /// Rebuilt before the next acquire.
        Stale,
        /// No area or no free image; asked again next frame.
        Suspended,
        /// The surface is gone until rebind.
        Lost,
    };

    std::string_view swapchainStateName(SwapchainState state);

    /// Whether vkQueuePresentKHR queued the image for display.
    bool presentShown(VkResult result);

    /// The surface's extent, else the wanted one; empty without area.
    VkExtent2D fitExtent(const VkSurfaceCapabilitiesKHR& capabilities, VkExtent2D wanted);

    /// What one build takes from the surface.
    struct SurfaceFit
    {
        VkExtent2D mExtent{};
        /// The swapchain's preTransform.
        VkSurfaceTransformFlagBitsKHR mTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        /// The surface's currentTransform at build time.
        VkSurfaceTransformFlagBitsKHR mSurface = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    };

    /// Identity when offered, at the extent as reported.
    SurfaceFit fitSurface(const VkSurfaceCapabilitiesKHR& capabilities, VkExtent2D wanted);

    /// Whether a fresh build would differ from this one.
    bool surfaceMoved(const VkSurfaceCapabilitiesKHR& capabilities, const SurfaceFit& built);

    /// A UNORM sRGB-nonlinear format, BGRA8 first.
    VkSurfaceFormatKHR chooseFormat(std::span<const VkSurfaceFormatKHR> formats);

    /// The wanted mode, else the nearest the surface offers.
    /// @param presentWait Whether the frame driver can pace mailbox.
    VkPresentModeKHR chooseMode(std::span<const VkPresentModeKHR> modes, PresentMode mode, bool presentWait);

    struct SwapchainOptions
    {
        /// The caller owns the surface.
        VkSurfaceKHR mSurface = VK_NULL_HANDLE;
        VkExtent2D mSize{};
        PresentMode mMode = PresentMode::Fifo;
    };

    class Swapchain
    {
    public:
        Swapchain(Device& device, const SwapchainOptions& options);

        ~Swapchain();

        Swapchain(const Swapchain&) = delete;

        Swapchain& operator=(const Swapchain&) = delete;

        VkFormat format() const { return mFormat.format; }

        VkColorSpaceKHR colourSpace() const { return mFormat.colorSpace; }

        VkPresentModeKHR presentMode() const { return mPresent; }
        PresentMode wantedMode() const { return mWanted; }

        /// True when a frame copies out of the image.
        bool readable() const { return mReadable; }

        VkExtent2D size() const { return mSize; }

        std::size_t images() const { return mImages.size(); }

        VkImage image(std::size_t index) const { return mImages[index]; }

        VkImageView view(std::size_t index) const { return mViews[index]; }

        SwapchainState state() const { return mState; }

        /// Successful builds so far.
        std::uint32_t builds() const { return mBuilds; }

        /// Empty while not ready or past timeout nanoseconds.
        std::optional<std::uint32_t> acquire(std::size_t slot, std::uint64_t timeout = UINT64_MAX);

        /// The semaphore the slot's submit waits on.
        VkSemaphore acquired(std::size_t slot) const { return mAcquired[slot]; }

        /// The semaphore the image's present waits on.
        VkSemaphore ready(std::uint32_t index) const { return mReady[index]; }

        /// @return The present id to wait for.
        std::uint64_t present(std::uint32_t index, VkSemaphore wait);

        VkResult presentResult() const { return mPresentResult; }

        /// @note A failed build retries at the next acquire.
        void recreate(VkExtent2D size);

        /// Rebuilds in place, so a failure keeps the object.
        void setMode(PresentMode mode, VkExtent2D size);

        /// Builds on another surface after a loss.
        void rebind(VkSurfaceKHR surface);

        /// @return Whether the result is handled here.
        bool noteResult(VkResult result, Diagnostics::DriverCall call);

        /// @note False without present wait or on timeout.
        bool waitForPresent(std::uint64_t id, std::uint64_t timeout);

        /// The display stage present timing reports, or none.
        std::string_view timedStage() const;

        /// Nanoseconds between presents the display finished since last asked.
        void displayIntervals(std::vector<std::uint64_t>& intervals);

        /// Writes the latest failed results and rebuilds as raw records.
        std::size_t copyHistory(std::span<char> room) const;

    private:
        friend struct SwapchainTestAccess;

        /// @return False when the surface has no area.
        bool build(VkSwapchainKHR old);

        /// Whether a rebuild could clear a suboptimal result.
        bool rebuildHelps();

        /// Waits for the last present, then for the device.
        void settle();

        void dropImages();

        /// Keeps a result the history lists.
        void remember(Diagnostics::DriverCall call, VkResult result);

        Device& mDevice;
        VkSurfaceKHR mSurface = VK_NULL_HANDLE;
        VkSwapchainKHR mSwapchain = VK_NULL_HANDLE;
        VkSurfaceFormatKHR mFormat{};
        PresentMode mWanted = PresentMode::Fifo;
        VkPresentModeKHR mPresent = VK_PRESENT_MODE_FIFO_KHR;
        // Keep caller intent when a temporarily minimised surface fits to zero.
        VkExtent2D mRequestedSize{};
        VkExtent2D mSize{};
        SurfaceFit mFit;
        std::vector<VkImage> mImages;
        std::vector<VkImageView> mViews;
        std::vector<VkSemaphore> mReady;
        std::array<VkSemaphore, sFramesInFlight> mAcquired{};
        std::uint64_t mPresentId = 0;
        VkResult mPresentResult = VK_SUCCESS;
        std::uint32_t mBuilds = 0;
        SwapchainState mState = SwapchainState::Ready;
        /// The current swapchain took a present.
        bool mPresented = false;
        /// This surface had its one blind suboptimal rebuild.
        bool mRetried = false;
        /// The current swapchain stays despite suboptimal results.
        bool mKept = false;
        bool mReadable = false;
        /// The stage display times are taken at, or zero.
        VkPresentStageFlagsEXT mTimedStage = 0;
        /// The last completed present's stage time.
        std::uint64_t mLastDisplayed = 0;
        std::uint64_t mTimeDomain = 0;
        PFN_vkGetPastPresentationTimingEXT mPastTiming = nullptr;
        mutable std::mutex mHistoryMutex;
        std::array<Diagnostics::RawSwapchainEvent, Diagnostics::sSwapchainEvents> mHistory{};
        std::uint32_t mHistoryCount = 0;
    };
}

#endif
