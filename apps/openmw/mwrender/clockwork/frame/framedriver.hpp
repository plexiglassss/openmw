#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_FRAMEDRIVER_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_FRAMEDRIVER_H

#include "blitpass.hpp"
#include "debugpass.hpp"
#include "guipass.hpp"
#include "pipelinetable.hpp"
#include "postchain.hpp"
#include "statspass.hpp"
#include "viewtargets.hpp"

#include "../../gpuscene.hpp"
#include "../scene/scenedevice.hpp"
#include <future>

#include <components/vulkan/bindings.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/images.hpp>

#include <osg/Camera>
#include <osg/Matrixd>
#include <osg/Texture>
#include <osg/Timer>
#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace osg
{
    class Image;
    class State;
}

namespace Diagnostics
{
    struct TraceShot;
}

namespace osgUtil
{
    class RenderStage;
    class SceneView;
}

namespace osgViewer
{
    class Viewer;
}

namespace Shader
{
    class ShaderManager;
}

namespace Settings
{
    struct ClassicGroups;
    struct EffectiveShading;
}

namespace MWRender
{
    class GpuScene;
    class PostProcessor;
}

namespace MWRender::Clockwork
{
    class FrameDump;
    class Renderer;
    class TerrainHorizon;

    VkFormat sceneColourFormat(const Settings::ClassicGroups& classic);

    /// Source and result use transfer-source layout.
    void reduceColour(Vulkan::Device& device, VkCommandBuffer commands, const Vulkan::ImageHandle& image,
        Vulkan::ImageHandle& reduced, VkExtent2D size, std::string_view name);

    /// A target an RTT camera asked for.
    struct AttachmentDesc
    {
        osg::Camera::BufferComponent mPoint = osg::Camera::COLOR_BUFFER;
        unsigned mFormat = 0;
        int mWidth = 0;
        int mHeight = 0;
        int mSamples = 0;
        /// The texture a view target stands for.
        osg::ref_ptr<const osg::Texture> mTexture;
        /// An attached image awaiting the pixels.
        osg::ref_ptr<osg::Image> mImage;
    };

    /// One tile of the far sun map.
    struct FarTile
    {
        int mTile = 0;
        unsigned int mCycle = 0;
        /// The whole map's box.
        osg::Matrixd mProjection;
    };

    /// The outgoing map fades before its replacement finishes.
    float farShadowFade(float weight, double elapsed, int tile);

    /// One render stage the cull left.
    struct ViewDesc
    {
        std::string mName;
        osg::Matrixd mView;
        osg::Matrixd mProjection;
        osg::Matrixf mDepthSpace;
        osg::Vec4f mClearColour;
        std::vector<AttachmentDesc> mAttachments;
        osg::ref_ptr<const osg::Camera> mCamera;
        /// The cull's clip plane, in view space.
        osg::Vec4f mClipPlane;
        /// The camera's uniforms, for an on-demand view.
        std::vector<ViewUniform> mUniforms;
        /// The sun cascade this view casts.
        std::optional<unsigned> mShadowMap;
        /// The cascade's box before any warp: it picks the cascade.
        std::optional<osg::Matrixd> mValidProjection;
        /// World objects in the cascade only block its casters.
        bool mSunBlockers = false;
        /// The atlas slot this view casts.
        std::optional<unsigned> mShadowSlot;
        unsigned mShadowPass = 0;
        /// The world camera this view casts through.
        std::optional<unsigned> mWorldFace;
        /// The atlas layer this view writes.
        unsigned mWorldLayer = 0;
        /// It writes the fine atlas.
        bool mWorldFine = false;
        /// What it does with its static depth cache layer.
        SceneUtil::FaceCache mWorldCacheOp = SceneUtil::FaceCache::None;
        int mWorldCache = -1;
        /// The far sun map tile this view casts.
        std::optional<FarTile> mFar;
        /// The GI sun map tile this view casts.
        std::optional<FarTile> mGiSun;
        int mShadowRows = 0;
        int mX = 0;
        int mY = 0;
        int mWidth = 0;
        int mHeight = 0;
        unsigned mClearMask = 0;
        bool mPrecipitation = false;
        bool mProjectionCorrected = false;
        /// True for the water's reflection camera.
        bool mReflection = false;
        /// The camera forces clockwise winding.
        bool mMirrored = false;
        /// Drawn on request into its texture.
        bool mOnDemand = false;
        /// Copies textures into its target.
        bool mBlit = false;
        std::vector<BlitDesc> mBlits;
        /// The camera a deferred draw culls again.
        osg::ref_ptr<osg::Camera> mRequest;
        /// Its subgraph; a dead RTT node strips the camera's.
        std::vector<osg::ref_ptr<osg::Node>> mRequestScene;
        /// Earlier deferrals of its camera.
        unsigned int mDeferrals = 0;
    };

    struct FrameCopy
    {
        osg::ref_ptr<const osg::Texture> mTexture;
        unsigned int mFrame = 0;
        bool mAfterGui = false;
    };

    struct FramePacket
    {
        FramePacket() = default;
        explicit FramePacket(const Settings::ClassicGroups& classic);

        bool depthPrepass(bool enabled, bool seeded, const Settings::EffectiveShading& shading) const;

        SceneState mScene;
        Footprints mFootprints;
        std::vector<SurfaceCover> mSurfaceCovers;
        FrameKind mKind = FrameKind::Game;
        // A first-use material is prepared before this exact frame is presented.
        bool mPrepareMaterials = false;
        const GpuScene* mMaterialScene = nullptr;
        std::uint64_t mMaterialRevision = 0;
        /// A probe queues its on-demand views' pipelines only.
        bool mProbe = false;
        std::vector<ViewDesc> mViews;
        std::size_t mMainView = 0;
        std::optional<std::size_t> mPrecipitationView;
        std::optional<std::size_t> mReflectionView;
        /// Present while shader water keeps a ripple map.
        std::optional<RippleStep> mRipples;
        /// One entry per cascade, in cascade order.
        std::array<std::optional<std::size_t>, Vulkan::Bindings::sShadowCascades> mShadowViews;
        /// The slot views, in cull order.
        std::vector<std::size_t> mSlotViews;
        /// The world face views, in cull order.
        std::vector<std::size_t> mWorldViews;
        /// Present when the far sun map redraws.
        std::optional<std::size_t> mFarView;
        /// Present when the GI sun map redraws.
        std::optional<std::size_t> mGiSunView;
        /// Receivers read the far map this frame.
        bool mFarActive = false;
        LocalShadowState mLocal;
        /// Actor capsules, nearest first.
        std::vector<SceneUtil::ActorCapsule> mCapsules;
        WorldCapture mWorld;
        HorizonFrame mHorizon;
        GuiFrame mGui;
        DebugFrame mDebug;
        StatsFrame mStats;
        PostFrame mPost;
        unsigned mFrame = 0;
        double mSimulationTime = 0;
        /// When the cull finished, on the viewer's clock.
        osg::Timer_t mCullEnd = 0;
        /// Main thread seconds from input to packet, without waits.
        double mMainSpan = 0;
        /// Seconds the main thread spent in the cull.
        double mCullSpan = 0;
        VkFormat mColourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        bool mClassicOcclusion = false;
        /// OcclusionBusy bits the main thread saw.
        std::uint8_t mOcclusionBusy = 0;
        float mGamma = 1;
        float mContrast = 1;
        bool mVolumetricFog = false;
        float mFogGlowRadius = 0;
        float mFirstPersonGlow = 0;
        bool mMeshlessLightShadows = true;
        std::string mFogQuality = "medium";
        /// Shadow values the main thread may change.
        bool mShadows = false;
        float mShadowDistance = 0;
        float mShadowFadeStart = 0;
        /// Read once per frame, so records follow the main thread.
        bool mSlotSurface = false;
        int mWorldLayers = 0;
        /// Room maps hold every cube the atlas may grow to.
        int mWorldLayerCap = 0;
        int mWorldFineLayers = 0;
        int mWorldCacheLayers = 0;
        bool mReadback = false;
        GpuScene* mParticleScene = nullptr;
        std::shared_ptr<GpuScene::ParticleReadback> mParticleReadback;
        std::shared_ptr<std::promise<void>> mParticleDone;
        /// Takes the last presented frame, for a loading screen.
        osg::ref_ptr<const osg::Texture> mFreeze;
        std::optional<FrameCopy> mFrameCopy;
        /// A capture takes this frame with the GUI.
        bool mReadGui = false;
        /// The capture reads this frame's tables and maps.
        bool mCapture = false;
    };

    /// The last presented frame, read back.
    struct LastFrame
    {
        std::vector<std::byte> mBytes;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        VkFormat mFormat = VK_FORMAT_UNDEFINED;
    };

    /// Converts a read-back frame to bottom-up RGB.
    void toImage(const LastFrame& last, osg::Image& image);

    /// A captured frame the ring handed back.
    struct CapturedFrame
    {
        LastFrame mImage;
        LastFrame mGui;
        bool mFresh = false;
        bool mFreshGui = false;
    };

    /// Keeps the deferred views' group under the scene root alone.
    void attachRequests(osg::Group& requests, osg::Group& root);

    /// A deferred camera and the subgraph it culls.
    struct ViewRequest
    {
        osg::ref_ptr<osg::Camera> mCamera;
        std::vector<osg::ref_ptr<osg::Node>> mScene;
        unsigned int mDeferrals = 0;
    };

    /// Deferred cameras that the next culls take again.
    class ViewRequests
    {
    public:
        ViewRequests();

        /// The group the cull descends into.
        osg::Group& group() const { return *mGroup; }

        void add(ViewRequest request);
        bool pending() const { return !mWaiting.empty(); }

        /// Gives cameras their subgraphs back after an RTT node dies.
        void restore();

        /// Drops a culled camera; returns its deferrals.
        std::optional<unsigned int> take(const osg::Camera* camera);

    private:
        osg::ref_ptr<osg::Group> mGroup;
        std::vector<ViewRequest> mWaiting;
    };

    ViewDesc describeView(osgUtil::RenderStage& stage, const osg::Matrixd& projection, const osg::Camera* mainCamera);

    /// The main pass's attachments above one sample.
    struct MainSamples
    {
        const Vulkan::ImageHandle* mColour = nullptr;
        const Vulkan::ImageHandle* mDepth = nullptr;
        /// Present while post reads normals.
        const Vulkan::ImageHandle* mNormals = nullptr;
        /// A single-sample depth reader follows.
        bool mResolveDepth = false;
        /// No later pass draws into the colours.
        bool mResolveColours = true;
        /// The sun measurement samples the depth after the pass.
        bool mStoreDepth = true;
    };

    /// @param opaqueColour Copied when an after-resolve bucket reads it.
    /// @param normals The second attachment, when post reads it.
    /// @param samples Drawn into and resolved into the others.
    /// @param ring Times the halves and resolves when set.
    /// @param readsOpaqueDepth Something samples the opaque depth this frame.
    void drawMainPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& depth, const Vulkan::ImageHandle& opaqueDepth,
        VkExtent2D size, VkClearColorValue clear, DrawPass pass, bool opaqueDepthReady, bool depthReady,
        const Vulkan::ImageHandle* opaqueColour = nullptr, const Vulkan::ImageHandle* normals = nullptr,
        const MainSamples* samples = nullptr, Vulkan::FrameRing* ring = nullptr, bool readsOpaqueDepth = true);

    /// Lays the main view's opaque depth down.
    /// @param clear Starts the depth afresh.
    /// The device stores the slot surface at the scene's samples.
    bool slotSurfaceWanted(const Vulkan::VulkanCaps& caps);

    /// @param slots The slot surface, cleared with the depth.
    /// @param idle Masks the slot surface: no live slots.
    /// @param counted Counts the draws, not the clear, under this name.
    bool drawPrepass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& depth, VkExtent2D size, DrawPass pass, bool clear,
        const Vulkan::ImageHandle* colour = nullptr, VkQueryPool query = VK_NULL_HANDLE, std::uint32_t index = 0,
        const Vulkan::ImageHandle* slots = nullptr, bool idle = false, Vulkan::FrameRing* ring = nullptr,
        std::string_view counted = {});

    /// @param samples The main pass's, resolved at the end.
    void drawFirstPerson(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& depth, VkExtent2D size, DrawPass pass,
        const Vulkan::ImageHandle* normals = nullptr, const MainSamples* samples = nullptr, bool postDepth = false);

    /// Adds alpha-clipped blended depth to the opaque depth.
    void drawPostDepth(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& opaqueDepth, DrawPass pass);

    /// Clears the target and draws the distortion bin into it.
    void drawDistortion(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& target, DrawPass pass);

    /// The depth attachment a view pass clears and keeps.
    VkRenderingAttachmentInfo viewDepthAttachment(const Vulkan::ImageHandle& depth);

    /// The reflection's texels: its texture's, at most the main view's.
    VkExtent2D reflectionExtent(VkExtent2D texture, VkExtent2D main);

    /// A view's uniforms with screenRes set to its rendered extent.
    std::vector<ViewUniform> fitScreenRes(std::span<const ViewUniform> uniforms, VkExtent2D extent);

    bool prepareView(GpuScene& scene, DrawPass pass);

    /// @return Whether the scene drew the on-demand view.
    bool drawViewPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const ViewTarget& target, DrawPass pass, VkClearColorValue clear, bool* complete = nullptr);

    /// @param area Null clears and draws the whole target.
    /// @return Whether the scene drew the pass's view.
    bool drawDepthPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& depth, DrawPass pass, bool ready, float clear, const VkRect2D* area = nullptr);

    /// Draws the nearest surfaces behind the casters into blockers.
    bool drawBlockerPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& casters, const Vulkan::ImageHandle& blockers, DrawPass pass);

    /// Receiver matrices for one cascade.
    ShadowCascade shadowSpace(const ViewDesc& main, const ViewDesc& cascade);

    /// Keeps a blocker map while used; true when ready.
    bool fitBlockerMap(const Vulkan::Device& device, VkCommandBuffer commands, const Vulkan::ImageHandle& cascade,
        Vulkan::ImageHandle& blockers, bool used);

    /// Opens the caster layer for reading.
    void peelBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, const Vulkan::ImageHandle& atlas);

    /// Why a frame's Hi-Z costs are not sampled.
    enum OcclusionBusy : std::uint8_t
    {
        OcclusionBuild = 1,
        OcclusionPost = 2,
        OcclusionRequests = 4,
        OcclusionViews = 8,
    };

    /// One sampled frame's mode-dependent GPU work.
    struct OcclusionSample
    {
        bool mSeeded = false;
        /// The frame would keep its prepass without Hi-Z.
        bool mKeepsPrepass = false;
        /// Seconds of pyramid and resolve, prepasses, opaque.
        double mPyramid = 0;
        double mPrepass = 0;
        double mOpaque = 0;
        /// Prepass vertex and fragment invocations, samples passed.
        double mPrepassVertices = 0;
        double mPrepassFragments = 0;
        double mPrepassSamples = 0;
        /// Opaque vertex and fragment invocations, samples passed.
        double mVertices = 0;
        double mFragments = 0;
        double mSamples = 0;
        /// Main view samples, width by height by count.
        double mScreen = 0;
        /// Main view instances Hi-Z hid and drew.
        double mHidden = 0;
        double mDrawn = 0;
        /// Seconds of sun shadow maps.
        double mShadow = 0;
        /// Sun casters Hi-Z tested and hid.
        double mCasters = 0;
        double mCastersHidden = 0;
    };

    /// What only a Hi-Z frame measures.
    struct OcclusionTerms
    {
        double mPyramid = 0;
        /// Prepass seconds per vertex invocation.
        double mVertex = 0;
        /// Share of main view instances Hi-Z hid.
        double mHidden = 0;
        /// Share of tested sun casters Hi-Z hid.
        double mCasters = 0;
    };

    /// Measured cost of a sample's mode, other mode predicted.
    struct OcclusionCosts
    {
        double mOn = 0;
        double mOff = 0;
    };

    /// Chooses Hi-Z from query counts, predicting the other mode.
    class OcclusionPolicy
    {
    public:
        /// Counted frames: every early stride in trials, else stride.
        static constexpr unsigned sEarly = 4;
        static constexpr unsigned sStride = 16;
        /// Frames before a view's first decision.
        static constexpr unsigned sWarm = 32;
        /// A fresh view's frames that trial at the low margin.
        static constexpr unsigned sFresh = 256;
        /// Frames a trial waits for settled samples.
        static constexpr unsigned sTrial = 64;
        /// Frames between Hi-Z probes after a fresh view.
        static constexpr unsigned sProbeGap = 1024;
        static constexpr unsigned sVotes = 2;
        /// Largest spread of a settled mode's samples.
        static constexpr double sSettle = 0.15;
        /// Predicted wins a fresh view and a moving view need.
        static constexpr double sMargin = 0.08;
        static constexpr double sError = 0.25;
        /// Cost or vertex drift that reopens a held choice.
        static constexpr double sDrift = 0.25;
        static constexpr double sFloor = 0.00005;

        enum class Event
        {
            None,
            Switched,
            Confirmed,
            Reverted,
            Reopened,
        };

        static OcclusionTerms terms(const OcclusionSample& sample);
        static OcclusionCosts costs(const OcclusionSample& sample, const OcclusionTerms& terms);

        /// Without statistics Hi-Z stays off.
        void setSupported(bool supported);
        bool enabled() const { return mEnabled; }
        unsigned epoch() const { return mEpoch; }
        unsigned frames() const { return mFrames; }
        /// Switches, reverts and Hi-Z probes since the last restart.
        unsigned trials() const { return mTrials; }
        unsigned reverts() const { return mReverts; }
        unsigned probes() const { return mProbes; }
        /// A measured trial settled the mode until costs drift.
        bool held() const { return mHeld; }
        /// The frame next() chose records counters.
        bool counting() const { return mCounting; }
        /// Costs the last decision used.
        const OcclusionCosts& last() const { return mLast; }
        /// The model's costs for the last sample.
        const OcclusionCosts& model() const { return mModel; }
        const OcclusionTerms& known() const { return mTerms; }
        /// Median of a mode's last measured costs.
        double measured(bool enabled) const { return mMeasured[enabled].median(); }

        /// The next frame's mode; stale terms may probe Hi-Z.
        bool next();
        /// Starts a fresh view, keeping the mode and terms.
        void reset();
        /// Starts over with Hi-Z on.
        void restart();
        Event observe(unsigned epoch, const OcclusionSample& sample);

    private:
        /// A mode's last measured costs.
        struct Measured
        {
            std::array<double, 3> mValues{};
            unsigned mCount = 0;

            void add(double value);
            double median() const;
            bool settled() const;
        };

        void revert();

        OcclusionTerms mTerms;
        OcclusionCosts mLast;
        OcclusionCosts mModel;
        std::array<Measured, 2> mMeasured;
        /// Measured over modelled cost, per mode.
        std::array<double, 2> mScale{ 1, 1 };
        /// The trial mode's estimate; the left mode's cost and vertices.
        double mExpected = 0;
        double mBefore = 0;
        double mBeforeVertices = 0;
        /// The held mode's cost and vertices when the hold began.
        double mHeldCost = 0;
        double mHeldVertices = 0;
        bool mSupported = true;
        bool mEnabled = true;
        bool mCounting = false;
        bool mKnown = false;
        /// Terms come from another view.
        bool mStale = false;
        /// A switch waits for the chosen mode's measurements.
        bool mTrial = false;
        bool mHeld = false;
        unsigned mTrialFrame = 0;
        unsigned mProbeFrame = sWarm;
        unsigned mEpoch = 1;
        unsigned mFrames = 0;
        unsigned mVotes = 0;
        unsigned mTrials = 0;
        unsigned mReverts = 0;
        unsigned mProbes = 0;
    };

    /// Field groups document thread ownership and lifecycle.
    // NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
    class FrameDriver
    {
        friend struct FrameDriverTestAccess;

    public:
        explicit FrameDriver(Renderer& renderer);

        ~FrameDriver();

        FrameDriver(const FrameDriver&) = delete;

        FrameDriver& operator=(const FrameDriver&) = delete;

        void stop(bool restore = true);

        /// Waits until every queued packet has recorded.
        void quiesce();

        void checkPreparation();
        std::vector<PassProfile> materialProfiles() const;
        void readParticles(GpuScene& scene, std::shared_ptr<GpuScene::ParticleReadback> request);

        void detachScene(bool restore = true);

        /// @note The main thread calls this.
        void frame(osgViewer::Viewer& viewer, FrameKind kind = FrameKind::Game);

        /// Main thread, before input: waits while the GPU limits.
        void pace();

        /// Main thread: a cell load is predicted soon.
        void expectCellLoad(bool expected) { mLoadNear.store(expected, std::memory_order_relaxed); }

        /// The next game frame queues pipelines instead.
        void discoverNext() { mDiscoverNext = true; }


        /// The next game frame discovers and only queues views.
        void probeNext()
        {
            mDiscoverNext = true;
            mProbeNext = true;
        }

        /// The next game frame builds its missing pipelines.
        void buildNext() { mBuildNext = true; }

        /// Queues capture of the current frame.
        bool lastFrame(osg::Image& image, osgViewer::Viewer& viewer, osg::Image* withGui = nullptr);

        /// The next frame copies its readbacks for a capture.
        void requestCapture(bool gui);

        /// The captured frame, once the ring returned it.
        bool takeCapture(CapturedFrame& captured);

        /// The next frame copies the last one into the texture.
        void freeze(const osg::Texture* texture) { mFreeze = texture; }

        bool copyFrameToTexture(const osg::Texture* texture, unsigned int frame, bool afterGui);

        /// The main thread arms the frame dump.
        void setDump(std::unique_ptr<FrameDump> dump);

        /// The armed dump still takes frames.
        bool dumping() const;

        /// Main thread only; a null sink stops the readbacks.
        void setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink);

        /// The cascades the captured frame drew, moved out.
        ShadowState takeShadowState();

        /// The targets the captured frame registered, moved out.
        std::vector<TargetCapture> takeTargets();

        /// @note The main thread reads these.
        std::span<const std::string> viewNames() const { return mViewNames; }

        /// @note The main thread writes this.
        void setSceneState(const SceneState& state) { mSceneState = state; }

        /// @note The cull thread reads the manager.
        void setLocalShadows(SceneUtil::LocalShadowManager* shadows) { mLocalShadows = shadows; }
        /// @note The main thread writes these.
        void setActorCapsules(std::vector<SceneUtil::ActorCapsule> capsules) { mCapsules = std::move(capsules); }
        void setWorldShadows(SceneUtil::WorldShadowManager* shadows) { mWorldShadows = shadows; }
        void setFarShadows(SceneUtil::FarShadowMap* shadows) { mFarShadows = shadows; }
        void setGiSun(SceneUtil::FarShadowMap* map) { mGiSunMap = map; }
        unsigned int farShadowCycle() const { return mFarCompleted.load(std::memory_order_relaxed); }
        bool retryShadows();
        void setTerrainHorizon(TerrainHorizon* horizon) { mHorizon = horizon; }

        /// F3, F4 and their black box row; main thread only.
        void setStats(const Resource::Profiler* profiler, const Resource::StatsHandler* resources,
            const Diagnostics::BlackBox* blackBox)
        {
            mProfiler = profiler;
            mResources = resources;
            mStatsOverlay.setBlackBox(blackBox);
        }

        /// @note The record thread drives the scene.
        void setScene(GpuScene* scene, Shader::ShaderManager* shaders)
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mMaterialScene = nullptr;
            mMaterialRevision = 0;
            mShaders.store(shaders, std::memory_order_relaxed);
            mScene.store(scene, std::memory_order_relaxed);
        }

        /// Draws the GUI before a scene is attached.
        void setGuiShaders(Shader::ShaderManager* shaders) { mGuiShaders.store(shaders, std::memory_order_relaxed); }

        /// @note The main thread reads its techniques.
        void setPostProcessor(PostProcessor* processor) { mPostProcessor = processor; }

        /// The main thread checks pending post preparation.
        /// Quiesce before replacing the prepared effects.
        void preparePost();
        /// Prepares post processing turned on in play.
        void enablePost();
        /// What the latest chain reads; empty while it compiles.
        std::optional<PostWish> postWish() const;
        /// True once per change of the post wish.
        bool takePostChange();
        void completeMaterials();
        bool compilingPost() const;
        bool preparingPost() const;
        bool preparingViews();

    private:
        struct Slot : Vulkan::BufferHandle
        {
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            VkFormat mFormat = VK_FORMAT_UNDEFINED;
            unsigned int mFrame = 0;
            /// Seconds on the monotonic clock.
            double mStamp = 0;
            bool mReady = false;
        };

        void cull(osgViewer::Viewer& viewer);

        void addView(osgUtil::RenderStage& stage, const osg::Matrixd& projection, const osg::Camera* mainCamera,
            FramePacket& packet);

        void run();

        void record(const FramePacket& packet);

        /// True when it rebuilt the targets.
        bool resizeTargets(std::uint32_t width, std::uint32_t height, VkFormat format);

        void buildPresent();

        void drawSky(const FramePacket& packet);

        /// Draws the reflection a water bucket samples.
        void drawReflection(const FramePacket& packet, VkExtent2D size);

        /// Draws the views the cull requested into their textures.
        void drawOnDemand(const FramePacket& packet);

        /// Draws the quad cameras' textures into their targets.
        void drawBlits(const FramePacket& packet);

        /// Copies the last presented image into the packet's texture.
        void freezeView(const FramePacket& packet, bool rebuilt);
        void copyPresentedFrame(const FramePacket& packet, std::uint32_t image, VkExtent2D size);

        bool drawPrecipitation(const FramePacket& packet);

        void drawShadows(const FramePacket& packet);

        /// @return The far map receivers read, or none.
        VkImageView prepareFarShadow(const FramePacket& packet);

        void drawFarShadow(const FramePacket& packet);

        /// @return The whole GI sun map, or none.
        VkImageView prepareGiSun(const FramePacket& packet);

        void drawGiSun(const FramePacket& packet);

        void drawSlots(const FramePacket& packet);

        void publishSlots(const FramePacket& packet, ShadowState& state, bool wanted);

        void drawScene(const FramePacket& packet, VkExtent2D size);

        /// The main view's passes this frame, for early pipelines.
        PassProfile passProfile(const FramePacket& packet, const GpuScene& scene) const;

        /// The normals attachment, when the frame's chain reads it.
        const Vulkan::ImageHandle* sceneNormals(const FramePacket& packet, VkExtent2D size);

        /// The attachment the main view draws its depth into.
        const Vulkan::ImageHandle& drawnDepth() const
        {
            return mDepthSamples.mImage != VK_NULL_HANDLE ? mDepthSamples : mDepth;
        }

        /// The distortion target, made on first use.
        const Vulkan::ImageHandle& sceneDistortion(VkExtent2D size);

        /// Queues the next chain's scene pipelines; reports when all exist.
        void warmNextChain(const FramePacket& packet, DrawPass pass, GpuScene& scene, VkExtent2D size);

        /// Draws debug geometry over the main pass.
        void drawDebug(const FramePacket& packet, VkExtent2D size);

        /// Seeds, resolves, then finishes the depth.
        void prepassDepth(const FramePacket& packet, VkExtent2D size, bool rest);

        /// Lights the main view's fog from the cascades.
        void volumetricFog(const FramePacket& packet);

        /// How much of the sun the scene depth leaves visible.
        void measureSun(const FramePacket& packet);

        bool resizePrecipitation(const ViewDesc& view);

        bool resizeShadow(const ViewDesc& view, std::size_t cascade);
        /// Sizes every cascade and names their depth.
        SunCascadeState resizeShadowMaps(const FramePacket& packet);

        bool resizeSlotAtlas(const FramePacket& packet);
        bool resizeWorldAtlas(const FramePacket& packet);
        /// One layered depth atlas; off keeps it.
        bool resizeCubes(Vulkan::ImageHandle& atlas, std::vector<VkImageView>& views,
            std::vector<WorldFaceWrite>& writes, int size, int layers, std::string_view name);
        void drawWorldFaces(const FramePacket& packet);
        /// Room maps of the cubes the faces just drew.
        void measureWorldRooms(const FramePacket& packet);
        /// Bounce and occlusion from the prepass, after room maps.
        bool gatherLight(const FramePacket& packet);
        /// Broad sources' world shadows, filtered once per pixel.
        void softenWorldShadows(const FramePacket& packet);
        /// Live actor slots per pixel, after the atlas.
        void shadeSlots(const FramePacket& packet);
        void createSlotSurface(std::uint32_t width, std::uint32_t height);
        /// Follows the shadow settings between resizes.
        void syncSlotSurface(bool wanted);
        void resizeWorldCache(const FramePacket& packet);

        void setDepthInputs(DrawPass& pass, const FramePacket& packet) const;

        void setShadowInputs(DrawPass& pass, const FramePacket& packet) const;

        void publishShadows(const FramePacket& packet, const DrawPass& pass);

        void readShadows();

        /// Reads a finished captured frame's copies.
        void readCapture(std::size_t index);

        /// Copies the registered targets on a captured frame.
        void copyTargets(std::size_t index, const FramePacket& packet);
        void readTargets();

        /// @param shown The post chain's result, or null.
        /// @return The frame history holds this frame.
        bool blit(const FramePacket& packet, std::uint32_t image, VkExtent2D size, std::size_t index,
            const Vulkan::ImageHandle* shown, bool bounceReady);

        /// Draws the GUI over the presented image.
        void drawGui(const FramePacket& packet, std::uint32_t image, VkExtent2D size, bool multisample);

        void resolveGui(std::uint32_t image, VkExtent2D size, std::size_t index);

        void resizeGui(VkExtent2D size);

        /// Copies the transfer-source presented image small, for crashes.
        void keepGoodFrame(VkImage present, VkExtent2D size);

        /// Lays out F3 and F4 into the packet.
        void collectStats(osgViewer::Viewer& viewer, FramePacket& packet, osg::Timer_t cullBegin, osg::Timer_t cullEnd);

        /// @note The record thread hands spans to the main thread.
        void pushSpan(Resource::StatsSeries series, unsigned frame, double begin, double end);

        /// Set 2 takes the colour and gamma.
        void bindPresent(std::size_t index, const VkDescriptorImageInfo& image);

        void readSlot(Slot& slot, LastFrame& last, bool& fresh);

        /// Hands a completed slot to the dump.
        void dumpSlot(const Slot& slot);

        struct Video;

        /// Hands finished video readbacks over, then picks this frame.
        void takeVideo(std::size_t index);

        /// Blits the shown image small on a video frame.
        void recordVideo(VkImage present, VkExtent2D size, std::size_t index);

        /// A video frame on a depth format that blits.
        bool videoDepth() const;

        /// Blits the resolved depth small on a video frame.
        void recordVideoDepth(const FramePacket& packet, std::size_t index);

        void resizeHistory(VkExtent2D size);

        /// @param texelBytes Bytes per texel, four by default.
        void resizeSlot(
            Slot& slot, std::uint32_t width, std::uint32_t height, std::size_t index, std::uint32_t texelBytes = 4);

        /// Feeds the timestamped frame and its counters.
        void observeOcclusion(GpuScene& scene);
        void logOcclusion(std::string_view what);
        void takeTimestamps(std::span<const Vulkan::TimestampPair> pairs);
        void takeCounters(std::span<const Vulkan::ScopeCounters> counters);

        /// The black box slot of a measure named at runtime.
        std::size_t scopeSlot(std::string_view name, Diagnostics::ScopeThread thread, Diagnostics::ScopeKind kind);

        /// Holds the record thread until the display took the frame.
        void waitForDisplay(const FramePacket& packet);

        /// Times GPU-bound input; false while the CPU or display limits.
        bool startLate(bool vsync);

        /// @note The record thread calls this.
        void dropFrame(const FramePacket& packet);

        Renderer& mRenderer;
        SceneState mSceneState;
        std::atomic<GpuScene*> mScene{ nullptr };
        std::atomic<Shader::ShaderManager*> mShaders{ nullptr };
        std::atomic<Shader::ShaderManager*> mGuiShaders{ nullptr };
        std::optional<unsigned> mLastQueuedFrame;
        std::unique_ptr<GuiPass> mGui;
        std::unique_ptr<DebugPass> mDebug;
        std::unique_ptr<StatsPass> mStats;
        std::unique_ptr<PostLayouts> mPostLayouts;
        /// @note The main thread owns these.
        PostBuild mPostBuild;
        PostCompiler mPostCompiler;
        PostProcessor* mPostProcessor = nullptr;
        std::unique_ptr<PostChain> mPost;
        /// Generation of the next chain whose pipelines exist.
        std::atomic<std::uint64_t> mWarmGeneration{ std::numeric_limits<std::uint64_t>::max() };
        /// @note The main thread owns these.
        std::optional<PostWish> mTakenPost;
        const Resource::Profiler* mProfiler = nullptr;
        const Resource::StatsHandler* mResources = nullptr;
        Resource::StatsOverlay mStatsOverlay;
        /// @note The main thread owns this.
        DebugCollector mDebugCollector;
        /// What the cull's batch list reuses.
        std::vector<MyGUIPlatform::GuiBatch> mBatches;
        std::vector<std::string> mViewNames;
        osg::ref_ptr<osgUtil::SceneView> mSceneView;
        osg::ref_ptr<osg::State> mState;

        Vulkan::ImageHandle mColour;
        Vulkan::ImageHandle mDepth;
        Vulkan::ImageHandle mOpaqueDepth;
        Vulkan::ImageHandle mOpaqueColour;
        /// Scene normals, made the first time post reads them.
        Vulkan::ImageHandle mNormals;
        /// Drawn into above one sample, resolved into the above.
        Vulkan::ImageHandle mColourSamples;
        /// The prepass's slot surface at the depth's samples.
        Vulkan::ImageHandle mSlotSurface;
        /// The slot pass wrote this frame's shares.
        bool mSlotsShaded = false;
        Vulkan::ImageHandle mDepthSamples;
        Vulkan::ImageHandle mNormalsSamples;
        Vulkan::ImageHandle mDistortion;
        /// This frame drew distortion for its chain.
        bool mDistorts = false;
        Vulkan::ImageHandle mFirstPersonDepth;
        Vulkan::ImageHandle mPrecipitationDepth;
        std::array<Vulkan::ImageHandle, Vulkan::Bindings::sShadowCascades> mShadowMaps;
        /// The nearest world surface behind each cascade's casters.
        std::array<Vulkan::ImageHandle, Vulkan::Bindings::sShadowCascades> mShadowBlockers;
        /// Tiles draw into one while receivers fade between two.
        std::array<Vulkan::ImageHandle, 3> mFarMaps;
        std::size_t mFarFront = 0;
        std::size_t mFarBack = 1;
        std::size_t mFarPrevious = 2;
        /// The replaced map's share, falling to zero.
        float mFarFade = 0.f;
        double mFarStamp = 0.;
        /// The front, replaced and next maps' views and boxes.
        ViewDesc mFarDrawn;
        ViewDesc mFarOld;
        ViewDesc mFarNext;
        bool mFarReady = false;
        bool mFarPromote = false;
        unsigned int mFarCycle = 0;
        unsigned int mFarTiles = 0;
        std::atomic<unsigned int> mFarCompleted{ 0 };
        SceneUtil::FarShadowMap* mFarShadows = nullptr;
        /// Tiles draw into one while sun rays read the other.
        std::array<Vulkan::ImageHandle, 2> mGiMaps;
        std::size_t mGiFront = 0;
        ViewDesc mGiDrawn;
        ViewDesc mGiNext;
        /// A world point on the drawn map's sun ray lattice.
        osg::Vec3d mGiAnchor;
        bool mGiAnchored = false;
        /// The replaced map and anchor while sun rays glide.
        ViewDesc mGiOld;
        osg::Vec3d mGiOldAnchor;
        osg::Timer_t mGiGlideStart = 0;
        bool mGiGliding = false;
        bool mGiReady = false;
        bool mGiPromote = false;
        unsigned int mGiCycle = 0;
        unsigned int mGiTiles = 0;
        std::vector<unsigned int> mGiRetries;
        SceneUtil::FarShadowMap* mGiSunMap = nullptr;
        SceneUtil::LocalShadowManager* mLocalShadows = nullptr;
        std::vector<SceneUtil::ActorCapsule> mCapsules;
        SceneUtil::WorldShadowManager* mWorldShadows = nullptr;
        TerrainHorizon* mHorizon = nullptr;
        /// The record thread reuses these.
        std::vector<DebugHudMap> mHudMaps;
        Vulkan::ImageHandle mWorldAtlas;
        std::vector<VkImageView> mWorldLayers;
        std::vector<WorldFaceWrite> mWorldWrites;
        /// Moving lights' finer cubes.
        Vulkan::ImageHandle mWorldFine;
        std::vector<VkImageView> mWorldFineLayers;
        std::vector<WorldFaceWrite> mWorldFineWrites;
        /// Cubes drawn this frame, then every standing cube.
        std::vector<WorldRoomJob> mRoomDrawn;
        std::vector<WorldRoomJob> mRoomAll;
        /// Static depth of faces moving casters meet.
        Vulkan::ImageHandle mWorldCache;
        std::vector<bool> mWorldCacheReady;
        Vulkan::ImageHandle mSlotAtlas;
        std::array<VkImageView, Vulkan::Bindings::sShadowPasses> mSlotLayers{};
        /// The caster layer the blocker peel samples.
        VkImageView mSlotCaster = VK_NULL_HANDLE;
        std::array<Slot, Vulkan::Bindings::sShadowCascades> mShadowSlots;
        std::array<Slot, Vulkan::Bindings::sShadowPasses> mAtlasSlots;
        /// The cells this frame cleared.
        std::array<std::array<bool, Vulkan::Bindings::sShadowPasses>, Vulkan::Bindings::sShadowSlots> mSlotCleared{};
        /// The cascades and world faces this frame drew.
        std::array<bool, Vulkan::Bindings::sShadowCascades> mCascadeDrawn{};
        /// Some cascade recorded a caster this frame.
        bool mSunCasters = true;
        unsigned int mWorldDrawn = 0;
        Vulkan::ImageHandle mSky;
        std::unique_ptr<ViewTargets> mViewTargets;
        std::atomic<bool> mViewsPending{ false };
        bool mFrameSubmitted = false;
        std::unique_ptr<BlitPass> mBlit;
        /// @note The record thread pushes, the main thread takes.
        std::vector<ImageRead> mImageReads;
        /// @note The main thread owns this.
        ViewRequests mRequests;
        /// @note The record thread pushes, the main thread takes.
        std::vector<ViewRequest> mDeferred;
        /// @note The main thread owns this.
        osg::ref_ptr<const osg::Texture> mFreeze;
        std::optional<FrameCopy> mFrameCopy;
        /// The image the last present sampled.
        Vulkan::ImageHandle mLastShown;
        /// The scene colour, which a resize recreates.
        bool mLastShownColour = false;
        /// A game frame drew it; a loading frame did not.
        bool mLastShownGame = false;
        /// Stencil depth where the device draws it.
        VkFormat mSceneDepth = VK_FORMAT_UNDEFINED;
        /// This frame's reflection, or none.
        VkImageView mReflectionMap = VK_NULL_HANDLE;
        VkSampler mSampler = VK_NULL_HANDLE;
        Vulkan::ImageHandle mGuiSamples;
        VkPipeline mPresent = VK_NULL_HANDLE;
        VkPipeline mPresentSamples = VK_NULL_HANDLE;
        VkPipeline mGuiResolve = VK_NULL_HANDLE;
        Vulkan::BufferHandle mPresentValues;
        bool mPresentTried = false;
        VkFormat mPresentFormat = VK_FORMAT_UNDEFINED;
        std::uint64_t mPresentGeneration = ~std::uint64_t{ 0 };
        unsigned int mPresentGiView = 0;
        bool mOpaqueDepthReady = false;
        /// The prepass left depth behind.
        bool mDepthPrepassed = false;
        bool mPrecipitationReady = false;
        bool mPrecipitationActive = false;
        Slot mHistory;
        std::size_t mHistoryIndex = 0;
        std::array<Slot, Vulkan::sFramesInFlight> mSlots;
        /// The same frames with the GUI over them.
        std::array<Slot, Vulkan::sFramesInFlight> mGuiSlots;
        /// Small copies for crashes; one more than frames in flight.
        std::array<Slot, Vulkan::sFramesInFlight + 1> mGoodSlots;
        Vulkan::ImageHandle mGoodImage;
        std::uint32_t mGoodFrames = 0;
        /// @note The main thread owns this.
        bool mWantGui = false;
        /// Frames copy their base while a screenshot waits.
        std::atomic<bool> mWantBase{ false };
        /// @note The main thread owns this.
        bool mDiscoverNext = false;
        /// Successful game preparation, shared under mMutex.
        const GpuScene* mMaterialScene = nullptr;
        std::uint64_t mMaterialRevision = 0;
        /// @note The main thread owns this.
        bool mProbeNext = false;
        /// @note The main thread owns this.
        bool mBuildNext = false;
        std::map<std::string, std::size_t, std::less<>> mGpuScopes;
        std::size_t mSlot = 0;

        /// What a ring slot last recorded, for its timestamps.
        struct SlotFrame
        {
            unsigned mFrame = 0;
            /// Seconds since the viewer started.
            double mDrawBegin = 0;
            osg::Timer_t mStartTick = 0;
            osg::Timer_t mCullEnd = 0;
            bool mSpans = false;
            bool mGame = false;
            unsigned mOcclusionEpoch = 0;
            bool mOcclusionSample = false;
            bool mKeepsPrepass = false;
            double mScreen = 0;
            /// The frame culled with Hi-Z.
            bool mHiZ = false;
        };

        struct StatsSpan
        {
            Resource::StatsSeries mSeries = Resource::StatsSeries::Draw;
            unsigned mFrame = 0;
            double mBegin = 0;
            double mEnd = 0;
        };

        /// The record thread owns these.
        std::array<SlotFrame, Vulkan::sFramesInFlight> mSlotFrames{};
        SlotFrame mTimestampFrame;
        OcclusionPolicy mOcclusion;
        /// The timestamped frame's costs and counts.
        std::optional<OcclusionSample> mOcclusionTimes;
        std::optional<OcclusionSample> mOcclusionCounts;
        /// Sun shadow seconds and frames since a mode's sample.
        std::array<double, 2> mShadowSum{};
        std::array<unsigned, 2> mShadowFrames{};
        /// Log tallies since the last occlusion line.
        std::array<unsigned, 5> mOcclusionTally{};
        unsigned mOcclusionArrived = 0;
        unsigned mOcclusionDropped = 0;
        unsigned mOcclusionQuiet = 0;
        /// The last observed sample, for the log.
        OcclusionSample mOcclusionSeen;
        std::array<double, 5> mOcclusionShape{};
        const PostChainDesc* mOcclusionPost = nullptr;
        osg::Vec3d mOcclusionEye;

        std::vector<std::pair<std::int64_t, std::int64_t>> mIntervals;
        std::vector<std::uint64_t> mDisplayIntervals;
        std::uint64_t mLastPresent = 0;
        std::uint64_t mPreviousPresent = 0;
        bool mFramePresented = false;
        /// The last display wait timed out; probing since.
        bool mDisplayLost = false;
        /// Seconds since the viewer started.
        double mLastDisplay = 0;
        /// The shortest display interval seen, without a refresh rate.
        double mPeriod = std::numeric_limits<double>::infinity();
        std::uint32_t mPeriodBuild = 0;
        double mRecordSpan = 0;
        /// The last game frame's GPU span.
        double mGpuSpan = 0;
        /// GPU time inside the timed passes, without waits.
        double mGpuBusy = 0;
        unsigned mLateFrames = 0;
        unsigned mFitFrames = 0;
        /// Two frames in flight while the work misses vblanks.
        bool mDeep = false;
        /// What the main thread waits for before it culls.
        enum class Gate : std::uint8_t
        {
            Open,
            /// No packet waiting; recording may still run.
            Queue,
            /// No packet and no recording.
            Idle,
            /// As Idle; input then waits until mStartAt.
            Start,
        };
        std::atomic<Gate> mGate{ Gate::Open };
        /// GPU-bound input sample time, on the viewer's clock.
        std::atomic<osg::Timer_t> mStartAt{ 0 };
        /// The main thread's last input sample.
        osg::Timer_t mInputTick = 0;
        /// Timeline values of the last two game frames.
        std::uint64_t mLastSubmit = 0;
        std::uint64_t mPreviousSubmit = 0;
        /// Input sample to submission without waits, last frames.
        std::array<double, 4> mChains{};
        std::size_t mChain = 0;
        unsigned mBoundFrames = 0;
        /// Seconds of input wait given up before a predicted load.
        double mLead = 0;
        std::atomic<bool> mLoadNear{ false };

        std::mutex mSpanMutex;
        std::array<StatsSpan, 8> mSpans{};
        std::size_t mSpanCount = 0;

        mutable std::mutex mDumpMutex;
        std::unique_ptr<FrameDump> mDump;
        std::atomic<bool> mDumping{ false };
        std::atomic<bool> mDumpGui{ false };

        std::unique_ptr<Video> mVideo;

        std::thread mThread;
        std::mutex mMutex;
        std::condition_variable mQueued;
        std::condition_variable mTaken;
        std::deque<FramePacket> mPackets;
        /// Frames the record thread dropped, for the main thread.
        std::vector<unsigned int> mDropped;
        std::vector<unsigned int> mFarRetries;
        std::vector<unsigned int> mWorldRetries;
        bool mStop = false;
        /// Set from the pop until past the display wait.
        bool mRecording = false;
        std::exception_ptr mPreparationError;

        mutable std::mutex mShadowMutex;
        ShadowState mShadowState;
        bool mWantCapture = false;

        /// One registered target's reduced copy and readback.
        struct TargetSlot
        {
            Slot mSlot;
            /// A colour target's blit, at most sTargetWidth wide.
            Vulkan::ImageHandle mReduced;
            VkFormat mFormat = VK_FORMAT_UNDEFINED;
            VkFormat mSourceFormat = VK_FORMAT_UNDEFINED;
            std::uint32_t mSourceWidth = 0;
            std::uint32_t mSourceHeight = 0;
        };
        std::map<std::string, TargetSlot, std::less<>> mTargetSlots;
        /// The opaque copies the captured frame made.
        bool mOpaqueDepthMade = false;
        bool mOpaqueColourMade = false;
        /// @note mShadowMutex guards it.
        std::vector<TargetCapture> mTargets;

        mutable std::mutex mLastMutex;
        std::condition_variable mRead;
        LastFrame mLast;
        LastFrame mLastGui;
        bool mFresh = false;
        bool mFreshGui = false;
        bool mReadDone = false;
        /// The ring slot a capture waits on; the record thread's.
        std::optional<std::size_t> mCaptureIndex;
        unsigned mCaptureFrame = 0;
        bool mCaptureGui = false;
        /// @note mLastMutex guards it.
        std::optional<CapturedFrame> mCaptured;
    };
}

#endif
