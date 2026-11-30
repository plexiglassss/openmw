#include "fixture.hpp"

#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/swapchain.hpp>

#include <array>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <SDL.h>
#include <SDL_vulkan.h>

namespace Vulkan
{
    struct SwapchainTestAccess
    {
        static void setFittedExtent(Swapchain& swapchain, VkExtent2D extent) { swapchain.mSize = extent; }
    };
}

namespace
{
    using namespace Vulkan;

    TEST(VulkanSwapchain, prefers_an_8bit_unorm_format)
    {
        constexpr VkColorSpaceKHR nonlinear = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        const std::vector<VkSurfaceFormatKHR> rgba{ { VK_FORMAT_A2B10G10R10_UNORM_PACK32, nonlinear },
            { VK_FORMAT_R8G8B8A8_SRGB, nonlinear }, { VK_FORMAT_R8G8B8A8_UNORM, nonlinear } };
        EXPECT_EQ(chooseFormat(rgba).format, VK_FORMAT_R8G8B8A8_UNORM);
        const std::vector<VkSurfaceFormatKHR> srgbFirst{ { VK_FORMAT_B8G8R8A8_SRGB, nonlinear },
            { VK_FORMAT_A2B10G10R10_UNORM_PACK32, nonlinear } };
        EXPECT_EQ(chooseFormat(srgbFirst).format, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        const std::vector<VkSurfaceFormatKHR> both{ { VK_FORMAT_R8G8B8A8_UNORM, nonlinear },
            { VK_FORMAT_B8G8R8A8_UNORM, nonlinear } };
        EXPECT_EQ(chooseFormat(both).format, VK_FORMAT_B8G8R8A8_UNORM);
    }

    TEST(VulkanSwapchain, falls_back_from_immediate_to_mailbox)
    {
        const std::vector<VkPresentModeKHR> modes{ VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR };
        EXPECT_EQ(chooseMode(modes, PresentMode::Immediate, false), VK_PRESENT_MODE_MAILBOX_KHR);
        const std::vector<VkPresentModeKHR> fifo{ VK_PRESENT_MODE_FIFO_KHR };
        EXPECT_EQ(chooseMode(fifo, PresentMode::Immediate, true), VK_PRESENT_MODE_FIFO_KHR);
        EXPECT_EQ(chooseMode(fifo, PresentMode::Fifo, true), VK_PRESENT_MODE_FIFO_KHR);
    }

    TEST(VulkanSwapchain, falls_back_from_adaptive_to_paced_mailbox)
    {
        const std::vector<VkPresentModeKHR> modes{ VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR };
        EXPECT_EQ(chooseMode(modes, PresentMode::FifoRelaxed, true), VK_PRESENT_MODE_MAILBOX_KHR);
        // Without present wait nothing would cap mailbox.
        EXPECT_EQ(chooseMode(modes, PresentMode::FifoRelaxed, false), VK_PRESENT_MODE_FIFO_KHR);
        EXPECT_EQ(chooseMode(modes, PresentMode::Fifo, true), VK_PRESENT_MODE_FIFO_KHR);
        const std::vector<VkPresentModeKHR> relaxed{ VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR,
            VK_PRESENT_MODE_MAILBOX_KHR };
        EXPECT_EQ(chooseMode(relaxed, PresentMode::FifoRelaxed, true), VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    }

    TEST(VulkanSwapchain, counts_a_suboptimal_present_as_shown)
    {
        EXPECT_TRUE(presentShown(VK_SUCCESS));
        // The image reaches the screen; only the swapchain is stale.
        EXPECT_TRUE(presentShown(VK_SUBOPTIMAL_KHR));
        EXPECT_FALSE(presentShown(VK_ERROR_OUT_OF_DATE_KHR));
        EXPECT_FALSE(presentShown(VK_ERROR_SURFACE_LOST_KHR));
    }

    TEST(VulkanSwapchain, fits_the_surface_extent)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkSurfaceCapabilitiesKHR capabilities{};
        capabilities.minImageExtent = { 1, 1 };
        capabilities.maxImageExtent = { 4096, 4096 };
        // X11 reports the window's extent.
        capabilities.currentExtent = { 1280, 720 };
        EXPECT_EQ(fitExtent(capabilities, { 800, 600 }).width, 1280u);
        // Wayland reports none; the wanted extent is clamped.
        capabilities.currentExtent = { UINT32_MAX, UINT32_MAX };
        EXPECT_EQ(fitExtent(capabilities, { 800, 600 }).height, 600u);
        EXPECT_EQ(fitExtent(capabilities, { 8000, 600 }).width, 4096u);
        // A minimised window has no area.
        capabilities.currentExtent = { 0, 0 };
        EXPECT_EQ(fitExtent(capabilities, { 800, 600 }).width, 0u);
    }

    TEST(VulkanSwapchain, honours_zero_requested_extent_with_fixed_surface)
    {
        VkSurfaceCapabilitiesKHR capabilities{};
        capabilities.minImageExtent = { 1, 1 };
        capabilities.maxImageExtent = { 4096, 4096 };
        for (const VkExtent2D surface : { VkExtent2D{ 1280, 720 }, VkExtent2D{ UINT32_MAX, UINT32_MAX } })
        {
            capabilities.currentExtent = surface;
            for (const VkExtent2D wanted : { VkExtent2D{ 0, 0 }, VkExtent2D{ 0, 480 }, VkExtent2D{ 640, 0 } })
            {
                const VkExtent2D fitted = fitExtent(capabilities, wanted);
                EXPECT_EQ(fitted.width, 0u);
                EXPECT_EQ(fitted.height, 0u);
            }
        }
    }

    constexpr VkSurfaceTransformFlagBitsKHR sIdentity = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    constexpr VkSurfaceTransformFlagBitsKHR sRotate90 = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
    constexpr VkSurfaceTransformFlagBitsKHR sRotate180 = VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR;
    constexpr VkSurfaceTransformFlagBitsKHR sRotate270 = VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;

    /// A portrait phone's surface as Android reports it.
    VkSurfaceCapabilitiesKHR phoneSurface(VkSurfaceTransformFlagBitsKHR transform)
    {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkSurfaceCapabilitiesKHR capabilities{};
        capabilities.minImageExtent = { 1, 1 };
        capabilities.maxImageExtent = { 4096, 4096 };
        capabilities.supportedTransforms
            = sIdentity | sRotate90 | sRotate180 | sRotate270 | VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR;
        capabilities.currentTransform = transform;
        // The extent is the window as the user holds it.
        const bool turned = transform == sRotate90 || transform == sRotate270;
        capabilities.currentExtent = turned ? VkExtent2D{ 2340, 1080 } : VkExtent2D{ 1080, 2340 };
        return capabilities;
    }

    TEST(VulkanSwapchain, presents_upright_on_rotated_surfaces)
    {
        for (const VkSurfaceTransformFlagBitsKHR transform : { sIdentity, sRotate90, sRotate180, sRotate270 })
        {
            SCOPED_TRACE(static_cast<int>(transform));
            const VkSurfaceCapabilitiesKHR capabilities = phoneSurface(transform);
            const SurfaceFit fit = fitSurface(capabilities, { 1280, 720 });
            // The renderer never rotates; the compositor does.
            EXPECT_EQ(fit.mTransform, sIdentity);
            EXPECT_EQ(fit.mExtent.width, capabilities.currentExtent.width);
            EXPECT_EQ(fit.mExtent.height, capabilities.currentExtent.height);
            EXPECT_EQ(fit.mSurface, transform);
        }
        // A surface without identity keeps its own transform.
        VkSurfaceCapabilitiesKHR fixed = phoneSurface(sRotate90);
        fixed.supportedTransforms = sRotate90;
        EXPECT_EQ(fitSurface(fixed, { 1280, 720 }).mTransform, sRotate90);
    }

    TEST(VulkanSwapchain, rebuilds_once_per_rotation)
    {
        // A steady turned surface keeps its swapchain.
        const SurfaceFit landscape = fitSurface(phoneSurface(sRotate90), { 2340, 1080 });
        EXPECT_FALSE(surfaceMoved(phoneSurface(sRotate90), landscape));

        EXPECT_TRUE(surfaceMoved(phoneSurface(sRotate270), landscape));
        const SurfaceFit turned = fitSurface(phoneSurface(sRotate270), landscape.mExtent);
        EXPECT_FALSE(surfaceMoved(phoneSurface(sRotate270), turned));

        EXPECT_TRUE(surfaceMoved(phoneSurface(sIdentity), turned));
        const SurfaceFit portrait = fitSurface(phoneSurface(sIdentity), turned.mExtent);
        EXPECT_EQ(portrait.mExtent.width, 1080u);
        EXPECT_FALSE(surfaceMoved(phoneSurface(sIdentity), portrait));
        EXPECT_TRUE(surfaceMoved(phoneSurface(sRotate180), portrait));
    }

    /// Uses an SDL window when the loader has no headless surface, or when CI
    /// explicitly requests real window-system presentation under Xvfb.
    struct Headless
    {
        std::unique_ptr<Instance> mInstance;
        std::unique_ptr<Device> mDevice;
        std::unique_ptr<FrameRing> mRing;
        VkSurfaceKHR mSurface = VK_NULL_HANDLE;
        std::string mError;
        SDL_Window* mWindow = nullptr;
        bool mVideo = false;

        VkSurfaceKHR makeSurface() const
        {
            if (mWindow != nullptr)
            {
                VkSurfaceKHR surface = VK_NULL_HANDLE;
                if (SDL_Vulkan_CreateSurface(mWindow, mInstance->handle(), &surface) != SDL_TRUE)
                    throw std::runtime_error(SDL_GetError());
                return surface;
            }
            const auto create = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
                vkGetInstanceProcAddr(mInstance->handle(), "vkCreateHeadlessSurfaceEXT"));
            VkHeadlessSurfaceCreateInfoEXT surfaceInfo{};
            surfaceInfo.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
            VkSurfaceKHR surface = VK_NULL_HANDLE;
            check(create(mInstance->handle(), &surfaceInfo, nullptr, &surface), "vkCreateHeadlessSurfaceEXT");
            return surface;
        }

        void resize(VkExtent2D size) const
        {
            if (mWindow == nullptr)
                return;
            SDL_SetWindowSize(mWindow, static_cast<int>(size.width), static_cast<int>(size.height));
            // Surface capabilities must observe the actual X11 resize before
            // the same recreate assertions used by the headless path run.
            const Uint64 deadline = SDL_GetTicks64() + 1000;
            while (true)
            {
                SDL_PumpEvents();
                VkSurfaceCapabilitiesKHR caps{};
                check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mDevice->physical(), mSurface, &caps),
                    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
                if (caps.currentExtent.width == size.width && caps.currentExtent.height == size.height)
                    return;
                if (SDL_GetTicks64() >= deadline)
                    throw std::runtime_error("SDL Vulkan surface did not reach the requested test size");
                SDL_Delay(1);
            }
        }

        ~Headless()
        {
            mRing.reset();
            mDevice.reset();
            if (mSurface != VK_NULL_HANDLE && mInstance != nullptr)
                vkDestroySurfaceKHR(mInstance->handle(), mSurface, nullptr);
            mInstance.reset();
            if (mWindow != nullptr)
                SDL_DestroyWindow(mWindow);
            if (mVideo)
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
    };

    void open(Headless& headless)
    {
        try
        {
            InstanceOptions options;
            options.mEntry = TestingVulkan::entry();
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            const char* const window = std::getenv("OPENMW_TEST_SWAPCHAIN_WINDOW");
            const bool useWindow = (window != nullptr && std::string_view(window) == "1")
                || !hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
            std::string surfaceKind = "VK_EXT_headless_surface";
            if (useWindow)
            {
                SDL_SetMainReady();
                if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
                    throw std::runtime_error(SDL_GetError());
                headless.mVideo = true;
                headless.mWindow = SDL_CreateWindow("Vulkan swapchain test", SDL_WINDOWPOS_UNDEFINED,
                    SDL_WINDOWPOS_UNDEFINED, 640, 480, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
                if (headless.mWindow == nullptr)
                    throw std::runtime_error(SDL_GetError());
                unsigned int count = 0;
                if (SDL_Vulkan_GetInstanceExtensions(headless.mWindow, &count, nullptr) != SDL_TRUE)
                    throw std::runtime_error(SDL_GetError());
                std::vector<const char*> names(count);
                if (SDL_Vulkan_GetInstanceExtensions(headless.mWindow, &count, names.data()) != SDL_TRUE)
                    throw std::runtime_error(SDL_GetError());
                options.mWindowExtensions.assign(names.begin(), names.end());
                surfaceKind = std::string("SDL/") + SDL_GetCurrentVideoDriver();
            }
            else
                options.mWindowExtensions = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
            ::testing::Test::RecordProperty("swapchain_surface", surfaceKind);
            std::cout << "Swapchain test surface: " << surfaceKind << '\n';
            headless.mInstance = std::make_unique<Instance>(options);
            headless.mSurface = headless.makeSurface();
            headless.mDevice = std::make_unique<Device>(*headless.mInstance, headless.mSurface);
            FrameOptions ring;
            ring.mStagingBytes = 4096;
            ring.mDescriptorSets = 4;
            headless.mRing = std::make_unique<FrameRing>(*headless.mDevice, ring);
        }
        catch (const std::exception& error)
        {
            headless.mError = error.what();
            headless.mRing.reset();
            headless.mDevice.reset();
        }
    }

    void clearImage(Device& device, VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to)
    {
        VkImageMemoryBarrier2 barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        device.commands().pipelineBarrier(commands, &dependency);
    }

    /// Opens the slot before its semaphore is reused.
    std::optional<std::uint32_t> acquireInto(
        Headless& headless, Swapchain& swapchain, std::size_t slot, std::uint64_t timeout)
    {
        headless.mRing->begin(slot);
        return swapchain.acquire(slot, timeout);
    }

    /// Clears the acquired image and submits, without presenting.
    void submitClear(Headless& headless, Swapchain& swapchain, std::size_t slot, std::uint32_t index)
    {
        FrameRing& ring = *headless.mRing;
        const VkClearColorValue colour{ { 0.1f, 0.2f, 0.3f, 1.0f } };
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        clearImage(*headless.mDevice, ring.commands(), swapchain.image(index), VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(
            ring.commands(), swapchain.image(index), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range);
        clearImage(*headless.mDevice, ring.commands(), swapchain.image(index), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

        VkSemaphoreSubmitInfo wait{};
        wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait.semaphore = swapchain.acquired(slot);
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSemaphoreSubmitInfo signal{};
        signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signal.semaphore = swapchain.ready(index);
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ring.submit({ &wait, 1 }, { &signal, 1 });
    }

    /// Acquires, clears and presents; none without an image.
    std::optional<std::uint64_t> cycle(Headless& headless, Swapchain& swapchain, std::size_t frame)
    {
        const std::size_t slot = frame % sFramesInFlight;
        const std::optional<std::uint32_t> index = acquireInto(headless, swapchain, slot, UINT64_MAX);
        if (!index.has_value())
        {
            headless.mRing->submit({}, {});
            return std::nullopt;
        }
        submitClear(headless, swapchain, slot, *index);
        return swapchain.present(*index, swapchain.ready(*index));
    }

    /// Fails on any validation message; loader notices pass.
    void expectNoMessages(const Headless& headless)
    {
        for (const DebugMessage& message : headless.mInstance->messages())
            if (message.mId != "Loader Message")
                ADD_FAILURE() << message.mId << ": " << message.mText;
    }

    TEST(VulkanSwapchain, cycles_and_recreates)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        Device& device = *headless.mDevice;
        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        options.mMode = PresentMode::Fifo;
        Swapchain swapchain(device, options);

        EXPECT_GE(swapchain.images(), 3u);
        EXPECT_EQ(swapchain.size().width, 640u);
        EXPECT_EQ(swapchain.size().height, 480u);
        EXPECT_NE(swapchain.view(0), VK_NULL_HANDLE);
        EXPECT_EQ(swapchain.format(), VK_FORMAT_B8G8R8A8_UNORM);
        EXPECT_EQ(swapchain.state(), SwapchainState::Ready);

        for (std::size_t frame = 0; frame < 3; ++frame)
        {
            const std::optional<std::uint64_t> present = cycle(headless, swapchain, frame);
            ASSERT_TRUE(present.has_value());
            EXPECT_EQ(*present, frame + 1);
            EXPECT_EQ(swapchain.waitForPresent(*present, UINT64_MAX), device.caps().mPresentWait);
        }
        device.waitIdle();

        headless.resize({ 800, 600 });
        swapchain.recreate({ 800, 600 });
        EXPECT_EQ(swapchain.size().width, 800u);
        EXPECT_EQ(swapchain.size().height, 600u);
        EXPECT_GE(swapchain.images(), 3u);
        EXPECT_EQ(swapchain.builds(), 2u);
        headless.mRing->waitAll();
    }

    TEST(VulkanSwapchain, suspends_without_area_and_resumes)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);
        ASSERT_TRUE(cycle(headless, swapchain, 0).has_value());

        swapchain.recreate({ 0, 0 });
        EXPECT_EQ(swapchain.state(), SwapchainState::Suspended);
        EXPECT_FALSE(cycle(headless, swapchain, 1).has_value());
        EXPECT_EQ(swapchain.state(), SwapchainState::Suspended);
        EXPECT_EQ(swapchain.builds(), 1u);

        swapchain.recreate({ 640, 480 });
        EXPECT_EQ(swapchain.state(), SwapchainState::Ready);
        EXPECT_EQ(swapchain.builds(), 2u);
        EXPECT_TRUE(cycle(headless, swapchain, 2).has_value());
        headless.mRing->waitAll();
        expectNoMessages(headless);
    }

    TEST(VulkanSwapchain, retries_requested_size_after_zero_fitted_extent)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);
        ASSERT_TRUE(cycle(headless, swapchain, 0).has_value());

        // Reproduce the stored result of a temporarily zero surface without
        // relying on a window manager to minimise a CI window. The retry and
        // subsequent presentation use the actual Vulkan device and surface.
        SwapchainTestAccess::setFittedExtent(swapchain, {});
        ASSERT_TRUE(swapchain.noteResult(VK_ERROR_OUT_OF_DATE_KHR, Diagnostics::DriverCall::Acquire));
        EXPECT_EQ(swapchain.state(), SwapchainState::Stale);
        ASSERT_TRUE(cycle(headless, swapchain, 1).has_value());
        EXPECT_EQ(swapchain.state(), SwapchainState::Ready);
        EXPECT_EQ(swapchain.size().width, 640u);
        EXPECT_EQ(swapchain.size().height, 480u);
        EXPECT_EQ(swapchain.builds(), 2u);
        headless.mRing->waitAll();
        expectNoMessages(headless);
    }

    TEST(VulkanSwapchain, rebuilds_a_stale_swapchain_once)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);
        ASSERT_TRUE(cycle(headless, swapchain, 0).has_value());

        EXPECT_TRUE(swapchain.noteResult(VK_SUBOPTIMAL_KHR, Diagnostics::DriverCall::Present));
        EXPECT_EQ(swapchain.state(), SwapchainState::Stale);
        EXPECT_TRUE(cycle(headless, swapchain, 1).has_value());
        EXPECT_EQ(swapchain.state(), SwapchainState::Ready);
        EXPECT_EQ(swapchain.builds(), 2u);
        EXPECT_TRUE(cycle(headless, swapchain, 2).has_value());
        EXPECT_EQ(swapchain.builds(), 2u);
        headless.mRing->waitAll();
    }

    TEST(VulkanSwapchain, keeps_presenting_while_suboptimal)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);
        // Some hybrid laptops report every result as suboptimal.
        const auto suboptimal = [&](std::size_t first, std::size_t count) {
            for (std::size_t frame = first; frame < first + count; ++frame)
            {
                ASSERT_TRUE(cycle(headless, swapchain, frame).has_value());
                EXPECT_TRUE(swapchain.noteResult(VK_SUBOPTIMAL_KHR, Diagnostics::DriverCall::Acquire));
                EXPECT_TRUE(swapchain.noteResult(VK_SUBOPTIMAL_KHR, Diagnostics::DriverCall::Present));
            }
        };
        suboptimal(0, 8);
        EXPECT_LE(swapchain.builds(), 2u);
        const std::uint32_t steady = swapchain.builds();

        // A resized window rebuilds exactly once.
        headless.resize({ 800, 600 });
        swapchain.recreate({ 800, 600 });
        suboptimal(8, 8);
        EXPECT_EQ(swapchain.builds(), steady + 1);
        EXPECT_EQ(swapchain.size().width, 800u);
        headless.mRing->waitAll();
        expectNoMessages(headless);
    }

    TEST(VulkanSwapchain, keeps_failed_results_and_rebuilds_in_its_history)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);
        ASSERT_TRUE(cycle(headless, swapchain, 0).has_value());
        swapchain.noteResult(VK_ERROR_OUT_OF_DATE_KHR, Diagnostics::DriverCall::Present);
        ASSERT_TRUE(cycle(headless, swapchain, 1).has_value());
        headless.mRing->waitAll();

        std::vector<char> room(sizeof(Diagnostics::RawHeader) + 4 * sizeof(Diagnostics::RawSwapchainEvent));
        ASSERT_EQ(
            swapchain.copyHistory(room), sizeof(Diagnostics::RawHeader) + 3 * sizeof(Diagnostics::RawSwapchainEvent));
        std::array<Diagnostics::RawSwapchainEvent, 3> events;
        std::memcpy(events.data(), room.data() + sizeof(Diagnostics::RawHeader), sizeof(events));
        EXPECT_EQ(events[0].mCall, static_cast<std::uint32_t>(Diagnostics::DriverCall::Swapchain));
        EXPECT_EQ(events[0].mBuilds, 1u);
        EXPECT_EQ(events[1].mCall, static_cast<std::uint32_t>(Diagnostics::DriverCall::Present));
        EXPECT_EQ(events[1].mResult, VK_ERROR_OUT_OF_DATE_KHR);
        EXPECT_EQ(events[1].mState, static_cast<std::uint32_t>(SwapchainState::Stale));
        EXPECT_EQ(events[2].mCall, static_cast<std::uint32_t>(Diagnostics::DriverCall::Swapchain));
        EXPECT_EQ(events[2].mBuilds, 2u);
        EXPECT_LT(events[0].mTime, events[1].mTime);
    }

    TEST(VulkanSwapchain, suspends_when_no_image_is_free)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        SwapchainOptions options;
        options.mSurface = headless.mSurface;
        options.mSize = { 640, 480 };
        Swapchain swapchain(*headless.mDevice, options);

        // With every image held, the acquire times out.
        std::vector<std::uint32_t> held;
        for (std::size_t frame = 0; frame <= swapchain.images(); ++frame)
        {
            const std::size_t slot = frame % sFramesInFlight;
            const std::optional<std::uint32_t> index = acquireInto(headless, swapchain, slot, 1'000'000);
            if (!index.has_value())
            {
                headless.mRing->submit({}, {});
                break;
            }
            submitClear(headless, swapchain, slot, *index);
            held.push_back(*index);
        }
        ASSERT_FALSE(held.empty());
        EXPECT_LE(held.size(), swapchain.images());
        EXPECT_EQ(swapchain.state(), SwapchainState::Suspended);

        swapchain.present(held.front(), swapchain.ready(held.front()));
        const std::size_t slot = (held.size() + 1) % sFramesInFlight;
        // A real compositor may need a refresh interval to release the image.
        const std::uint64_t timeout = headless.mWindow != nullptr ? 1'000'000'000 : 1'000'000;
        const std::optional<std::uint32_t> index = acquireInto(headless, swapchain, slot, timeout);
        EXPECT_TRUE(index.has_value());
        EXPECT_EQ(swapchain.state(), SwapchainState::Ready);
        EXPECT_EQ(swapchain.builds(), 1u);
        if (index.has_value())
            submitClear(headless, swapchain, slot, *index);
        else
            headless.mRing->submit({}, {});
        headless.mRing->waitAll();
        expectNoMessages(headless);
    }

    TEST(VulkanSwapchain, rebinds_a_lost_surface)
    {
        Headless headless;
        open(headless);
        if (headless.mRing == nullptr)
            GTEST_SKIP() << headless.mError;

        const VkSurfaceKHR replacement = headless.makeSurface();
        {
            SwapchainOptions options;
            options.mSurface = headless.mSurface;
            options.mSize = { 640, 480 };
            Swapchain swapchain(*headless.mDevice, options);
            ASSERT_TRUE(cycle(headless, swapchain, 0).has_value());

            EXPECT_TRUE(swapchain.noteResult(VK_ERROR_SURFACE_LOST_KHR, Diagnostics::DriverCall::Present));
            EXPECT_EQ(swapchain.state(), SwapchainState::Lost);
            EXPECT_FALSE(cycle(headless, swapchain, 1).has_value());
            EXPECT_EQ(swapchain.builds(), 1u);

            swapchain.rebind(replacement);
            EXPECT_EQ(swapchain.state(), SwapchainState::Ready);
            EXPECT_EQ(swapchain.builds(), 2u);
            EXPECT_TRUE(cycle(headless, swapchain, 2).has_value());
            headless.mRing->waitAll();
        }
        vkDestroySurfaceKHR(headless.mInstance->handle(), replacement, nullptr);
    }
}
