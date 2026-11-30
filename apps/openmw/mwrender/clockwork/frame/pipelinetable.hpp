#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_PIPELINETABLE_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_PIPELINETABLE_H

#include "../scene/scenedevice.hpp"

#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/pipelinecache.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace osg
{
    class StateSet;
}

namespace Shader
{
    struct SpirvProgram;
}

namespace Loading
{
    class Listener;
}

namespace MWRender::Clockwork
{
    /// Depth bits, then facet and flags, per sample.
    inline constexpr VkFormat sSlotSurfaceFormat = VK_FORMAT_R32G32_UINT;

    /// Fragment specialisation: effect particles shade per corner.
    inline constexpr std::uint32_t sParticleCornersConstant = 5;

    /// The fixed-function state one bucket draws with.
    struct PipelineKey
    {
        std::uint64_t mVertex = 0;
        std::uint64_t mFragment = 0;
        std::uint32_t mColourFormat = VK_FORMAT_UNDEFINED;
        std::uint32_t mDepthFormat = VK_FORMAT_UNDEFINED;
        std::uint32_t mSourceFactor = VK_BLEND_FACTOR_ONE;
        std::uint32_t mDestinationFactor = VK_BLEND_FACTOR_ZERO;
        std::uint32_t mBlendOp = VK_BLEND_OP_ADD;
        std::uint32_t mCullMode = VK_CULL_MODE_BACK_BIT;
        std::uint32_t mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
        std::uint32_t mColourMask
            = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        std::uint32_t mStencilCompare = VK_COMPARE_OP_ALWAYS;
        std::uint32_t mStencilFail = VK_STENCIL_OP_KEEP;
        std::uint32_t mStencilPass = VK_STENCIL_OP_KEEP;
        std::uint32_t mStencilDepthFail = VK_STENCIL_OP_KEEP;
        std::uint32_t mStencilMask = 0xffffffffu;
        std::uint32_t mStencilReference = 0;
        std::uint32_t mTopology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        float mOffsetFactor = 0;
        float mOffsetUnits = 0;
        bool mBlend = false;
        bool mDepthTest = true;
        bool mDepthWrite = true;
        bool mStencil = false;
        bool mOffset = false;
        bool mDepthClamp = false;
        /// The prepass rasterises without a fragment stage.
        bool mDepthOnly = false;
        /// The GUI streams MyGUI's own vertex.
        bool mGuiVertex = false;
        /// Triangles rasterise as their edges.
        bool mPolygonLine = false;
        /// The debug pass streams position and colour.
        bool mDebugVertex = false;
        /// The debug drawer's shapes, one instance each.
        bool mDebugShape = false;
        /// The stats overlay's quads, one instance each.
        bool mStatsQuad = false;
        /// The pass sets the winding; mirrored views flip it.
        bool mDynamicFrontFace = false;
        /// Draws set culling and the depth comparison.
        bool mDynamicTests = false;
        bool mClockwise = false;
        /// A post pass: no vertex input.
        bool mPostPass = false;
        /// A second attachment for normals, never blended.
        std::uint32_t mNormalsFormat = VK_FORMAT_UNDEFINED;
        bool mNormalsWrite = true;
        std::uint32_t mSamples = VK_SAMPLE_COUNT_1_BIT;
        /// Alpha sets the sample mask; needs samples.
        bool mAlphaToCoverage = false;
        /// A depth-only draw keeps the shared fade fragment.
        bool mFadeFragment = false;
        /// No prepass: the colour draw cuts the fade holes.
        bool mFadeHoles = false;
        /// Includes actor slots in the fragment shader.
        bool mLocalSlots = true;
        /// Layered stores keep the world shadow test.
        bool mLocalWorld = true;
        /// Those slots come from the slot pass's shares.
        bool mSlotRead = false;
        /// The prepass shader declares the optional surface output at location two.
        bool mSlotOutput = false;
        /// A third attachment holds the slot surface.
        bool mSlotSurface = false;
        /// The fragment shader writes that surface.
        bool mSlotWrite = false;
        /// Effect particles take local shadows per corner.
        bool mParticleCorners = false;
        /// Static draws need no actor skinning.
        bool mSkinning = true;
        /// Replaces the renderer's layout when set.
        VkPipelineLayout mLayout = VK_NULL_HANDLE;

        auto fields() const
        {
            return std::tie(mVertex, mFragment, mColourFormat, mDepthFormat, mSourceFactor, mDestinationFactor,
                mBlendOp, mCullMode, mDepthCompare, mColourMask, mStencilCompare, mStencilFail, mStencilPass,
                mStencilDepthFail, mStencilMask, mStencilReference, mTopology, mOffsetFactor, mOffsetUnits, mBlend,
                mDepthTest, mDepthWrite, mStencil, mOffset, mDepthClamp, mDepthOnly, mGuiVertex, mPolygonLine,
                mDebugVertex, mDebugShape, mStatsQuad, mDynamicFrontFace, mDynamicTests, mClockwise, mPostPass,
                mNormalsFormat, mNormalsWrite, mSamples, mAlphaToCoverage, mFadeFragment, mFadeHoles, mLocalSlots,
                mLocalWorld, mSlotRead, mSlotOutput, mSlotSurface, mSlotWrite, mParticleCorners, mSkinning, mLayout);
        }

        bool operator==(const PipelineKey& other) const { return fields() == other.fields(); }
    };

    struct PipelineKeyHash
    {
        std::size_t operator()(const PipelineKey& key) const;
    };

    /// Dithers fading statics; set before any pipeline builds.
    void setFadeFragment(std::vector<std::uint32_t> code);

    /// @note Null when the device refuses it.
    VkPipeline buildPipeline(const Vulkan::Device& device, const Vulkan::Layouts& layouts,
        const Vulkan::PipelineCache& cache, const PipelineKey& key, const Shader::SpirvProgram& program);

    /// The parts a linked pipeline takes from separate libraries.
    enum class LibraryPart : std::size_t
    {
        /// Vertex input and pre-rasterisation shaders.
        Vertex,
        Fragment,
        /// Fragment output interface.
        Output,
    };

    inline constexpr std::size_t sLibraryParts = 3;

    VkGraphicsPipelineLibraryFlagsEXT libraryParts(LibraryPart part);

    /// The fields one part reads; equal keys share it.
    /// @param renderPasses Parts then share a compatible render pass.
    PipelineKey libraryKey(
        LibraryPart part, const PipelineKey& key, const Shader::SpirvProgram& program, bool renderPasses = false);

    /// One bucket state's create infos, whole or one library's parts.
    class PipelineInfo
    {
    public:
        /// @param parts Zero describes the whole pipeline.
        /// @param renderPasses Libraries then share a compatible render pass.
        PipelineInfo(const PipelineKey& key, const Shader::SpirvProgram& program, VkPipelineLayout layout,
            bool depthClamp, VkGraphicsPipelineLibraryFlagsEXT parts = 0, bool renderPasses = false);

        PipelineInfo(const PipelineInfo&) = delete;

        PipelineInfo& operator=(const PipelineInfo&) = delete;

        /// Stage modules stay null; library stages chain their code.
        const VkGraphicsPipelineCreateInfo& info() const { return mPipeline; }

        /// SPIR-V of each stage, in pStages order.
        std::span<const std::uint32_t> code(std::size_t stage) const { return mCode[stage]; }

        const VkPipelineRenderingCreateInfo& rendering() const { return mRendering; }

    private:
        void addStage(std::span<const std::uint32_t> code, VkShaderStageFlagBits stage);

        std::array<std::span<const std::uint32_t>, 2> mCode{};
        /// Keeps the shared fade fragment alive.
        std::shared_ptr<const std::vector<std::uint32_t>> mFade;
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        std::array<VkPipelineShaderStageCreateInfo, 2> mStages{};
        std::array<VkShaderModuleCreateInfo, 2> mModules{};
        std::uint32_t mStageCount = 0;
        std::array<std::uint32_t, 10> mConstants{};
        std::array<VkSpecializationMapEntry, 10> mEntries{};
        VkSpecializationInfo mSpecialization{};
        std::array<VkBool32, 2> mVertexConstants{};
        std::array<VkSpecializationMapEntry, 2> mVertexEntries{};
        VkSpecializationInfo mVertexSpecialization{};
        std::array<VkVertexInputBindingDescription, 2> mBindings{};
        std::vector<VkVertexInputAttributeDescription> mAttributes;
        VkPipelineVertexInputStateCreateInfo mVertexInput{};
        VkPipelineInputAssemblyStateCreateInfo mAssembly{};
        VkPipelineViewportStateCreateInfo mViewport{};
        VkPipelineRasterizationStateCreateInfo mRaster{};
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPipelineMultisampleStateCreateInfo mMultisample{};
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPipelineDepthStencilStateCreateInfo mDepthStencil{};
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        std::array<VkPipelineColorBlendAttachmentState, 3> mAttachments{};
        VkPipelineColorBlendStateCreateInfo mBlend{};
        VkPipelineDynamicStateCreateInfo mDynamic{};
        std::array<VkFormat, 3> mColourFormats{};
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPipelineRenderingCreateInfo mRendering{};
        VkGraphicsPipelineLibraryCreateInfoEXT mLibrary{};
        VkGraphicsPipelineCreateInfo mPipeline{};
    };

    /// The shader visitor turns this on for unblended alpha tests.
    bool alphaToCoverage(const osg::StateSet& state);

    /// The state a bucket asks for.
    PipelineKey pipelineKey(
        const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat colour, VkFormat depth);

    /// The state a bucket prepasses with.
    PipelineKey prepassKey(const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth);

    /// The state a blended bucket writes post depth with.
    PipelineKey postDepthKey(const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth);

    /// The state a blended bucket stores its layers with.
    PipelineKey layerKey(const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat colour,
        VkFormat depth, bool multiply);

    /// The state a bucket casts with.
    PipelineKey castingKey(
        const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth, const ShadowCasting& casting);

    struct DepthRange
    {
        float mMin = 0;
        float mMax = 1;
    };

    DepthRange depthRange(const osg::StateSet& state);

    /// What one pipeline cost to build.
    struct PipelineRecord
    {
        std::shared_ptr<const Shader::SpirvProgram> mProgram;
        std::int64_t mBuildMicroseconds = 0;
    };

    /// Queued builds and what the workers finished.
    struct CompileProgress
    {
        std::size_t mQueued = 0;
        std::size_t mBuilt = 0;
        /// Counted posts among the queued.
        std::size_t mTasks = 0;
        /// Build time summed over the workers.
        std::int64_t mMicroseconds = 0;
        /// Microseconds so far of each running build.
        std::vector<std::int64_t> mRunning;

        std::size_t pending() const { return mQueued - mBuilt; }
    };

    /// Builds finished and owed since a point.
    struct CompileCount
    {
        std::size_t mDone = 0;
        std::size_t mTotal = 0;

        bool operator==(const CompileCount& other) const = default;
    };

    /// Counts builds pending at since or queued after.
    CompileCount compileCount(const CompileProgress& now, const CompileProgress& since);

    /// Loading bar steps one build fills.
    inline constexpr std::size_t sBuildSteps = 64;

    /// Bar steps past since; running builds fill part.
    std::size_t compileSteps(const CompileProgress& now, const CompileProgress& since);

    /// A load's build bar, which never moves back.
    class CompileBar
    {
    public:
        static constexpr std::size_t sRange = 1024;

        /// Steps of sRange to show at this progress.
        std::size_t step(const CompileProgress& now, const CompileProgress& since);

    private:
        std::size_t mShown = 0;
    };

    /// Discovery share of units known up front; never moves back.
    class DiscoveryBar
    {
    public:
        explicit DiscoveryBar(const CompileProgress& since)
            : mSince(since)
        {
        }

        /// Units whose builds are queued, of a fixed total.
        void take(std::size_t taken, std::size_t total)
        {
            mTaken = taken;
            mTotal = total;
        }

        /// Steps of CompileBar::sRange; round builds fill taken units.
        std::size_t step(const CompileProgress& now);

        /// Taken units are built; the next round starts here.
        void settle(const CompileProgress& now);

    private:
        CompileBar mRound;
        CompileProgress mSince;
        std::size_t mDone = 0;
        std::size_t mTaken = 0;
        std::size_t mTotal = 0;
        std::size_t mShown = 0;
    };

    /// Builders for the threads and memory the game leaves.
    std::size_t compileWorkers(std::size_t threads, std::size_t reserved, std::uint64_t memoryBytes);

    /// Graphics pipelines, one per bucket state.
    class PipelineTable
    {
    public:
        /// @param workers Threads that build requested pipelines.
        /// @param libraries Link shared libraries where the device can.
        PipelineTable(const Vulkan::Device& device, const Vulkan::Layouts& layouts, const Vulkan::PipelineCache& cache,
            std::size_t workers = 1, bool libraries = true);

        ~PipelineTable();

        PipelineTable(const PipelineTable&) = delete;

        PipelineTable& operator=(const PipelineTable&) = delete;

        /// Builds a missing or queued pipeline; throws on failure.
        VkPipeline get(const PipelineKey& key, const std::shared_ptr<const Shader::SpirvProgram>& program);

        /// Null until a worker has built it.
        VkPipeline request(const PipelineKey& key, const std::shared_ptr<const Shader::SpirvProgram>& program);

        /// The built pipeline or null; queues nothing.
        VkPipeline find(const PipelineKey& key, const Shader::SpirvProgram* program);

        /// Calls of get() that built or waited.
        std::size_t blocks() const { return mBlocks; }

        /// @note Any thread may call this.
        CompileProgress progress() const;

        void checkPreparation() const;

        /// @return True once no build is pending.
        bool waitDone(std::chrono::milliseconds timeout) const;

        /// Any thread may queue work beside the builds.
        /// @param counted Shows in progress as one build.
        void post(std::function<void()> task, bool counted = false);

        std::size_t workers() const { return mWorkers.size(); }

        /// Adds normal priority workers; zero returns to the pool.
        void setHelpers(std::size_t count);

        /// False keeps later tables' pool workers at normal priority.
        static void setIdlePool(bool idle) { sIdlePool.store(idle, std::memory_order_relaxed); }

        /// Built pipelines, the workers' uncollected ones included.
        std::size_t size() const;

        /// Every built pipeline's key.
        /// @note The record thread calls this.
        std::vector<PipelineKey> keys() const;

        /// What creating them cost.
        std::int64_t microseconds() const { return mMicroseconds; }

        const std::vector<PipelineRecord>& records() const { return mRecords; }

        /// True when builds link shared stage libraries.
        bool libraries() const { return mLibraries; }

        /// Libraries the device built so far, per part.
        std::array<std::size_t, sLibraryParts> libraryCounts() const;

    private:
        friend struct PipelineTableTest;

        /// A part's library; waiters sleep until it is ready.
        struct Library
        {
            VkPipeline mPipeline = VK_NULL_HANDLE;
            bool mReady = false;
        };

        struct Job
        {
            PipelineKey mKey;
            std::shared_ptr<const Shader::SpirvProgram> mProgram;
            std::function<void()> mTask;
            bool mCounted = false;
            const Library* mWaiting = nullptr;
        };

        struct Built
        {
            PipelineKey mKey;
            VkPipeline mPipeline = VK_NULL_HANDLE;
            PipelineRecord mRecord;
        };

        Built build(const Job& job);

        /// Builds a part once; other builds of it wait.
        VkPipeline library(LibraryPart part, const PipelineKey& key, const Shader::SpirvProgram& program);

        /// Null when a part failed; the caller builds whole.
        VkPipeline link(const PipelineKey& key, const Shader::SpirvProgram& program);

        void keep(Built built);

        /// Moves finished builds into the table.
        void collect();

        void work(std::size_t index);

        const Vulkan::Device& mDevice;
        const Vulkan::Layouts& mLayouts;
        const Vulkan::PipelineCache& mCache;
        /// @note The record thread owns these.
        std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> mPipelines;
        std::vector<PipelineRecord> mRecords;
        std::int64_t mMicroseconds = 0;
        std::size_t mBlocks = 0;

        mutable std::mutex mMutex;
        std::condition_variable mWork;
        mutable std::condition_variable mBuilt;
        std::deque<Job> mQueue;
        /// Queued, building, or awaiting collection.
        std::unordered_set<PipelineKey, PipelineKeyHash> mPending;
        std::vector<Built> mDone;
        CompileProgress mProgress;
        std::exception_ptr mPreparationError;
        /// Start of each worker's running build.
        std::vector<std::optional<std::chrono::steady_clock::time_point>> mStarted;
        bool mStop = false;
        inline static std::atomic<bool> sIdlePool{ true };
        std::size_t mPool = 0;
        std::size_t mActive = 0;
        const bool mLibraries;
        mutable std::mutex mLibraryMutex;
        std::condition_variable mLibraryBuilt;
        std::array<std::unordered_map<PipelineKey, Library, PipelineKeyHash>, sLibraryParts> mLibraryMaps;
        std::array<std::size_t, sLibraryParts> mLibraryCounts{};
        /// The fragment library building each compile unit.
        std::unordered_map<PipelineKey, const Library*, PipelineKeyHash> mUnits;
        std::vector<std::thread> mWorkers;
    };

    /// Steps of CompileBar::sRange to show at a progress.
    using CompileStep = std::function<std::size_t(const CompileProgress&)>;

    /// Shows builds past since on the loading screen until done.
    void showCompiles(const PipelineTable& table, Loading::Listener& listener, const CompileProgress& since,
        const CompileStep& step, const std::function<std::string(std::size_t, std::size_t)>& label);

    inline void showCompiles(const PipelineTable& table, Loading::Listener& listener, const CompileProgress& since,
        CompileBar& bar, const std::function<std::string(std::size_t, std::size_t)>& label)
    {
        showCompiles(
            table, listener, since, [&](const CompileProgress& now) { return bar.step(now, since); }, label);
    }

    /// A load's discovery frames, judged one round at a time.
    class DiscoveryRounds
    {
    public:
        struct Verdict
        {
            std::size_t mQueued = 0;
            /// Show the pending builds first.
            bool mWait = false;
            /// The scene may draw after this round.
            bool mLast = false;
        };

        explicit DiscoveryRounds(const CompileProgress& start);

        /// Judges the round that just recorded.
        /// @param misses Its draws that found no pipeline.
        Verdict next(const CompileProgress& now, std::size_t misses);

        const CompileProgress& start() const { return mStart; }

        int rounds() const { return mRound; }

        std::chrono::steady_clock::time_point begin() const { return mBegin; }

        /// Discovery waits of the load share one bar.
        CompileBar& bar() { return mBar; }

        /// Waits after discovery start a bar at done/total.
        CompileBar& exactBar() { return mExact; }

    private:
        CompileBar mBar;
        CompileBar mExact;
        CompileProgress mStart;
        CompileProgress mSince;
        std::chrono::steady_clock::time_point mBegin;
        int mRound = 0;
        /// Rounds in a row that queued nothing.
        int mEmpty = 0;
    };
}

#endif
