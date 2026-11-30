#ifndef OPENMW_MWRENDER_CLOCKWORK_DEVICE_RENDERER_H
#define OPENMW_MWRENDER_CLOCKWORK_DEVICE_RENDERER_H

#include "../scene/scenedevice.hpp"

#include <components/sdlutil/vsyncmode.hpp>
#include <components/settings/rendererentry.hpp>
#include <components/settings/renderers.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/images.hpp>
#include <components/vulkan/instance.hpp>
#include <components/vulkan/pipelinecache.hpp>
#include <components/vulkan/swapchain.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

struct SDL_Window;

namespace Diagnostics
{
    struct Runtime;
    struct TraceShot;
}

namespace osg
{
    class Image;
    class Texture;
}

namespace osgViewer
{
    class Viewer;
}

namespace Diagnostics
{
    class BlackBox;
}

namespace Resource
{
    class Profiler;
    class StatsHandler;
}

namespace Shader
{
    class ShaderManager;
}

namespace MWRender
{
    class GpuScene;
    class PostProcessor;
}

namespace MWRender::Clockwork
{
    class FrameDriver;
    class TerrainHorizon;
    struct CapturedFrame;
    struct FrameDumpRequest;

    struct RendererOptions
    {
        std::filesystem::path mCachePath;
        std::filesystem::path mStatusPath;
        Settings::RendererStatus mStatus;
        /// Null asks for a headless surface.
        SDL_Window* mWindow = nullptr;
        Settings::RendererEntry mEntry = Settings::RendererEntry::Vulkan14;
        SDLUtil::VSyncMode mVsync = SDLUtil::VSyncMode::Enabled;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        Settings::ValidationModes mValidation;
        std::filesystem::path mProfile;
        bool mFullDiagnostics = false;
    };

    /// Marks the start finished in renderer.status.
    struct StartMarker
    {
        std::filesystem::path mPath;
        Settings::RendererStatus mStatus;

        /// Writes success unless the surface refused the frame's present.
        void noteFrame(std::optional<VkResult> present);
    };

    /// The swapchain as the capture reports it.
    struct PresentState
    {
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::uint32_t mImages = 0;
        VkPresentModeKHR mMode = VK_PRESENT_MODE_FIFO_KHR;
        Vulkan::SwapchainState mState = Vulkan::SwapchainState::Ready;
        /// Device memory in use, from the allocator.
        std::uint64_t mDeviceBytes = 0;
        /// The display stage present timing reports, or empty.
        std::string_view mTimedStage;
    };

    /// Draws loading frames while uploads wait, at most limit.
    void drawLoadingFrames(osgViewer::Viewer& viewer, unsigned int limit, const std::function<unsigned int()>& pending,
        const std::function<void(unsigned int)>& frame);

    /// Draws a hidden frame of the updated scene.
    void drawProbeFrame(osgViewer::Viewer& viewer, const std::function<void()>& frame);

    /// The device one Vulkan entry runs on.
    class Renderer
    {
    public:
        /// @return Null when the entry cannot run.
        static std::unique_ptr<Renderer> create(const RendererOptions& options);

        ~Renderer();

        Renderer(const Renderer&) = delete;

        Renderer& operator=(const Renderer&) = delete;

        void stop(bool restore = true);

        void detachScene(bool restore = true);

        void noteFrame(std::optional<VkResult> present) { mStart.noteFrame(present); }

        Vulkan::Device& device() const { return *mDevice; }

        Vulkan::FrameRing& ring() const { return *mRing; }

        Vulkan::Swapchain& swapchain() const { return *mSwapchain; }

        Vulkan::Images& images() const { return *mImages; }

        const Vulkan::Layouts& layouts() const { return *mLayouts; }

        const Vulkan::PipelineCache& pipelineCache() const { return *mCache; }

        const Vulkan::Set1& imageSet() const { return *mSet; }

        /// What the scene device builds on.
        SceneDevice sceneDevice() const;

        /// @note The record thread drives the scene.
        void setScene(GpuScene* scene, Shader::ShaderManager* shaders);

        /// Draws the GUI before a scene is attached.
        void setGuiShaders(Shader::ShaderManager* shaders);

        /// @note The main thread writes this.
        void setSceneState(const SceneState& state);

        void setLocalShadows(SceneUtil::LocalShadowManager* shadows);

        void setActorCapsules(std::vector<SceneUtil::ActorCapsule> capsules);

        void setWorldShadows(SceneUtil::WorldShadowManager* shadows);

        void setFarShadows(SceneUtil::FarShadowMap* shadows);
        void setGiSun(SceneUtil::FarShadowMap* map);

        /// @note The main thread calls this.
        void setTerrainHorizon(TerrainHorizon* horizon);

        /// The chain the Vulkan frame runs.
        void setPostProcessor(PostProcessor* processor);

        /// The F3 and F4 displays, and the row they read.
        void setStats(const Resource::Profiler* profiler, const Resource::StatsHandler* resources,
            const Diagnostics::BlackBox* blackBox);

        /// Culls the scene and records one frame.
        /// @return False once the surface cannot be rebuilt.
        bool frame(osgViewer::Viewer& viewer, FrameKind kind = FrameKind::Game);

        /// Holds input back while the GPU limits the frame rate.
        void pace();

        /// @note The main thread calls this.
        void expectCellLoad(bool expected);

        /// @note The main thread reads this.
        PresentState presentState() const;

        /// The next game frame queues pipelines instead.
        void discoverNext();

        /// The next game frame discovers and only queues views.
        void probeNext();

        /// The next game frame builds its missing pipelines.
        void buildNext();

        /// Lets the main thread change what records read.
        void quiesce();
        void checkPreparation();
        std::vector<PassProfile> materialProfiles() const;
        /// The slot surface the settings ask for.
        bool slotSurface() const;
        bool retryShadows();
        unsigned int farShadowCycle() const;
        /// Quiesce before replacing the prepared effects.
        void preparePost();
        void enablePost();
        std::optional<PostWish> postWish() const;
        bool takePostChange();
        void completeMaterials();
        bool compilingPost() const;
        bool preparingPost() const;
        bool preparingViews() const;

        /// Writes the pipeline cache without waiting.
        void savePipelineCache();

        /// Queues capture of the current frame.
        bool screenshot(osg::Image& image, osgViewer::Viewer& viewer, osg::Image* withGui = nullptr);

        /// The next frame keeps the last one in the texture.
        void freezeView(const osg::Texture* texture);

        /// Copies only the named frame, before or after its GUI draw.
        bool copyFrameToTexture(const osg::Texture* texture, unsigned int frame, bool afterGui);

        /// Writes presented frames into a directory.
        void dumpFrames(const FrameDumpRequest& request);

        /// A frame dump still takes frames.
        bool dumping() const;

        /// Hands trace video readbacks over; null stops them.
        void setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink);

        /// @note The main thread reads these.
        std::span<const std::string> viewNames() const;

        /// The next frame copies its readbacks for a capture.
        void requestCapture(bool gui);

        /// The captured frame, once the ring returned it.
        bool takeCapture(CapturedFrame& captured);

        ShadowState takeShadowState();

        std::vector<TargetCapture> takeTargets();

        /// The device block the capture writes.
        void describe(Diagnostics::Runtime& facts) const;

        /// @note The next frame takes the size.
        void resize(std::uint32_t width, std::uint32_t height);

        void setVSync(SDLUtil::VSyncMode mode);

        /// The output's refresh rate in Hz, 0 when unknown.
        void setRefreshRate(int hertz) { mRefreshRate.store(hertz, std::memory_order_relaxed); }

        int refreshRate() const { return mRefreshRate.load(std::memory_order_relaxed); }

        /// @note The recording thread calls this.
        void refreshSwapchain();

    private:
        /// Outlives everything the device built on it.
        class Surface
        {
        public:
            Surface(const Vulkan::Instance& instance, SDL_Window* window);

            ~Surface();

            Surface(const Surface&) = delete;

            Surface& operator=(const Surface&) = delete;

            VkSurfaceKHR handle() const { return mSurface; }

        private:
            const Vulkan::Instance& mInstance;
            VkSurfaceKHR mSurface = VK_NULL_HANDLE;
        };

        explicit Renderer(const RendererOptions& options);

        /// Rebuilds the surface and swapchain after a loss.
        void recoverSurface();

        std::filesystem::path mCachePath;
        StartMarker mStart;
        SDL_Window* mWindow = nullptr;
        Settings::RendererEntry mEntry = Settings::RendererEntry::Vulkan14;
        std::unique_ptr<Vulkan::Instance> mInstance;
        std::unique_ptr<Surface> mSurface;
        std::unique_ptr<Vulkan::Device> mDevice;
        std::unique_ptr<Vulkan::FrameRing> mRing;
        std::unique_ptr<Vulkan::PipelineCache> mCache;
        std::unique_ptr<Vulkan::Layouts> mLayouts;
        std::unique_ptr<Vulkan::Set1> mSet;
        std::unique_ptr<Vulkan::Images> mImages;
        std::unique_ptr<Vulkan::Swapchain> mSwapchain;
        std::unique_ptr<FrameDriver> mDriver;

        mutable std::mutex mWantedMutex;
        VkExtent2D mWantedSize{};
        Vulkan::PresentMode mWantedMode = Vulkan::PresentMode::Fifo;
        PresentState mPresentState;
        bool mResized = false;
        bool mModeChanged = false;
        std::atomic<bool> mFailed{ false };
        std::atomic<int> mRefreshRate{ 0 };
    };
}

#endif
