#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_GPUSCENEVK_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_GPUSCENEVK_H

#include "scenedevice.hpp"

#include "gpurecords.hpp"

#include "../../gpusceneinternal.hpp"

#include "../frame/blockrecord.hpp"
#include "../frame/pipelinetable.hpp"

#include <components/misc/spreadrelease.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/images.hpp>
#include <components/vulkan/pipelinecache.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MWRender
{
    struct GpuScene::ParticleStorage
    {
        ~ParticleStorage();
        VmaAllocator mAllocator = VK_NULL_HANDLE;
        VkBuffer mBuffer = VK_NULL_HANDLE;
        VmaAllocation mMemory = VK_NULL_HANDLE;
        VkDeviceAddress mAddress = 0;
        struct Budget
        {
            std::atomic<std::size_t> mBytes{ 0 };
            std::atomic<std::size_t> mCapacity{ 0 };
        };
        std::shared_ptr<Budget> mReserved;
        std::size_t mBytes = 0;
        std::vector<SceneUtil::ParticleState> mInitial;
        std::vector<std::uint32_t> mInitialSlots;
        std::shared_ptr<SceneUtil::ParticleSimulation> mSimulation;
        std::uint64_t mExecuted = 0;
        std::uint64_t mRecorded = 0;
        std::uint64_t mExecutedBirths = 0;
        std::uint64_t mRecordedBirths = 0;
        bool mRecording = false;
        bool mUploaded = false;
        bool mInitialized = false;
        std::atomic<bool> mFinished{ false };
    };

    /// Field groups document subsystem ownership and lifecycle.
    // NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
    struct GpuScene::Vk
    {
        // Uniform blocks sit at aligned offsets.
        static constexpr VkDeviceSize sBlockBytes = 256;
        static constexpr VkDeviceSize sWideBlockBytes = 512;
        static constexpr VkDeviceSize sViewOffset = 0;
        static constexpr VkDeviceSize sSceneOffset = 512;
        static constexpr VkDeviceSize sSunOffset = 1024;
        static constexpr VkDeviceSize sFogOffset = 1536;
        static constexpr VkDeviceSize sShadowOffset = 1792;
        static constexpr VkDeviceSize sShadowBlockBytes = 768;
        static constexpr VkDeviceSize sClusterOffset = 2560;
        static constexpr VkDeviceSize sZeroOffset = 2816;
        static constexpr VkDeviceSize sZeroBytes = 8192;
        /// The ripple emitters, in the main view's slice.
        static constexpr VkDeviceSize sRippleOffset = sZeroOffset + sZeroBytes;
        static constexpr VkDeviceSize sRippleBytes = 2048;
        static constexpr VkDeviceSize sUniformBytes = sRippleOffset + sRippleBytes;
        /// Main, precipitation, then one per cascade.
        static constexpr std::size_t sDrawViews = Clockwork::sDrawViews;
        static constexpr VkDeviceSize sFootprintOffset = sUniformBytes * Vulkan::sFramesInFlight * sDrawViews;
        /// Cascades share one; the prepass and reflection have their own.
        static constexpr std::size_t sRecordViews = 5;
        /// One record per caster alpha rule.
        static constexpr std::uint32_t sCastingRecords = 4;
        /// Levels gpuscene_occlusion.glsl walks.
        static constexpr std::uint32_t sPyramidLevels = Vulkan::Bindings::sHizLevels;
        /// cull.comp's compiled group size and capacity.
        static constexpr std::uint32_t sClusterWorkGroup = 512;
        static_assert(sClusterWorkGroup <= Vulkan::sComputeGroupLimit);
        static constexpr std::uint32_t sClusterLights = 512;
        /// cull.comp ranks one candidate per invocation.
        static_assert(sClusterWorkGroup >= sClusterLights);
        /// Most lights a cluster past the cap depth keeps.
        static constexpr std::uint32_t sFarClusterLights = 48;
        /// Score ratio a capped light fades over.
        static constexpr float sFarClusterBand = 1.25f;
        /// Bytes the header and the capsules reserve.
        static constexpr VkDeviceSize sCapsuleHead = 4 * sizeof(std::uint32_t)
            + VkDeviceSize{ Vulkan::Bindings::sAmbientCapsules } * sizeof(SceneUtil::ActorCapsule);

        /// One growable device buffer.
        struct Arena
        {
            VkBuffer mBuffer = VK_NULL_HANDLE;
            VmaAllocation mMemory = VK_NULL_HANDLE;
            void* mMapped = nullptr;
            VkDeviceSize mCapacity = 0;
            VkDeviceAddress mAddress = 0;
            VkBufferUsageFlags mUsage = 0;
            std::string mName;
            /// The host reads this arena back.
            bool mHost = false;
        };

        /// What the resolve dispatch repeats.
        struct SeedState
        {
            std::uint32_t mInstances = 0;
            std::uint32_t mChunks = 0;
            std::uint32_t mViews = 0;
            std::uint32_t mOrdered = 0;
            /// The occlusion view's index in the dispatch.
            std::uint32_t mView = 0;
            bool mSeeded = false;
        };

        /// One view's slice of the mask arena.
        struct LightSlice
        {
            VkDeviceSize mMaskOffset = 0;
            VkDeviceSize mMaskBytes = 0;
        };

        /// gpuscene_cull.comp spreads each counter over slots.
        static constexpr std::uint32_t sOcclusionSlots = 64;
        static constexpr std::uint32_t sOcclusionKinds = 3 + 2 * Vulkan::Bindings::sShadowCascades;
        static_assert(
            std::tuple_size_v<decltype(GpuState::Occlusion::mCastersTested)> == Vulkan::Bindings::sShadowCascades);
        static constexpr std::uint32_t sOcclusionWords = sOcclusionSlots * sOcclusionKinds;
        /// gpuscene_cull.comp's rowWords under cullReason.
        static constexpr std::uint32_t sCaptureRowWords = 12;

        using CullParams = GpuRecords::CullParams;
        static_assert(sizeof(CullParams) <= Vulkan::sPushBlockBytes);

        /// What one view submitted besides its static counts.
        struct ViewTally
        {
            std::uint32_t mDynamic = 0;
            std::uint32_t mDynamicCommands = 0;
            std::uint32_t mOrdered = 0;
            std::uint64_t mVertices = 0;
            std::uint64_t mIndices = 0;
        };

        /// A counted frame's CPU half, beside its readback.
        struct Tally
        {
            unsigned int mFrame = 0;
            std::uint32_t mLights = 0;
            /// The main view's index; ~0u without one.
            std::uint32_t mMainView = ~0u;
            /// One bit per shadow casting view.
            std::uint64_t mShadowViews = 0;
            std::vector<ViewTally> mViews;
            bool mCounted = false;
        };

        /// One host-visible copy of the counters.
        struct Readback : Vulkan::BufferHandle
        {
            std::uint32_t mViews = 0;
            std::uint32_t mBatches = 0;
            bool mPending = false;
            bool mOccluded = false;
            Tally mTally;
        };

        enum Stage
        {
            StageCull,
            StageCommands,
            StageSkin,
            StageParticles,
            StageSimulate,
            StageParticleView,
            StageParticleBounds,
            StagePose,
            StageRay,
            StageDownsample,
            StageAmbient,
            StageAmbientBlur,
            StageFogFill,
            StageFogIntegrate,
            StageFogFillLights,
            StageFogIntegrateLights,
            StageFogSpread,
            StageSun,
            StageReflection,
            StageCompact,
            StageWorldRoom,
            StageWorldBounds,
            StageBounce,
            StageBouncePoints,
            StageBounceTrace,
            StageBounceBlur,
            StageVoxelInject,
            StageWorldSoft,
            StageLayerLight,
            StageSlotShade,
            StageSlabs,
            StageSlabPack,
            StageWaterRect,
            StageLayerReset,
            StageSortParticles,
            StageOrderedStream,
            StageLightCluster,
            StageLightGrid,
            StageSlotMask,
            StageLightBound,
            StageRippleBlob,
            StageRippleSimulate,
            // The depth readers' multisampled twins.
            StageDownsampleSamples,
            StageAmbientSamples,
            StageSunSamples,
            StageLightBoundSamples,
            StageCount,
        };
        /// The bounce stages, by gpuscene_bounce.comp's pass.
        static constexpr std::array<Stage, 4> sBounceStages{ StageBounce, StageBouncePoints, StageBounceTrace,
            StageBounceBlur };

        /// One texture the material records point at.
        struct Slot
        {
            Vulkan::ImageHandle mHandle;
            std::uint32_t mUsers = 0;
            /// The image its key stands for, never dereferenced.
            const osg::Image* mImage = nullptr;
        };

        using SlotKey = std::pair<osg::ref_ptr<const osg::Texture>, osg::ref_ptr<const osg::Sampler>>;

        struct PendingComposite
        {
            std::shared_ptr<Terrain::CompositeMap> mMap;
            SlotKey mOutput;
            VkImage mImage = VK_NULL_HANDLE;
        };

        /// One material waiting for its timeline value.
        struct Retired
        {
            std::uint64_t mValue = 0;
            PendingRetire mItem;
        };

        Vk(GpuScene& scene, const Clockwork::SceneDevice& device);

        ~Vk();

        Vk(const Vk&) = delete;

        Vk& operator=(const Vk&) = delete;

        /// Numbers instances so carried draw states never cross them.
        static std::uint64_t nextGeneration();

        const std::uint64_t mGeneration = nextGeneration();

        /// False leaves the old buffer in place.
        bool grow(Arena& arena, VkDeviceSize required, VkDeviceSize limit = 0, bool preserve = true);

        void upload(Arena& arena, VkDeviceSize offset, const void* data, std::size_t bytes);

        /// Grows to fit, then writes from zero.
        VkDeviceSize stream(Arena& arena, const void* data, std::size_t bytes);

        void zero(Arena& arena, VkDeviceSize offset, VkDeviceSize bytes);
        /// Empties every colour cell once after allocation.
        void emptyAlbedo();

        /// Orders uploads after prior readers.
        void uploadBarrier();

        /// Orders compute reads after compute writes.
        void barrier();

        /// Copies each view's live static commands in order.
        void packCommands(std::uint32_t views);

        /// Sorts the reflection's depth statics into slab commands.
        void sortSlabs(std::uint32_t chunkCount);

        /// Packs slab commands, far meshes first, after a barrier.
        void packSlabs();

        bool resizeViews(std::uint32_t views, std::uint32_t instances, std::uint32_t ordered, bool tables = false);

        /// Writes set 0 over these two buffers.
        /// @param view A draw's slice, none binds all.
        VkDescriptorSet writeFrameSet(const Arena& instances, const Arena& skin, const char* name, std::size_t drawView,
            std::optional<std::uint32_t> view);

        void uploadSlots(std::span<const SceneUtil::LocalShadowManager::SlotData> slots);

        /// @param fresh Clears a moved buffer's masks.
        void uploadCapsules(const ClusterState& cluster, std::uint32_t clusters, bool shaped, bool fresh);

        /// Fills the slot mask arena; reserve words stay unwritten.
        void uploadLights(const std::vector<std::uint32_t>& masks, std::size_t reserve);

        /// Writes set 0 when a buffer moved.
        void bindFrame();

        /// First command and count, empty when none.
        std::pair<std::uint32_t, std::uint32_t> dynamicRange(std::uint32_t view, Id bucket, DrawSource source) const;

        /// Effect commands closing that range.
        std::uint32_t dynamicEffects(std::uint32_t view, Id bucket, DrawSource source) const;

        /// Whether only actors fill that range.
        bool actorsOnly(std::uint32_t view, Id bucket, DrawSource source) const;

        std::size_t reservedBytes() const;

        /// Set 2 carries the inputs and blocks.
        /// @param transparent A see-through bucket reads none.
        void bindDraw(VkDeviceSize record, const Clockwork::DrawPass& pass, bool transparent, bool recordOnly);

        /// The frame's slice of the bucket arena.
        VkDeviceSize recordBase(std::size_t recordView) const;

        /// The set 2 blocks a twin declares.
        const Clockwork::BlockLayout& blocks(const Shader::SpirvProgram& program);

        /// True when the twin's fragment stage samples that input.
        bool reads(const Shader::SpirvProgram& program, std::uint32_t binding);

        /// The frame's slice of the uniform arena.
        VkDeviceSize uniformBase(std::size_t drawView) const;

        /// Fills the frame's uniform blocks.
        void writeUniforms(const Clockwork::DrawPass& pass, const ViewRecord& record);
        void dropTerrainPair();

        /// Orders the draw after the compute half.
        void drawBarrier();

        /// Orders culling after the previous draws.
        void cullBarrier();

        /// Orders the resolve after the seed's draws.
        void resolveBarrier();

        /// The twin the bucket's program compiles to.
        /// @param depthOnly The position-only arm.
        /// @param distortion The distortion bin's DISTORTION define.
        /// @param plainAlpha Tests alpha by discard, not coverage.
        /// @param dither Discards a fading actor's pattern.
        /// @param fade Scales alpha by a fading actor's opacity.
        /// @param layer Stores depth-sorted layers of this blend kind.
        /// @param waterSide Keeps one side of the water.
        /// @note Null while a posted compile runs; see mTwinWaits.
        std::shared_ptr<const Shader::SpirvProgram> twin(GpuScene& scene, const osg::Program& program,
            bool depthOnly = false, bool distortion = false, bool plainAlpha = false, bool dither = false,
            FadePhase fade = FadePhase::None, std::uint16_t layer = 0, bool waterSide = false, bool clip = false,
            bool pull = false);

        /// The bucket's layer blend kind; zero keeps order.
        /// @param sorted Set when its depth writes keep the order.
        std::uint16_t layerKind(GpuScene& scene, const Bucket& bucket, bool* sorted = nullptr);

        /// True when the main view draws this bucket as layers.
        bool layers(Id bucket) const
        {
            return mLayersActive && bucket < mLayerable.size() && mLayerable[bucket] != 0
                && (mLayerable[bucket] & sLayerFront) == 0;
        }
        /// Plain blends that read the kept layers in front.
        bool fronts(Id bucket) const
        {
            return mLayersActive && bucket < mLayerable.size() && (mLayerable[bucket] & sLayerFront) != 0;
        }
        /// Flags layered buckets whose statics meet a mapped light.
        void markWorldLayers(const ViewRecord& record, std::size_t buckets);
        /// A depth-writing blend drawn in sorted order.
        bool sortedWrite(Id bucket) const { return bucket < mSortedWrites.size() && mSortedWrites[bucket] != 0; }

        /// Recompiles twins off-thread; the current ones draw until ready.
        void rebuildTwins(GpuScene& scene, std::uint64_t generation);

        /// Set 2 carries the depth pyramid.
        void bindPass();

        /// Half the depth target, plus level views.
        void resizePyramid(std::uint32_t width, std::uint32_t height);

        /// Binds the depth and the level set.
        void bindDepth(const Vulkan::ImageHandle& depth);

        /// Binds the depth, level set and main view's lights.
        void bindLights(const Vulkan::ImageHandle& depth);

        /// Half the depth target, plus its blur.
        void resizeAmbient(std::uint32_t width, std::uint32_t height);
        /// World shadow shares at the setting's size, plus their blur.
        void resizeWorldSoft(std::uint32_t width, std::uint32_t height);
        void resizeBounce(std::uint32_t width, std::uint32_t height);
        /// The world shares' size for this depth.
        bool softFits(const Vulkan::ImageHandle& depth) const;

        void writeLevelSet();

        /// The bounce pass under the current defines and samples.
        void rebuildBounce(GpuScene& scene, VkSampleCountFlagBits samples);
        /// The world shadow share pass, likewise.
        void rebuildWorldSoft(GpuScene& scene, VkSampleCountFlagBits samples);
        /// The slot pass, likewise; false without its targets.
        bool rebuildSlotShade(GpuScene& scene, VkSampleCountFlagBits samples);
        /// Slot shares at the setting's size; zero frees them.
        /// @param extra Full-size extra, else one texel.
        void resizeSlotShade(std::uint32_t width, std::uint32_t height, bool extra);
        /// Reports the pixels past six shadowing lights.
        void readSlotOverflow(GpuScene& scene);
        /// Reports the frame's world points and those lost.
        void readPointTally(GpuScene& scene);

        /// Room maps beside the cube atlases; zero frees them.
        void resizeWorldRooms(std::uint32_t layers, std::uint32_t fineLayers);

        /// The fog volume at the setting's size.
        void resizeFog(const std::array<std::uint32_t, 3>& size);
        /// The layer light volume, once; before set 3 binds.
        void createLayerLight();
        /// The light image reads as dark until filled.
        void prepareFogLight();
        /// The bounce image reads as dark until filled.
        void prepareBounce();
        /// The share image holds no records until filled.
        void prepareWorldSoft();
        /// Fresh slot shares take the layout draws bind.
        void prepareSlotShares();

        /// Set 2 carries the cascades and the fog.
        /// @param swept The fill reads the layer light's cascade share.
        void bindFog(bool lights, bool swept);

        /// Reports the cap tally this slot counted.
        void readFogTally(GpuScene& scene);

        /// Compiles the lit fill under the current defines.
        void rebuildFogFill(GpuScene& scene);
        /// Compiles the layer light pass likewise.
        void rebuildLayerLight(GpuScene& scene);
        /// Installs a built pass, retiring the one it replaces.
        void installStage(Stage stage, VkPipeline built);

        /// A first-use compute pass a helper thread compiles.
        struct ComputeJob
        {
            /// StageCount stands for the reason variant.
            Stage mStage = StageCount;
            std::string mPath;
            std::string mSource;
            const char* mName = nullptr;
            std::optional<VkPipeline> mBuilt;
        };
        /// Lists the stale first-use passes prepareCompute would build.
        void planCompute(GpuScene& scene, VkSampleCountFlagBits samples);
        /// Installs helper-built passes; false while they still compile.
        bool finishCompute(bool wait);
        /// Records the noise's one upload.
        void uploadFogNoise();
        /// Records changed cloud cover.
        void uploadCloudCover();

        /// Set 2 of a dispatch or draw, pushed or allocated.
        void bindPassWrites(
            std::span<VkWriteDescriptorSet> writes, VkPipelineBindPoint point = VK_PIPELINE_BIND_POINT_COMPUTE);

        void prepareImages();
        /// Zeroes a pyramid this frame does not build.
        void clearPyramid();

        bool dispatch(
            Stage stage, const void* params, std::size_t bytes, std::uint32_t x, std::uint32_t y, std::uint32_t z = 1);
        /// Groups come from the arena's first three words.
        bool dispatchIndirect(Stage stage, const void* params, std::size_t bytes, const Arena& groups);

        /// The depth reader for this count, built on first use.
        Stage depthStage(GpuScene& scene, Stage stage, VkSampleCountFlagBits samples);
        Stage planDepth(GpuScene& scene, Stage stage, VkSampleCountFlagBits samples, std::vector<ComputeJob>& jobs);

        /// Grows the cluster buffers and uploads lights.
        void uploadClusters(const ClusterState& cluster);

        /// Builds the boxes when needed, then culls.
        void cullClusters(const ClusterState& cluster);

        /// Culls the reflection's own lights into the main view's boxes.
        void cullReflectionLights(const ClusterState& cluster, std::uint32_t view);

        /// A sun cascade view and what its receiver test needs.
        struct SunCaster
        {
            std::uint32_t mView = 0;
            std::uint32_t mCascade = 0;
            osg::Vec3d mOrigin;
            osg::Matrixd mClip;
            /// The cascade's depth axis, toward the receivers.
            osg::Vec3d mLight;
            float mTexels = 0;
        };

        /// Sun cascades test their casters against view zero's pyramid.
        void flagReceivers(
            std::vector<GpuView>& views, std::span<const SunCaster> casters, const osg::Vec3d& origin) const;

        /// Runs one blob and wave step like the classic path.
        void simulateRipples();

        /// Creates both images zeroed and writes both sets.
        void createRipples();

        /// Records the queued horizon tiles and fades.
        void uploadHorizon();

        /// The first cluster past the cap depth.
        static std::uint32_t firstCapped(const ClusterState& cluster);

        /// Copy slots the capped clusters may fill.
        static std::uint32_t fadedCopies(const ClusterState& cluster);

        /// Textures sharing an image and sampler share a slot.
        SlotKey slotKey(const osg::Texture& texture, const osg::Sampler& sampler) const;

        /// Takes a set 1 slot.
        Slot& acquire(const SlotKey& key, const std::shared_ptr<Terrain::CompositeMap>& composite = {});

        void dropSlot(const SlotKey& key);

        void setMaterial(PendingMaterial& material);

        void renderComposites(GpuScene& scene);

        void retireMaterial(PendingRetire&& retired);

        /// Runs what the timeline passed.
        void pollRetired(GpuScene& scene);

        std::uint64_t pending() const;

        void readCounts(std::vector<std::uint32_t>& counts);

        /// Publishes the sun ratio this slot measured.
        void readSun(GpuScene& scene);

        /// Publishes the frame's device numbers.
        void publish(GpuScene& scene);

        /// @note The caller holds the scene mutex.
        void publishCounts(const GpuScene& scene);

        /// Replaces a host readback; false leaves it empty.
        bool growReadback(Vulkan::BufferHandle& read, VkDeviceSize bytes, std::string_view name);

        void copyCounts(std::uint32_t views);
        void copyPyramid();
        void copySlotGrid();

        /// @note Null when the source or the device refuses it.
        VkPipeline buildCompute(GpuScene& scene, const std::string& path,
            const Shader::ShaderManager::DefineMap& defines, const char* name);
        VkPipeline compileCompute(
            GpuScene& scene, const std::string& path, const std::string& source, const char* name);
        /// No value when the SPIR-V failed; touches no Vk state.
        std::optional<VkPipeline> createCompute(
            GpuScene& scene, const std::string& path, const std::string& source, const char* name) const;

        void buildFixed(GpuScene& scene);
        void planFixed(GpuScene& scene, std::vector<ComputeJob>& jobs);
        /// Lists the stage unless its source is built.
        void planFixedStage(GpuScene& scene, Stage stage, const std::string& path,
            const Shader::ShaderManager::DefineMap& defines, std::vector<ComputeJob>& jobs);
        /// Compiles on parallel threads, then installs in order.
        void buildFixedJobs(GpuScene& scene, std::vector<ComputeJob>& jobs);

        /// Builds the reason variant once; false without it.
        bool buildReasons(GpuScene& scene);

        /// Runs the reason variant; false when it did not.
        bool cullReasons(
            const void* params, std::size_t bytes, std::uint32_t instances, std::uint32_t groups, std::uint32_t views);

        /// Copies what a capture or a trace reads back.
        void copyReasons(std::uint32_t instances, std::uint32_t views);

        /// Cull parameters around the frame's buffer layout.
        CullParams cullParams(CullPass pass, std::uint32_t instances, std::uint32_t chunks, std::uint32_t views,
            std::uint32_t ordered) const;

        /// Command parameters around the frame's buffer layout.
        GpuRecords::CommandParams commandParams(
            std::uint32_t views, std::uint32_t instances, std::uint32_t ordered, std::int32_t splitPass) const;

        /// Copies the reason rows and the static commands back.
        void copyCapture(std::uint32_t instances, std::uint32_t views);

        void copyTrace(std::uint32_t instances);

        const Clockwork::SceneDevice mDevice;
        VkDeviceSize mStorageLimit = 0;
        VkDeviceSize mStorageAlignment = 16;
        /// Box cap for one sun caster's shadow sweep.
        std::uint32_t mSweepSegments = 2;

        Arena mVertex;
        Arena mIndex;
        Arena mInstance;
        Arena mBatch;
        Arena mMaterial;
        Arena mOcclusion;
        Arena mSkinSource;
        Arena mOrder;
        Arena mStreamWork;
        std::array<Arena, Vulkan::sFramesInFlight> mOrderedStreams;
        std::vector<PreparedRange> mBlendRanges;
        bool mBlendPrepared = false;
        unsigned int mBlendFrame = 0;
        std::uint32_t mStreamRanges = 0;
        std::uint32_t mStreamRecords = 0;
        VkDeviceSize mStreamBytes = 0;
        Arena mSkinGroup;
        Arena mSkinRange;
        Arena mSkinInfluence;
        Arena mSkinTask;
        Arena mSkinMatrix;
        Arena mRigRecord;
        Arena mRigBone;
        Arena mPoseTask;
        Arena mPoseSource;
        bool mParticleDriverStopped = false;
        Arena mParticles;
        std::shared_ptr<ParticleStorage::Budget> mParticleBudget = std::make_shared<ParticleStorage::Budget>();
        std::vector<std::shared_ptr<ParticleStorage>> mParticlePending;
        Arena mParticleSteps;
        Arena mParticleViews;
        /// One render's inputs to the view stage.
        struct ParticleTask
        {
            VkDeviceAddress mStates = 0;
            VkDeviceAddress mView = 0;
            VkDeviceAddress mSlots = 0;
            std::uint32_t mCapacity = 0;
            std::uint32_t mQuadBase = 0;
            std::uint32_t mFirstGroup = 0;
            std::uint32_t mGroups = 0;
        };
        static_assert(sizeof(ParticleTask) == 40);
        /// Streams views and tasks, then expands every render at once.
        void expandParticleViews(std::span<const SceneUtil::ParticleView> views, std::span<ParticleTask> tasks);
        Arena mParticleBounds;
        struct ParticleBound
        {
            SceneUtil::ParticleSystem* mSystem = nullptr;
            std::shared_ptr<ParticleStorage> mStorage;
            std::uint64_t mEnd = 0;
            std::uint64_t mBirths = 0;
        };
        struct ParticleFeedback
        {
            Arena mReadback;
            std::vector<ParticleBound> mRecords;
            std::uint64_t mValue = 0;
        };
        std::array<ParticleFeedback, Vulkan::sFramesInFlight> mParticleFeedback;
        std::vector<ParticleBound> mParticleBoundsRecorded;
        std::optional<std::size_t> mParticleBoundsSlot;
        Arena mRay;
        Arena mRayTask;
        Arena mHit;
        Arena mCount;
        Arena mVisible;
        Arena mCommand;
        Arena mBucketSpan;
        /// Depth-sorted buckets' spans and their batches.
        Arena mDepthSpan;
        Arena mDepthBatch;
        Arena mView;
        Arena mUniform;
        std::array<Arena, Vulkan::sFramesInFlight> mSurfaceRegions;
        /// Glowing patches the voxel injection reads, per frame.
        std::array<Arena, Vulkan::sFramesInFlight> mGlowRegions;
        /// The particle points' dispatch, count and records.
        Arena mGlowPoints;
        std::array<std::shared_ptr<const Clockwork::SurfaceGrid>, Vulkan::sFramesInFlight> mSurfaceGrids;
        Arena mBucket;
        Arena mDynamicInstance;
        Arena mDynamicVisible;
        Arena mDynamicCommand;
        Arena mActorTopology;
        Arena mLightMask;
        Arena mLocalSlot;
        Arena mCluster;
        Arena mPointLight;
        Arena mLightGrid;
        Arena mClusterIndex;
        Arena mLightCounter;
        Arena mSlotGrid;
        Arena mCapsuleGrid;
        /// An empty record, then one per main view cluster.
        Arena mClusterBound;
        /// The cubes' surfaces as voxels, rebuilt each frame.
        Arena mVoxelOccupancy;
        Arena mVoxelLight;
        /// Surface colours casters leave at bounce samples.
        Arena mGiAlbedo;
        bool mAlbedoFresh = false;
        /// The bound pass's indirect dispatch and tile list.
        Arena mBoundWork;
        VkDeviceSize mBoundHead = 0;

        /// What the reflection view lights with.
        struct ReflectionLights
        {
            Arena mPointLight;
            Arena mLightGrid;
            Arena mClusterIndex;
            Arena mLightCounter;
            VkDeviceSize mPointLightBytes = 0;
            /// The dispatched view whose masks it reads.
            std::uint32_t mView = 0;
            bool mReady = false;
        };
        ReflectionLights mReflectionLights;
        /// One per on-demand slice: its camera and view.
        struct ViewSlice
        {
            const osg::Camera* mCamera = nullptr;
            std::uint32_t mView = 0;
        };
        std::vector<ViewSlice> mViewSlices;
        std::vector<ReflectionLights> mViewLights;
        bool mDroppedSlices = false;

        /// Culls one view's lights into its own grid.
        void cullViewLights(const ClusterState& cluster, std::uint32_t view, ReflectionLights& target,
            std::size_t drawView, const char* name, const char* scope);
        std::array<Arena, Vulkan::sFramesInFlight> mMutableVertices;
        std::array<Arena, Vulkan::sFramesInFlight> mMutableIndices;
        std::size_t mMutableSlot = 0;
        /// View groups rotate placement buffers.
        std::array<Arena, 4> mPlacements;
        unsigned int mPlacementIndex = 0;

        std::array<Readback, Vulkan::sFramesInFlight> mReadback;
        /// Visible and total sun samples, per frame slot.
        std::array<Arena, Vulkan::sFramesInFlight> mSunCounts;
        std::array<bool, Vulkan::sFramesInFlight> mSunMeasured{};
        /// Fog cells past the light cap, per frame slot.
        std::array<Arena, Vulkan::sFramesInFlight> mFogTally;
        /// The fill counts on the device, then copies.
        std::array<Arena, Vulkan::sFramesInFlight> mFogCount;
        std::array<std::optional<unsigned int>, Vulkan::sFramesInFlight> mFogTallied{};

        /// The pyramid levels a capture asked for.
        struct PyramidRead : Vulkan::BufferHandle
        {
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            std::uint32_t mLevels = 0;
            bool mPending = false;
        };
        PyramidRead mPyramidRead;

        struct SlotGridRead : Vulkan::BufferHandle
        {
            std::uint32_t mWords = 0;
            bool mPending = false;
        };
        SlotGridRead mSlotGridRead;
        std::atomic<bool> mWantSlotGrid{ false };

        /// What the cull's capture variant wrote.
        struct CaptureRead : Vulkan::BufferHandle
        {
            std::uint32_t mInstances = 0;
            std::uint32_t mViews = 0;
            /// Static commands copied after the rows.
            std::uint32_t mCommands = 0;
            /// Cull inputs copied after the commands.
            std::uint32_t mBatches = 0;
            bool mInputs = false;
            bool mPending = false;
        };
        CaptureRead mCaptureRead;

        /// What a captured frame's reason pass read.
        struct CullInputs
        {
            std::vector<std::byte> mParams;
            std::vector<GpuView> mViews;
            std::vector<GpuPlacement> mPlacements;
            std::vector<std::byte> mInstances;
            std::vector<std::byte> mOcclusion;
            std::vector<std::byte> mBatches;
        };
        /// The record thread stages it; readTables publishes.
        CullInputs mCullStaged;
        CullInputs mCullTable;

        /// The main view's reasons a trace reads, per frame slot.
        struct TraceRead : Vulkan::BufferHandle
        {
            std::uint32_t mInstances = 0;
            unsigned int mFrame = 0;
            bool mPending = false;
        };
        std::array<TraceRead, Vulkan::sFramesInFlight> mTraceReads;
        bool mTracing = false;
        unsigned int mTracedFrame = 0;

        /// A captured frame's draws, per view.
        struct DrawCapture
        {
            /// A draw-indirect command's five words.
            using CommandWords = std::array<std::uint32_t, 5>;
            /// One dynamic instance the view's cull kept.
            struct Input
            {
                std::string mName;
                osg::Vec3f mCentre;
                float mRadius = 0.f;
                float mFade = 1.f;
                Id mMesh = sInvalid;
                Id mBucket = sInvalid;
                Id mMaterial = sInvalid;
                std::uint32_t mGeneration = 0;
                std::uint32_t mFadeGroup = 0;
                std::uint32_t mPoseCount = 0;
                GpuKind mKind = GpuKind::Transform;
                GpuProducer mProducer = GpuProducer::Object;
            };
            struct Command
            {
                CommandWords mCommand{};
                Id mBucket = sInvalid;
                DrawSource mSource = DrawSource::Dynamic;
                bool mOrdered = false;
            };
            std::vector<std::vector<Input>> mInputs;
            std::vector<std::vector<Command>> mCommands;
            /// Records the dynamic commands index.
            std::vector<GpuInstance> mInstances;
            /// Every region the static commands fill.
            std::vector<CommandWords> mStatic;
            std::uint32_t mStride = 0;
            std::uint32_t mSplitCommand = 0;
            std::uint32_t mSeedCommand = 0;
            std::uint32_t mSeedView = 0;
            bool mSeeded = false;
            std::uint32_t mStreamRanges = 0;
            std::uint32_t mStreamRecords = 0;
            VkDeviceSize mStreamBytes = 0;
        };
        /// The record thread stages it; readTables publishes.
        DrawCapture mDrawStaged;
        DrawCapture mDrawTable;
        bool mTablesFrame = false;

        void stageDraws(const std::vector<std::vector<DynamicInstance>>& dynamics,
            const std::vector<GpuInstance>& instances, std::span<const std::byte> commands,
            const std::vector<std::vector<OrderedItem>>& ordered);
        std::size_t mSlotIndex = 0;
        bool mTerrainPairReady = false;
        float mTerrainFadeTime = 0.f;

        std::array<VkPipeline, StageCount> mPipelines{};
        std::array<bool, StageCount> mRunnable{};
        std::array<bool, StageCount> mBuildTried{};
        std::array<std::string, StageCount> mComputeSources;
        std::array<std::uint64_t, StageCount - StageDownsampleSamples> mDepthGenerations{};
        std::uint64_t mFixedGeneration = std::numeric_limits<std::uint64_t>::max();
        std::unique_ptr<Clockwork::PipelineTable> mGraphics;
        using TwinKey = std::tuple<const osg::Program*, bool, bool, bool, bool, FadePhase, std::uint16_t, bool, bool>;
        using TwinMap = std::map<TwinKey, std::shared_ptr<const Shader::SpirvProgram>>;
        /// The state defines a twin key compiles with.
        static Shader::ShaderManager::DefineMap twinDefines(const TwinKey& key);
        TwinMap mTwins;
        /// A twin compiling on a worker.
        struct TwinJob
        {
            std::mutex mMutex;
            std::shared_ptr<const Shader::SpirvProgram> mProgram;
            std::exception_ptr mError;
            /// The define generation before the compile began.
            std::uint64_t mGeneration = 0;
            bool mDone = false;
        };
        /// Null until the worker's compile is done.
        std::shared_ptr<const Shader::SpirvProgram> postTwin(
            GpuScene& scene, const osg::Program& program, const TwinKey& key);
        std::map<TwinKey, std::shared_ptr<TwinJob>> mTwinJobs;
        /// Frames that present no game post missing twins.
        bool mPostTwins = false;
        /// Twin lookups that found a posted compile running.
        std::size_t mTwinWaits = 0;
        /// Buckets whose layer kind waits for a twin.
        std::vector<Id> mLayerRetry;
        /// Twins of a newer define generation, from a worker.
        struct TwinRebuild
        {
            std::mutex mMutex;
            std::uint64_t mGeneration = 0;
            /// Twins still compiling on workers.
            std::size_t mLeft = 0;
            std::exception_ptr mError;
            TwinMap mTwins;
            /// Pipelines the rebuilt twins still wait for.
            std::vector<std::pair<Clockwork::PipelineKey, std::shared_ptr<const Shader::SpirvProgram>>> mWaiting;
            bool mRequested = false;
        };
        std::shared_ptr<TwinRebuild> mRebuild;
        /// The other GI state, built ahead so its slider switches fast.
        std::shared_ptr<TwinRebuild> mFlip;
        Shader::ShaderManager::DefineMap mFlipDefines;
        /// Generation, twins and pipelines the last flip covered.
        std::tuple<std::uint64_t, std::size_t, std::size_t> mFlipCovered{};
        /// The other GI state's programs; captures leave them out.
        std::unordered_set<std::shared_ptr<const Shader::SpirvProgram>> mFlipPrograms;
        void prepareFlip(GpuScene& scene, std::uint64_t generation);
        /// Deferred draws that found no pipeline.
        std::size_t mMissed = 0;
        /// The twin and key one range draws with.
        struct RangeKey
        {
            std::shared_ptr<const Shader::SpirvProgram> mProgram;
            Clockwork::PipelineKey mKey;
            /// The pass's winding, flipped by the bucket's.
            bool mClockwise = false;
            bool mSwapHoles = false;
        };
        static bool streamKey(const RangeKey& key);
        enum class RangeVerdict
        {
            Draw,
            /// The pass leaves the range out.
            Skip,
            /// The range's program has no twin.
            NoTwin,
        };
        RangeVerdict rangeKey(GpuScene& scene, const Clockwork::DrawPass& pass, const PreparedRange& range,
            const osg::Program* depthProgram, bool prepassed, std::uint16_t layer, RangeKey& out);
        /// Adds the range's key for each source draws use.
        RangeVerdict sourceKeys(GpuScene& scene, const Clockwork::DrawPass& pass, PreparedRange range,
            const osg::Program* depthProgram, bool prepassed, std::uint16_t layer, std::vector<RangeKey>& keys);
        /// The main view's word on a bucket's pipelines.
        enum class Readiness : std::uint8_t
        {
            Held,
            /// Held; every key so far exists.
            Seen,
            /// Held; a key is missing.
            Missed,
            Ready,
        };
        /// True when the main view draws the bucket.
        bool admit(Id bucket, VkPipeline pipeline, const RangeKey& key);
        /// The keys the profile's passes draw the bucket with.
        bool profileKeys(GpuScene& scene, const Bucket& bucket, const Clockwork::PassProfile& profile,
            std::uint16_t layer, std::vector<RangeKey>& keys, const osg::Program* postDepth = nullptr);
        /// Programs every bucket of a preparation call uses.
        struct MaterialPrograms
        {
            osg::ref_ptr<osg::Program> mRoof;
            osg::ref_ptr<osg::Program> mPostDepth;
        };
        bool materialKeys(GpuScene& scene, const Bucket& bucket, const Clockwork::PassProfile& profile,
            VkFormat sampledDepth, bool sky, bool water, const MaterialPrograms& programs, std::vector<RangeKey>& keys);
        /// Adds each particle key's effect twin from first on.
        static void addCornerKeys(std::vector<RangeKey>& keys, std::size_t first);
        Clockwork::PassProfile mProfile;
        /// Every captured bucket's keys cover this profile.
        Clockwork::PassProfile mPreparedProfile;
        std::vector<Readiness> mReadiness;
        /// One when a hold skipped a draw, two once born.
        std::vector<std::uint8_t> mHeldFade;
        /// Buckets the main view held this frame.
        std::vector<Id> mHeldTouched;
        /// Buckets whose profile keys are building.
        std::vector<Id> mPending;
        /// Keys a held bucket found missing.
        std::unordered_map<Id, std::vector<RangeKey>> mNeeds;
        /// Reused bucket ids the next settle starts over.
        std::vector<Id> mRecycled;
        /// Main view commands held.
        std::uint32_t mHeldCommands = 0;
        /// Misses on ready buckets.
        std::uint32_t mHeldLate = 0;
        /// Ranges other views held.
        std::uint32_t mHeldViews = 0;
        std::map<const Shader::SpirvProgram*, Clockwork::BlockLayout> mBlocks;
        std::map<std::pair<const Shader::SpirvProgram*, std::uint32_t>, bool> mReads;
        std::map<const Shader::SpirvProgram*, bool> mProbeDepth;
        /// The define generation the twins compiled under.
        std::uint64_t mTwinGeneration = 0;
        std::array<VkDescriptorSet, sDrawViews> mFrameSets{};
        std::array<VkDescriptorSet, sDrawViews> mDynamicSets{};
        Vulkan::ImageHandle mPyramid;
        /// Holds zeros, not a built pyramid.
        bool mPyramidClear = false;
        /// Not yet in a sampled layout.
        bool mPyramidFresh = false;
        /// The placeholders keep their first clear.
        bool mPlaceholdersReady = false;
        /// Occlusion with its depth, then the blur.
        Vulkan::ImageHandle mAmbient;
        Vulkan::ImageHandle mAmbientBlur;
        /// What a pass without occlusion reads.
        Vulkan::ImageHandle mAmbientWhite;
        VkSampler mAmbientSampler = VK_NULL_HANDLE;
        /// Depth size over the world shares', two or more.
        std::uint32_t mSoftDivisor = 2;
        /// Depth size over the slot shares'.
        std::uint32_t mSlotDivisor = 1;
        /// The setting, then this frame's pass.
        bool mAmbientWanted = false;
        bool mAmbientReady = false;
        /// The occlusion source carries the sun contact share.
        bool mSunContact = false;
        /// The occlusion pass reads the clustered lights.
        bool mPointContact = false;
        float mAmbientStrength = 0.f;
        /// Falloff cap, relief depth and backlit foliage amount.
        osg::Vec3f mMaterialValues{ 4.f, 0.f, 0.f };
        /// Light and depth per cell, then summed.
        Vulkan::ImageHandle mFogScatter;
        Vulkan::ImageHandle mFogVolume;
        /// Local light per cell, summed in place.
        Vulkan::ImageHandle mFogLight;
        /// That light spread across the view, a cell per four.
        Vulkan::ImageHandle mFogSpread;
        /// What a pass without the volume reads.
        Vulkan::ImageHandle mFogPlaceholder;
        /// Tiling noise the wisps read, uploaded once.
        Vulkan::ImageHandle mFogNoise;
        VkSampler mFogNoiseSampler = VK_NULL_HANDLE;
        bool mFogNoiseFresh = false;
        /// The sky's cloud cover, and what it last held.
        Vulkan::ImageHandle mCloudCover;
        VkSampler mCloudSampler = VK_NULL_HANDLE;
        std::shared_ptr<const Clockwork::CloudTexels> mCloudTexels;
        std::shared_ptr<const Clockwork::CloudTexels> mCloudShown;
        bool mCloudFresh = true;
        /// What the water reads without a ripple simulation.
        Vulkan::ImageHandle mRipplePlaceholder;
        /// The simulation state; the water samples the first.
        std::array<Vulkan::ImageHandle, 2> mRipples;
        /// Set 3 per dispatch: one image read, the other written.
        VkDescriptorPool mRipplePool = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, 2> mRippleSets{};
        VkSampler mRippleSampler = VK_NULL_HANDLE;
        Clockwork::RippleStep mRippleStep;
        bool mRippleWanted = false;
        /// The setting and its quality level.
        bool mFogWanted = false;
        std::size_t mFogLevel = 1;
        /// Local lights scatter; the image clears once.
        bool mFogLightWanted = false;
        /// Glow size, energy ratio and kernel shape.
        float mFogGlow = 1.f;
        float mFogGlowMean = 1.f;
        float mFogGlowShape;
        /// The player's own light's glow share in first person.
        float mFogFirstPerson = 1.f;
        bool mFogMeshlessShadows = true;
        bool mFogLightFresh = false;
        /// The define generation the lit fill compiled under.
        std::uint64_t mFogFillGeneration = std::numeric_limits<std::uint64_t>::max();
        /// Cells the images hold, then this frame's fill.
        std::array<std::uint32_t, 3> mFogSize{};
        bool mFogReady = false;
        /// Sun and sky shares per cell for layered surfaces.
        Vulkan::ImageHandle mLayerLight;
        std::uint64_t mLayerLightGeneration = std::numeric_limits<std::uint64_t>::max();
        /// The frame driver builds it; this frame's draws read it.
        bool mLayerLightDriven = false;
        bool mLayerLightPlanned = false;
        /// Classic shadows and weather read no layer light.
        bool mLayerLightRead = true;
        /// The frame whose layer light the fog fill reads.
        std::optional<unsigned int> mLayerLightFrame;
        /// One storage view per pyramid level.
        std::vector<VkImageView> mPyramidViews;
        /// Set 3, written when the pyramid resizes.
        VkDescriptorPool mLevelPool = VK_NULL_HANDLE;
        VkDescriptorSet mLevelSet = VK_NULL_HANDLE;
        VkSampler mPyramidSampler = VK_NULL_HANDLE;
        VkSampler mOrthoSampler = VK_NULL_HANDLE;
        VkSampler mSkySampler = VK_NULL_HANDLE;
        VkImageView mSkyView = VK_NULL_HANDLE;
        Vulkan::ImageHandle mShadowMap;
        VkSampler mShadowSampler = VK_NULL_HANDLE;
        VkSampler mCascadeSampler = VK_NULL_HANDLE;
        Vulkan::ImageHandle mLocalPlaceholder;
        VkImageView mLocalAtlas = VK_NULL_HANDLE;
        VkImageView mWorldAtlas = VK_NULL_HANDLE;
        VkImageView mWorldFine = VK_NULL_HANDLE;
        bool mWorldWanted = false;
        Vulkan::ImageHandle mWorldBounds;
        VkImage mWorldBoundsSource = VK_NULL_HANDLE;
        unsigned int mWorldBoundsFrame = 0;
        bool mWorldBoundsFresh = true;
        bool mWorldBoundsReady = false;
        /// Each cube's room reach, coarse then fine.
        Vulkan::ImageHandle mWorldRoom;
        Vulkan::ImageHandle mWorldFineRoom;
        /// Maps just made hold no cube yet.
        bool mWorldRoomsFresh = false;
        struct Receiver
        {
            osg::BoundingBoxf mBounds;
            std::vector<PreparedRange> mRanges;
            std::array<std::uint32_t, 4> mBox{};
        };
        std::vector<Receiver> mReceivers;
        osg::Matrixd mReceiverSpace;
        Arena mActorBounce;
        void prepareReceivers();

        /// Point light bounce at quarter resolution, dark until filled.
        Vulkan::ImageHandle mBounce;
        bool mBounceFresh = false;
        /// The voxel trace before its blur, with the grid only.
        Vulkan::ImageHandle mBounceRays;
        Vulkan::ImageHandle mBounceSwap;
        /// The frame's world points: table slots, then the list's cap.
        Arena mBouncePoints;
        std::uint32_t mPointSlots = 0;
        std::uint32_t mPointCap = 0;
        /// Listed and lost points per frame slot.
        std::array<Arena, Vulkan::sFramesInFlight> mPointTally;
        std::array<std::optional<unsigned int>, Vulkan::sFramesInFlight> mPointCounted{};
        bool mPointWarned = false;
        /// The define generation and samples the bounce pass built under.
        std::uint64_t mBounceGeneration = std::numeric_limits<std::uint64_t>::max();
        VkSampleCountFlagBits mBounceSamples = VK_SAMPLE_COUNT_1_BIT;
        /// World shadow shares at half resolution, raw then blurred.
        Vulkan::ImageHandle mWorldSoft;
        Vulkan::ImageHandle mWorldSoftBlur;
        bool mWorldSoftFresh = false;
        /// Other views read no shares and no bounce.
        Vulkan::ImageHandle mWorldSoftPlaceholder;
        std::uint64_t mWorldSoftGeneration = std::numeric_limits<std::uint64_t>::max();
        VkSampleCountFlagBits mWorldSoftSamples = VK_SAMPLE_COUNT_1_BIT;
        /// Actor slot shares per light, then extended reach.
        Vulkan::ImageHandle mSlotShares;
        Vulkan::ImageHandle mSlotExtra;
        bool mSlotSharesFresh = false;
        std::uint64_t mSlotShadeGeneration = std::numeric_limits<std::uint64_t>::max();
        VkSampleCountFlagBits mSlotShadeSamples = VK_SAMPLE_COUNT_1_BIT;
        /// Pixels past six shadowing lights, per frame slot.
        std::array<Arena, Vulkan::sFramesInFlight> mSlotOverflow;
        /// The pass counts on the device, then copies.
        std::array<Arena, Vulkan::sFramesInFlight> mSlotOverflowCount;
        std::array<std::optional<unsigned int>, Vulkan::sFramesInFlight> mSlotCounted{};
        /// Cascade depth the soft receiver searches.
        std::array<VkImageView, Vulkan::Bindings::sShadowCascades> mCascadeDepth{};
        std::array<VkImageView, Vulkan::Bindings::sShadowCascades> mCascadeBlockers{};
        bool mBlockerColour = false;
        VkImageView mFarDepth = VK_NULL_HANDLE;
        VkImageView mFarPrevious = VK_NULL_HANDLE;
        float mCascadeDistance = std::numeric_limits<float>::max();
        float mCascadeNormalOffset = 0.f;
        float mCascadeSoftness = 0.f;
        /// Sunlit surfaces enter the voxels.
        bool mSunBounce = false;
        /// Frames whose sun rays reached the voxels.
        std::uint32_t mSunRayFrames = 0;
        /// gpuscene_voxelinject.comp's glowing patch; w holds flux.
        struct GlowRecord
        {
            float mCentre[4];
            float mAcross[4];
            float mAlong[4];
            float mNormal[4];
        };
        /// The frame the glowing patches below belong to.
        unsigned int mGlowFrame = std::numeric_limits<unsigned int>::max();
        /// Glowing patches near the main view's eye.
        std::vector<GlowRecord> mGlow;
        /// Patches the last voxel injection read.
        std::uint32_t mGlowInjected = 0;
        /// gpuscene_voxelinject.comp's glowing particle system.
        struct EmitterTask
        {
            VkDeviceAddress mStates = 0;
            std::uint32_t mCapacity = 0;
            std::uint32_t mFirstGroup = 0;
            /// Rows of the world transform.
            float mWorld[3][4] = {};
            /// Colour where drawn; w turns size into lit half extent.
            float mGlow[4] = {};
        };
        static_assert(sizeof(EmitterTask) == 80);
        /// Glowing particle systems near the main view's eye.
        std::vector<EmitterTask> mEmitters;
        std::vector<std::shared_ptr<ParticleStorage>> mEmitterStorage;
        std::uint32_t mEmitterGroups = 0;
        /// The GI sun map, its receiver space and sun.
        VkImageView mGiSun = VK_NULL_HANDLE;
        osg::Matrixf mGiSpace;
        osg::Vec3f mGiToSun;
        std::uint32_t mGiAlbedoHalf = 0;
        osg::Vec2f mGiEyeRays;
        /// The replaced map while sun rays glide off it.
        VkImageView mGiOld = VK_NULL_HANDLE;
        osg::Matrixf mGiOldSpace;
        osg::Vec3f mGiOldToSun;
        osg::Vec2f mGiOldEyeRays;
        float mGiShare = 1.f;
        /// Layer zero alone, for the blocker peel.
        VkImageView mLocalCaster = VK_NULL_HANDLE;
        bool mSetStale = true;

        /// Distant terrain angles, their fades, and queued uploads.
        struct Horizon
        {
            Vulkan::ImageHandle mAngles;
            Vulkan::ImageHandle mFades;
            Vulkan::ImageHandle mReaches;
            Vulkan::ImageHandle mGround;
            VkSampler mSampler = VK_NULL_HANDLE;
            std::uint32_t mCells = 0;
            std::uint32_t mSamples = 0;
            std::uint32_t mDirections = 0;
            std::vector<Clockwork::HorizonTile> mTiles;
            std::vector<std::uint8_t> mReady;
        };
        Horizon mHorizon;

        std::map<SlotKey, Slot> mSlots;
        /// The live slot holding each image and sampler.
        std::map<std::pair<const osg::Image*, const osg::Sampler*>, SlotKey> mImageKeys;
        std::vector<std::array<std::optional<SlotKey>, sSlotCount>> mMaterialSlots;
        std::vector<std::size_t> mMaterialPendingLast;
        std::vector<std::size_t> mRigPendingLast;
        std::vector<Retired> mRetired;
        /// Finished retirements, destroyed a share per frame.
        Misc::SpreadRelease<PendingRetire> mReleases{ 8, 32 };
        std::vector<PendingComposite> mComposites;
        std::array<std::shared_ptr<const Shader::SpirvProgram>, 2> mCompositePrograms;
        std::uint32_t mCompositeSkipped = 0;
        bool mCompositePrepared = false;

        std::uint32_t mBatchCount = 0;
        std::uint32_t mSlotCount = 0;
        std::uint32_t mCommandCount = 0;
        std::uint32_t mVisibilityOffset = 0;
        /// Where the cull's occlusion counters sit.
        std::uint32_t mOcclusionOffset = 0;
        /// Where a captured frame's rows sit; zero is dormant.
        std::uint32_t mCaptureOffset = 0;
        VkPipeline mReasonPipeline = VK_NULL_HANDLE;
        bool mReasonFailed = false;
        /// Preparation compiles first-use passes on a helper thread.
        std::atomic<bool> mComputeAsync{ false };
        std::atomic<bool> mComputeBusy{ false };
        std::vector<ComputeJob> mComputeJobs;
        std::future<void> mComputeBuilt;
        bool mWantLightTable = false;
        std::uint32_t mOrderedVisible = 0;
        std::uint32_t mOrderedCommand = 0;
        /// Commands for what the seed missed.
        std::uint32_t mSplitCommand = 0;
        /// The seed's share of each split command, after the resolve.
        std::uint32_t mSeedCommand = 0;
        /// Draw counts per bucket: the split row, then views.
        std::uint32_t mGateCommand = 0;
        std::uint32_t mBucketCount = 0;
        /// Each view's live static commands, in order.
        std::uint32_t mCompactCommand = 0;
        /// Each view's fading counts, after the steady ones.
        std::uint32_t mFadeCountOffset = 0;
        /// Fading statics' commands per split view.
        std::uint32_t mFadeCommand = 0;
        /// Their live commands, packed per bucket.
        std::uint32_t mFadeCompact = 0;
        /// Fade draw counts per view and bucket.
        std::uint32_t mFadeGate = 0;
        /// The reflection's slab commands, then their packed copies.
        std::uint32_t mSlabCommand = 0;
        std::uint32_t mSlabCompact = 0;
        /// Slab draw counts per slab and bucket.
        std::uint32_t mSlabGate = 0;
        /// Each slab command's depth key, as words.
        std::uint32_t mSlabKey = 0;
        /// Slab-sorted instances, one slot range wide.
        std::uint32_t mSlabVisible = 0;
        /// The view drawing slabs this frame, if any.
        std::uint32_t mSlabView = ~0u;
        /// The slab commands and packed copies match this frame's cull.
        bool mSlabsSorted = false;
        bool mSlabsPacked = false;
        std::uint32_t mDepthBucketCount = 0;
        std::uint32_t mDepthBatchCount = 0;
        std::uint32_t mDepthCommandCount = 0;
        /// The slab view's nearest slab depth and slabs per octave.
        float mSlabNear = 1.f;
        float mSlabScale = 1.f;
        /// The slab view's depth axis, as prepareChunks takes it.
        osg::Vec4f mSlabAxis;
        /// A depth-sorted bucket's slab draw count.
        std::uint32_t slabGate(std::uint32_t slab, Id depthIndex) const
        {
            return depthIndex < mDepthBucketCount ? mSlabGate + slab * mDepthBucketCount + depthIndex : sInvalid;
        }
        /// The slab keys' device address.
        VkDeviceAddress slabKeys() const
        {
            return mCommand.mAddress + VkDeviceAddress{ mSlabKey } * sizeof(GpuCommand);
        }
        /// The device can sort and pack slabs.
        bool slabsReady() const { return mPacks && mRunnable[StageSlabs] && mRunnable[StageSlabPack]; }
        /// Views drawing fading statics apart, by index.
        std::uint64_t mSplitViews = 0;
        bool splits(std::uint32_t view) const { return view < 64 && ((mSplitViews >> view) & 1) != 0; }
        /// The device packs live commands for counted draws.
        bool mPacks = false;
        /// The packed copies match the latest commands.
        bool mPackCurrent = false;
        /// The view the pack leaves whole; counted frames swap tallies.
        std::uint32_t mPackMainView = ~0u;
        /// A bucket's draw count; row zero holds the split's.
        std::uint32_t gate(std::uint32_t row, Id bucket) const
        {
            return bucket < mBucketCount ? mGateCommand + row * mBucketCount + bucket : sInvalid;
        }
        std::uint32_t fadeGate(std::uint32_t view, Id bucket) const
        {
            return bucket < mBucketCount ? mFadeGate + view * mBucketCount + bucket : sInvalid;
        }
        SeedState mSeed;
        std::uint32_t mRecordCount = 0;
        /// Placements per view, padded for storage alignment.
        std::uint32_t mPlacementStride = 0;
        VkDescriptorSet mComputeSet = VK_NULL_HANDLE;
        std::uint32_t mViewCapacity = 0;
        std::uint32_t mDispatched = 0;
        bool mDroppedViews = false;
        /// One range per view and bucket.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mDynamicRanges;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mMutableRanges;
        /// Effect commands closing each range.
        std::vector<std::uint32_t> mDynamicEffects;
        std::vector<std::uint32_t> mMutableEffects;
        /// Commands holding an instance other than an actor.
        std::vector<std::uint32_t> mDynamicWorld;
        std::vector<std::uint32_t> mMutableWorld;
        /// Instances and commands per view.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mDynamicViews;
        /// Successfully uploaded command spans, separated by view.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mDynamicSpans;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mOrderedSpans;
        VkQueryPool mReflectionQueries = VK_NULL_HANDLE;
        std::array<Arena, Vulkan::sFramesInFlight> mReflectionSamples;
        std::vector<PreparedRange> mReflectionRanges;
        bool mReflectionReady = false;
        /// The water's screen rectangle, one per frame in flight.
        std::array<Arena, Vulkan::sFramesInFlight> mWaterRects;
        /// The frame whose rectangle the stamp may read.
        unsigned int mWaterFrame = std::numeric_limits<unsigned int>::max();
        osg::Matrixf mWaterClip;
        osg::Vec3d mWaterOrigin;
        std::unique_ptr<const Shader::SpirvProgram> mStampProgram;
        VkPipeline mStamp = VK_NULL_HANDLE;
        std::pair<std::uint32_t, std::uint32_t> mStampFormats{ 0, 0 };
        std::unique_ptr<const Shader::SpirvProgram> mMarkProgram;
        /// Zero depth where a cascade has no caster.
        VkPipeline mBlockerMark = VK_NULL_HANDLE;
        std::uint32_t mMarkFormat = 0;
        /// Fills this slot's rectangle; plane in clip space.
        bool boundWater(const osg::Vec4f& plane);
        std::uint32_t mDynamicBuckets = 0;
        std::vector<std::vector<OrderedItem>> mOrderedItems;
        /// Per view: run starts in mOrderedItems, then its size.
        std::vector<std::vector<std::uint32_t>> mOrderedRuns;
        std::vector<bool> mOrderFree;
        /// One slice per dispatched view.
        std::vector<LightSlice> mLightSlices;
        std::uint32_t mLightView = 0;
        osg::Matrixd mClusterProjection;
        float mClusterFar = 0.f;
        osg::Vec3i mClusterGrid;
        std::vector<SceneUtil::Cluster> mCpuClusters;
        std::uint32_t mClusterCount = 0;
        VkDeviceSize mPointLightBytes = 0;
        std::size_t mPointLightCount = 0;
        /// Uploaded lights, dummy included; faded copies follow.
        std::uint32_t mLightSpan = 0;
        std::uint32_t mCapFirst = 0;
        /// Mask words before the lights; ~0u without masks.
        std::uint32_t mCapMaskHead = ~0u;
        bool mClusterReady = false;
        bool mSlotGridCleared = false;
        /// Six world planes per live slot.
        std::vector<osg::Vec4f> mLocalPlanes;
        std::vector<osg::Vec3f> mLocalReceivers;
        float mLocalFloor = 0.f;
        /// This frame's actor capsules, in world space.
        std::vector<SceneUtil::ActorCapsule> mCapsules;
        std::uint32_t mCapsuleCount = 0;
        GpuTally<GpuKind> mDynamicKinds{};
        GpuTally<GpuProducer> mDynamicProducers{};
        std::uint32_t mTested = 0;
        /// Seeded, tested and hidden, a frame late.
        std::array<std::uint32_t, sOcclusionKinds> mOccluded{};
        /// The last read frame's Hi-Z results.
        std::optional<OcclusionCounts> mMainCounts;
        std::uint32_t mDraws = 0;
        /// Buckets this frame's prepass drew, by id.
        std::vector<bool> mPrepassed;
        std::vector<bool> mTerrainPairs;
        std::uint32_t mSkippedOrdered = 0;
        std::uint32_t mSkippedProgram = 0;
        bool mLineWarned = false;
        std::size_t mUploadBytes = 0;
        std::size_t mStagingHigh = 0;
        std::uint64_t mPooledSeen = 0;
        std::size_t mPipelineCount = 0;
        std::size_t mCompiles = 0;
        std::uint64_t mEvictions = 0;
        std::vector<std::uint32_t> mCounts;
        /// The batch stride the counts use.
        std::uint32_t mCountBatches = 0;
        /// Stats displays ask for per-frame totals.
        bool mCounting = false;
        /// This frame's tally, then the one read with the counts.
        Tally mTally;
        Tally mCountTally;
        /// The scene mutex guards this half.
        GpuState mState;
        std::shared_ptr<RayBatch> mRayBatch;
        std::uint64_t mRayValue = 0;

        /// Each pixel's nearest layers, one slot array after another.
        Arena mLayerSlots;
        std::uint32_t mLayerWidth = 0;
        std::uint32_t mLayerHeight = 0;
        /// Slots per pixel; zero leaves every blend ordered.
        std::uint32_t mLayerCount = 0;
        /// The setting, the device and the slots allow layers.
        bool mLayersActive = false;
        /// The slot allocation failure is in the log.
        bool mLayerWarned = false;
        /// Width, height and count whose slots failed; resizes retry.
        std::array<std::uint32_t, 3> mLayerRefused{};
        /// A kind drawn plain after the composite, not stored.
        static constexpr std::uint16_t sLayerFront = 512;
        /// A front kind whose 1.2 twin demotes dropped texels early.
        static constexpr std::uint16_t sLayerDemote = 1024;
        static constexpr std::uint16_t sStreamVertex = 2048;
        /// Blend kind per bucket, known after its first frame.
        std::vector<std::uint16_t> mLayerKinds;
        /// Per bucket: a sorted blend that writes depth.
        std::vector<std::uint8_t> mSortedWrites;
        /// The kinds this frame's prepare and draws agree on.
        std::vector<std::uint16_t> mLayerable;
        /// Per bucket: main view statics meet a mapped light.
        std::vector<std::uint8_t> mLayerWorld;
        bool mLayerInterlock = true;
        /// The main view's water splits its bin's layers.
        bool mLayerSplit = false;
        int mLayerSplitBin = 0;
        bool mLayerSplitNested = true;
        /// The composite's shaders and its pipelines per pass shape.
        std::unique_ptr<const Shader::SpirvProgram> mComposeProgram;
        /// The composite for rounds that stored a multiply.
        std::unique_ptr<const Shader::SpirvProgram> mTintProgram;
        std::uint64_t mComposeGeneration = std::numeric_limits<std::uint64_t>::max();
        std::map<std::tuple<VkFormat, VkFormat, VkFormat, VkSampleCountFlagBits, bool, bool>, VkPipeline> mComposers;
        /// This round drew a layer whose surface writes depth.
        bool mLayerDepth = false;
        /// This round stored a multiply.
        bool mLayerTint = false;
        /// Composites so far this frame; each reads its own flags.
        std::uint32_t mLayerComposites = 0;
        /// The next composite leaves its slots for front blends.
        bool mLayerKeep = false;
        /// A composite left slots; the next frame empties them.
        bool mLayerKept = false;
        /// The kept round's depth composite waits for its front blends.
        bool mLayerDepthLate = false;
        std::uint32_t mLayerDepthBounds = 0;
        /// @param depth The draw for pixels holding a depth writer.
        VkPipeline composer(const Clockwork::DrawPass& pass, bool depth, bool tint);
        /// @param bounds The block flag set the round's stores marked.
        bool composeDraw(const Clockwork::DrawPass& pass, bool depth, bool tint, bool keep, std::uint32_t bounds);
        void prepareLayers(GpuScene& scene);
        /// Layers a pixel at this size; 0 keeps sorting.
        std::uint32_t layerCountAt(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const;
        /// Layers now or at another size; their pipelines stay prepared.
        bool layersPossible() const;

        /// Heat haze programs: no arms, single and multisampled arms.
        std::array<std::unique_ptr<const Shader::SpirvProgram>, 3> mHeatPrograms;
        std::array<VkPipeline, 3> mHeatPipelines{};
        std::uint64_t mHeatGeneration = std::numeric_limits<std::uint64_t>::max();
        /// The frame the hot boxes below belong to.
        unsigned int mHeatFrame = std::numeric_limits<unsigned int>::max();
        /// The main view's hot boxes in world space, nearest first.
        std::vector<osg::BoundingBoxd> mHeat;
        osg::Vec3d mHeatOrigin;
        osg::Matrixd mHeatView;
        osg::Matrixd mHeatProjection;
        void prepareHeat(GpuScene& scene);
    };

    struct GpuScene::CaptureTables
    {
        struct ChunkRow
        {
            osg::Vec3d mAnchor;
            Id mGeneration = 0;
            GpuProducer mProducer = GpuProducer::Paged;
        };
        struct BucketRow
        {
            std::uint32_t mCommandOffset = 0;
            std::uint32_t mCommandCount = 0;
        };
        std::vector<ChunkRow> mChunks;
        std::vector<BucketRow> mBuckets;
        std::vector<Batch> mBatches;
        RangeAllocator mInstances;
        std::vector<std::uint32_t> mTableRows;
        std::vector<std::uint32_t> mTableReasons;
        std::uint32_t mTableInstances = 0;
        std::uint32_t mTableViews = 0;
        Vk::DrawCapture mDrawTable;
        Vk::CullInputs mCullTable;

        /// Section D: instances, visibility and cull reasons.
        /// @param keep Ascending ids a selection keeps.
        std::string instanceTable(const osg::Vec3d& player, std::span<const std::uint32_t> keep = {}) const;
        /// Section D: each view's draw commands and dynamic lists.
        std::string commandTables() const;
        /// Section D: what the captured cull read, for replay.
        std::string cullTable(std::span<const Clockwork::PyramidLevel> pyramid) const;
    };
    struct GpuScene::ParticleReadback
    {
        ~ParticleReadback();
        VmaAllocator mAllocator = VK_NULL_HANDLE;
        Vk::Arena mReadback;
        std::vector<ParticleCommands> mCommands;
        struct Snapshot
        {
            osg::ref_ptr<SceneUtil::ParticleSystem> mSystem;
            SceneUtil::ParticleSnapshot mParticles;
        };
        std::vector<Snapshot> mSnapshots;
    };
}

#endif
