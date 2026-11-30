#include "renderer.hpp"

#include <format>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <SDL_video.h>
#include <SDL_vulkan.h>

#include <osgViewer/Viewer>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/json.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/thread.hpp>
#include <components/settings/settings.hpp>
#include <components/vulkan/deviceprofile.hpp>

#include "../frame/framedriver.hpp"
#include "../frame/framedump.hpp"

namespace MWRender::Clockwork
{
    namespace
    {
        Vulkan::Entry deviceEntry(Settings::RendererEntry entry)
        {
            switch (entry)
            {
                case Settings::RendererEntry::Vulkan14:
                    return Vulkan::Entry::Vulkan14;
                case Settings::RendererEntry::Vulkan13:
                    return Vulkan::Entry::Vulkan13;
                case Settings::RendererEntry::Vulkan12:
                    return Vulkan::Entry::Vulkan12;
                case Settings::RendererEntry::OpenGL:
                    break;
            }
            return Vulkan::Entry::Vulkan14;
        }

        Shader::SpirvTarget shaderTarget(Settings::RendererEntry entry)
        {
            switch (entry)
            {
                case Settings::RendererEntry::Vulkan14:
                    return Shader::SpirvTarget::Vulkan14;
                case Settings::RendererEntry::Vulkan13:
                    return Shader::SpirvTarget::Vulkan13;
                case Settings::RendererEntry::Vulkan12:
                    return Shader::SpirvTarget::Vulkan12;
                case Settings::RendererEntry::OpenGL:
                    break;
            }
            return Shader::SpirvTarget::Vulkan14;
        }

        Vulkan::PresentMode presentMode(SDLUtil::VSyncMode mode)
        {
            switch (mode)
            {
                case SDLUtil::VSyncMode::Disabled:
                    return Vulkan::PresentMode::Immediate;
                case SDLUtil::VSyncMode::Adaptive:
                    return Vulkan::PresentMode::FifoRelaxed;
                default:
                    return Vulkan::PresentMode::Fifo;
            }
        }

        std::vector<const char*> windowExtensions(SDL_Window* window)
        {
            if (window == nullptr)
            {
                if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
                    throw std::runtime_error("The Vulkan loader lacks VK_EXT_headless_surface");
                return { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
            }

            unsigned count = 0;
            if (SDL_Vulkan_GetInstanceExtensions(window, &count, nullptr) != SDL_TRUE)
                throw std::runtime_error(std::string("SDL offers no surface extension: ") + SDL_GetError());
            std::vector<const char*> names(count);
            if (SDL_Vulkan_GetInstanceExtensions(window, &count, names.data()) != SDL_TRUE)
                throw std::runtime_error(std::string("SDL offers no surface extension: ") + SDL_GetError());
            return names;
        }
    }

    Renderer::Surface::Surface(const Vulkan::Instance& instance, SDL_Window* window)
        : mInstance(instance)
    {
        if (window != nullptr)
        {
            if (SDL_Vulkan_CreateSurface(window, instance.handle(), &mSurface) != SDL_TRUE)
                throw std::runtime_error(std::string("SDL made no surface: ") + SDL_GetError());
            return;
        }

        const auto create = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
            vkGetInstanceProcAddr(instance.handle(), "vkCreateHeadlessSurfaceEXT"));
        if (create == nullptr)
            throw std::runtime_error("This loader has no headless surface");
        VkHeadlessSurfaceCreateInfoEXT createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
        Vulkan::check(create(instance.handle(), &createInfo, nullptr, &mSurface), "vkCreateHeadlessSurfaceEXT");
    }

    Renderer::Surface::~Surface()
    {
        vkDestroySurfaceKHR(mInstance.handle(), mSurface, nullptr);
    }

    void StartMarker::noteFrame(std::optional<VkResult> present)
    {
        if (mPath.empty() || (present.has_value() && !Vulkan::presentShown(*present)))
            return;
        mStatus.mOutcome = "success";
        Settings::writeRendererStatus(mPath, mStatus);
        mPath.clear();
    }

    Renderer::Renderer(const RendererOptions& options)
        : mCachePath(options.mCachePath)
        , mStart{ options.mStatusPath, options.mStatus }
        , mWindow(options.mWindow)
        , mEntry(options.mEntry)
        , mWantedMode(presentMode(options.mVsync))
    {
        Vulkan::InstanceOptions instanceOptions;
        instanceOptions.mWindowExtensions = windowExtensions(options.mWindow);
        instanceOptions.mValidation = options.mValidation;
        instanceOptions.mProfile = options.mProfile;
        instanceOptions.mFullDiagnostics = options.mFullDiagnostics;
        instanceOptions.mEntry = deviceEntry(options.mEntry);
        mInstance = std::make_unique<Vulkan::Instance>(instanceOptions);
        mSurface = std::make_unique<Surface>(*mInstance, options.mWindow);

        mDevice = std::make_unique<Vulkan::Device>(*mInstance, mSurface->handle());
        mLayouts = std::make_unique<Vulkan::Layouts>(*mDevice);
        Vulkan::FrameOptions frameOptions;
        // One set per draw view and twin.
        frameOptions.mDescriptorSets = 2 * static_cast<std::uint32_t>(Clockwork::sDrawViews) + 2;
        frameOptions.mSetSizes = Vulkan::ringSetSizes(*mLayouts);
        mRing = std::make_unique<Vulkan::FrameRing>(*mDevice, frameOptions);
        mCache = std::make_unique<Vulkan::PipelineCache>(*mDevice, options.mCachePath,
            Vulkan::pipelineCacheLimit(Misc::getPhysicalMemoryBytes(), mDevice->caps().mDiscrete));
        mSet = std::make_unique<Vulkan::Set1>(*mDevice, *mLayouts, *mRing);
        mImages = std::make_unique<Vulkan::Images>(*mDevice, *mSet, *mRing);

        mWantedSize = VkExtent2D{ options.mWidth, options.mHeight };
        Vulkan::SwapchainOptions swapchainOptions;
        swapchainOptions.mSurface = mSurface->handle();
        swapchainOptions.mSize = mWantedSize;
        swapchainOptions.mMode = mWantedMode;
        mSwapchain = std::make_unique<Vulkan::Swapchain>(*mDevice, swapchainOptions);
        mDriver = std::make_unique<FrameDriver>(*this);
    }

    Renderer::~Renderer() = default;

    void Renderer::stop(bool restore)
    {
        mDriver->stop(restore);
    }

    void Renderer::detachScene(bool restore)
    {
        mDriver->detachScene(restore);
        mRing->waitAll();
    }

    SceneDevice Renderer::sceneDevice() const
    {
        SceneDevice device;
        device.mDriver = mDriver.get();
        device.mDevice = mDevice.get();
        device.mRing = mRing.get();
        device.mLayouts = mLayouts.get();
        device.mImages = mImages.get();
        device.mSet = mSet.get();
        device.mCache = mCache.get();
        device.mCachePath = mCachePath;
        device.mTarget = shaderTarget(mEntry);
        return device;
    }

    void Renderer::setScene(GpuScene* scene, Shader::ShaderManager* shaders)
    {
        mDriver->setScene(scene, shaders);
    }

    void Renderer::setGuiShaders(Shader::ShaderManager* shaders)
    {
        mDriver->setGuiShaders(shaders);
    }

    void Renderer::setWorldShadows(SceneUtil::WorldShadowManager* shadows)
    {
        mDriver->setWorldShadows(shadows);
    }

    void Renderer::setFarShadows(SceneUtil::FarShadowMap* shadows)
    {
        mDriver->setFarShadows(shadows);
    }

    void Renderer::setGiSun(SceneUtil::FarShadowMap* map)
    {
        mDriver->setGiSun(map);
    }

    void Renderer::setTerrainHorizon(TerrainHorizon* horizon)
    {
        mDriver->setTerrainHorizon(horizon);
    }

    void Renderer::setPostProcessor(PostProcessor* processor)
    {
        mDriver->setPostProcessor(processor);
    }

    void Renderer::setStats(const Resource::Profiler* profiler, const Resource::StatsHandler* resources,
        const Diagnostics::BlackBox* blackBox)
    {
        mDriver->setStats(profiler, resources, blackBox);
    }

    void Renderer::setLocalShadows(SceneUtil::LocalShadowManager* shadows)
    {
        mDriver->setLocalShadows(shadows);
    }

    void Renderer::setActorCapsules(std::vector<SceneUtil::ActorCapsule> capsules)
    {
        mDriver->setActorCapsules(std::move(capsules));
    }

    void Renderer::setSceneState(const SceneState& state)
    {
        mDriver->setSceneState(state);
    }

    void drawLoadingFrames(osgViewer::Viewer& viewer, unsigned int limit, const std::function<unsigned int()>& pending,
        const std::function<void(unsigned int)>& frame)
    {
        for (unsigned int leg = 0; leg < limit; ++leg)
        {
            const unsigned int left = pending();
            if (left == 0)
                break;
            frame(left);
            // The driver skips a frame repeating a queued number.
            viewer.setDone(false);
            viewer.advance(viewer.getFrameStamp()->getSimulationTime());
        }
    }

    void drawProbeFrame(osgViewer::Viewer& viewer, const std::function<void()>& frame)
    {
        // Rigs find their skeletons in the update traversal.
        viewer.updateTraversal();
        frame();
        // The driver skips a frame repeating a queued number.
        viewer.setDone(false);
        viewer.advance(viewer.getFrameStamp()->getSimulationTime());
    }

    bool Renderer::frame(osgViewer::Viewer& viewer, FrameKind kind)
    {
        mDriver->frame(viewer, kind);
        return !mFailed.load(std::memory_order_relaxed);
    }

    void Renderer::pace()
    {
        mDriver->pace();
    }

    void Renderer::expectCellLoad(bool expected)
    {
        mDriver->expectCellLoad(expected);
    }

    PresentState Renderer::presentState() const
    {
        PresentState state;
        {
            const std::lock_guard<std::mutex> lock(mWantedMutex);
            state = mPresentState;
        }
        const VmaAllocator allocator = mDevice->allocator();
        const VkPhysicalDeviceMemoryProperties* properties = nullptr;
        vmaGetMemoryProperties(allocator, &properties);
        std::vector<VmaBudget> budgets(properties->memoryHeapCount);
        vmaGetHeapBudgets(allocator, budgets.data());
        for (const VmaBudget& budget : budgets)
            state.mDeviceBytes += budget.usage;
        return state;
    }

    void Renderer::discoverNext()
    {
        mDriver->discoverNext();
    }

    void Renderer::probeNext()
    {
        mDriver->probeNext();
    }

    void Renderer::buildNext()
    {
        mDriver->buildNext();
    }

    bool Renderer::retryShadows()
    {
        return mDriver->retryShadows();
    }

    unsigned int Renderer::farShadowCycle() const
    {
        return mDriver->farShadowCycle();
    }

    bool Renderer::preparingViews() const
    {
        return mDriver->preparingViews();
    }

    void Renderer::preparePost()
    {
        mDriver->preparePost();
    }

    void Renderer::enablePost()
    {
        mDriver->enablePost();
    }

    std::optional<PostWish> Renderer::postWish() const
    {
        return mDriver->postWish();
    }

    bool Renderer::takePostChange()
    {
        return mDriver->takePostChange();
    }

    void Renderer::completeMaterials()
    {
        mDriver->completeMaterials();
    }

    bool Renderer::compilingPost() const
    {
        return mDriver->compilingPost();
    }

    bool Renderer::preparingPost() const
    {
        return mDriver->preparingPost();
    }

    void Renderer::checkPreparation()
    {
        mDriver->checkPreparation();
    }

    std::vector<PassProfile> Renderer::materialProfiles() const
    {
        return mDriver->materialProfiles();
    }

    bool Renderer::slotSurface() const
    {
        return slotSurfaceWanted(device().caps());
    }

    void Renderer::quiesce()
    {
        mDriver->quiesce();
    }

    void Renderer::savePipelineCache()
    {
        mCache->saveInBackground();
    }

    bool Renderer::screenshot(osg::Image& image, osgViewer::Viewer& viewer, osg::Image* withGui)
    {
        return mDriver->lastFrame(image, viewer, withGui);
    }

    void Renderer::freezeView(const osg::Texture* texture)
    {
        mDriver->freeze(texture);
    }

    bool Renderer::copyFrameToTexture(const osg::Texture* texture, unsigned int frame, bool afterGui)
    {
        return mDriver->copyFrameToTexture(texture, frame, afterGui);
    }

    void Renderer::dumpFrames(const FrameDumpRequest& request)
    {
        mDriver->setDump(request.mDirectory.empty() ? nullptr : std::make_unique<FrameDump>(request));
    }

    bool Renderer::dumping() const
    {
        return mDriver->dumping();
    }

    void Renderer::setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink)
    {
        mDriver->setTraceVideo(std::move(sink));
    }

    ShadowState Renderer::takeShadowState()
    {
        return mDriver->takeShadowState();
    }

    std::vector<TargetCapture> Renderer::takeTargets()
    {
        return mDriver->takeTargets();
    }

    void Renderer::requestCapture(bool gui)
    {
        mDriver->requestCapture(gui);
    }

    bool Renderer::takeCapture(CapturedFrame& captured)
    {
        return mDriver->takeCapture(captured);
    }

    std::span<const std::string> Renderer::viewNames() const
    {
        return mDriver->viewNames();
    }

    void Renderer::describe(Diagnostics::Runtime& facts) const
    {
        const Vulkan::DeviceDescription description = mInstance->describe(mDevice->index());
        const Vulkan::VulkanCaps& caps = mDevice->caps();
        const std::uint32_t api = description.mApiVersion;

        facts.mDeviceName = description.mName;
        facts.mDriver = description.mDriverName + " " + description.mDriverInfo;
        facts.mDiscrete = description.mType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        facts.mMaxArrayLayers = description.mMaxArrayLayers;
        for (const Vulkan::MemoryHeapInfo& heap : description.mHeaps)
            if ((heap.mFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
                facts.mDeviceMemory = std::max<std::uint64_t>(facts.mDeviceMemory, heap.mSize);
        facts.mDeviceBudget = caps.mBudget;
        facts.mApiVersion
            = std::format("{}.{}.{}", VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api));

        Diagnostics::Json json;
        json.beginObject();
        json.pair("name", description.mName);
        json.key("vendor_id").value(static_cast<double>(description.mVendorId));
        json.key("device_id").value(static_cast<double>(description.mDeviceId));
        json.key("type").value(static_cast<double>(description.mType));
        json.key("driver_id").value(static_cast<double>(description.mDriverId));
        json.pair("driver_name", description.mDriverName);
        json.pair("driver_info", description.mDriverInfo);
        json.pair("conformance", description.mConformance);
        json.pair("api_version", facts.mApiVersion);
        json.pair("pipeline_cache_uuid", description.mPipelineCacheUuid);
        json.pair("entry", Vulkan::entryName(caps.mEntry));
        json.pair("caps", Vulkan::describeCaps(caps));

        json.key("extensions").beginArray();
        for (const std::string& name : mDevice->enabledExtensions())
            json.value(name);
        json.endArray();

        json.key("instance_extensions").beginArray();
        for (const std::string& name : mInstance->enabledExtensions())
            json.value(name);
        json.endArray();

        const Vulkan::LayerReport& layers = mInstance->layers();
        const auto list = [&json](std::string_view key, const std::vector<std::string>& items) {
            json.key(key).beginArray();
            for (const std::string& item : items)
                json.value(Diagnostics::maskHome(item));
            json.endArray();
        };
        list("layers", layers.mEnabled);
        json.pair("validation", Settings::validationModesName(layers.mValidation));
        json.pair("diagnostics", mInstance->fullDiagnostics() ? "full" : "normal");
        json.pair("profile", Diagnostics::maskHome(Files::pathToUnicodeString(layers.mProfile)));
        list("layer_settings", layers.mSettings);
        list("layer_environment", layers.mEnvironment);

        json.key("heaps").beginArray();
        for (const Vulkan::MemoryHeapInfo& heap : description.mHeaps)
        {
            json.beginObject();
            json.key("size_mb").value(static_cast<double>(heap.mSize / (1024ull * 1024)));
            json.key("budget_mb").value(static_cast<double>(heap.mBudget / (1024ull * 1024)));
            json.key("usage_mb").value(static_cast<double>(heap.mUsage / (1024ull * 1024)));
            json.key("flags").value(static_cast<double>(heap.mFlags));
            json.endObject();
        }
        json.endArray();

        json.key("swapchain").beginObject();
        json.key("format").value(static_cast<double>(mSwapchain->format()));
        json.key("colour_space").value(static_cast<double>(mSwapchain->colourSpace()));
        json.key("present_mode").value(static_cast<double>(mSwapchain->presentMode()));
        json.key("images").value(static_cast<double>(mSwapchain->images()));
        json.key("width").value(static_cast<double>(mSwapchain->size().width));
        json.key("height").value(static_cast<double>(mSwapchain->size().height));
        json.endObject();

        // What the surface offers beside what the swapchain took.
        const VkPhysicalDevice physical = mDevice->physical();
        std::uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, mSurface->handle(), &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, mSurface->handle(), &count, formats.data());
        json.key("surface_formats").beginArray();
        for (const VkSurfaceFormatKHR& format : formats)
            json.beginArray()
                .integer(static_cast<std::int64_t>(format.format))
                .integer(static_cast<std::int64_t>(format.colorSpace))
                .endArray();
        json.endArray();
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, mSurface->handle(), &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, mSurface->handle(), &count, modes.data());
        json.key("present_modes").beginArray();
        for (const VkPresentModeKHR mode : modes)
            json.integer(static_cast<std::int64_t>(mode));
        json.endArray();

        std::vector<VkPhysicalDeviceToolProperties> tools;
        if (caps.mToolingInfo)
        {
            vkGetPhysicalDeviceToolProperties(physical, &count, nullptr);
            tools.resize(count);
            for (VkPhysicalDeviceToolProperties& tool : tools)
                tool.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TOOL_PROPERTIES;
            vkGetPhysicalDeviceToolProperties(physical, &count, tools.data());
        }
        json.key("tools").beginArray();
        for (const VkPhysicalDeviceToolProperties& tool : tools)
        {
            json.beginObject();
            json.pair("name", std::string_view(tool.name));
            json.pair("version", std::string_view(tool.version));
            json.key("purposes").integer(std::uint64_t{ tool.purposes });
            json.pair("layer", std::string_view(tool.layer));
            json.endObject();
        }
        json.endArray();
        json.endObject();
        facts.mDeviceJson = json.text();

        const std::uint32_t profileApi = std::min(api, mInstance->version());
        facts.mDeviceProfile = Vulkan::profileDocument(
            Vulkan::deviceCapabilities(physical, profileApi), description.mName, profileApi, Diagnostics::buildStamp());
    }

    std::unique_ptr<Renderer> Renderer::create(const RendererOptions& options)
    {
        try
        {
            return std::unique_ptr<Renderer>(new Renderer(options));
        }
        catch (const std::exception& error)
        {
            Diagnostics::runtime().mRendererReason = error.what();
            Log(Debug::Warning) << "Renderer " << Settings::rendererEntryName(options.mEntry)
                                << " unavailable: " << error.what();
        }
        return nullptr;
    }

    void Renderer::resize(std::uint32_t width, std::uint32_t height)
    {
        const std::lock_guard<std::mutex> lock(mWantedMutex);
        mWantedSize = VkExtent2D{ width, height };
        mResized = true;
    }

    void Renderer::setVSync(SDLUtil::VSyncMode mode)
    {
        const std::lock_guard<std::mutex> lock(mWantedMutex);
        const Vulkan::PresentMode wanted = presentMode(mode);
        mModeChanged = mModeChanged || wanted != mWantedMode;
        mWantedMode = wanted;
    }

    void Renderer::refreshSwapchain()
    {
        VkExtent2D size{};
        Vulkan::PresentMode mode = Vulkan::PresentMode::Fifo;
        bool resized = false;
        bool modeChanged = false;
        {
            const std::lock_guard<std::mutex> lock(mWantedMutex);
            size = mWantedSize;
            mode = mWantedMode;
            resized = std::exchange(mResized, false);
            modeChanged = std::exchange(mModeChanged, false);
        }

        if (mSwapchain->state() == Vulkan::SwapchainState::Lost)
            recoverSurface();
        else if (modeChanged)
            mSwapchain->setMode(mode, size);
        else if (resized && size.width > 0 && size.height > 0)
            mSwapchain->recreate(size);

        const std::lock_guard<std::mutex> lock(mWantedMutex);
        mPresentState.mWidth = mSwapchain->size().width;
        mPresentState.mHeight = mSwapchain->size().height;
        mPresentState.mImages = static_cast<std::uint32_t>(mSwapchain->images());
        mPresentState.mMode = mSwapchain->presentMode();
        mPresentState.mState = mSwapchain->state();
        mPresentState.mTimedStage = mSwapchain->timedStage();
    }

    void Renderer::recoverSurface()
    {
        if (mFailed.load(std::memory_order_relaxed))
            return;
        try
        {
            auto surface = std::make_unique<Surface>(*mInstance, mWindow);
            mSwapchain->rebind(surface->handle());
            // The former surface is freed after rebind.
            mSurface = std::move(surface);
            Log(Debug::Warning) << "The Vulkan surface was lost and rebuilt";
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "The Vulkan surface could not be rebuilt: " << error.what();
            mFailed.store(true, std::memory_order_relaxed);
        }
    }
}
