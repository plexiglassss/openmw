#ifndef OPENMW_MWRENDER_GPUSCENE_H
#define OPENMW_MWRENDER_GPUSCENE_H

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <osg/BoundingBox>
#include <osg/BoundingSphere>
#include <osg/GL>
#include <osg/GLDefines>
#include <osg/Group>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/Vec3d>
#include <osg/Vec4f>
#include <osg/observer_ptr>
#include <osg/ref_ptr>
#include <osgParticle/Operator>

#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/particlesimulation.hpp>
#include <components/sceneutil/particleview.hpp>
#include <components/shader/materialmap.hpp>
#include <components/shader/materialmode.hpp>
#include <components/terrain/chunkmanager.hpp>
#include <components/terrain/compositemaprenderer.hpp>

#include "chunkfades.hpp"
#include "vismask.hpp"

struct VkDescriptorImageInfo;

namespace osg
{
    class Callback;
    class Camera;
    class Drawable;
    class Geometry;
    class GraphicsContext;
    struct GraphicsOperation;
    class Node;
    class NodeVisitor;
    class Program;
    class Sampler;
    class ShaderStorageBufferBinding;
    class Texture;
    class RenderInfo;
    class State;
    class StateSet;
    class Stats;
}

namespace osgUtil
{
    class CullVisitor;
    class RenderStage;
}

namespace NifOsg
{
    class Emitter;
}

namespace SceneUtil
{
    struct CasterChange;
    struct CasterPrograms;
    struct MovingCaster;
    struct WorldPart;
    class LightListCallback;
    class Material;
    class PackedGeometry;
    class ParticleSystem;
    class PositionAttitudeTransform;
    class RigGeometry;
    class MorphGeometry;
    class Skeleton;
    class WorkQueue;
}

namespace Shader
{
    class ShaderManager;
    struct SpirvProgram;
}

namespace Diagnostics
{
    class TraceRecorder;
}

namespace Vulkan
{
    struct ImageHandle;
}

namespace MWRender::Clockwork
{
    class FrameDriver;
    class PipelineTable;
    struct DrawPass;
    struct PassProfile;
    struct PostWish;
    struct LocalShadowState;
    struct RippleStep;
    struct WorldShadowState;
    struct WorldRoomJob;
    struct WorldFaceWrite;
    struct SunCascadeState;
    struct HorizonFrame;
    struct CloudTexels;
    struct SceneDevice;

    /// One depth pyramid level a capture reports.
    struct PyramidLevel
    {
        std::vector<std::byte> mDepth;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
    };
}

namespace MWRender
{
    struct MaterialRecipe;

    class DebugSink;

    /// What the registry holds an instance as.
    enum class GpuKind
    {
        Static,
        Transform,
        Skinned,
        Mesh,
        Count,
    };

    /// What put an instance in the scene.
    enum class GpuProducer
    {
        Terrain,
        Paged,
        Groundcover,
        Actor,
        Animation,
        Object,
        Effect,
        Sky,
        Water,
        Scene,
        Count,
    };

    /// Names a capture prints for each producer.
    inline constexpr std::array<const char*, static_cast<std::size_t>(GpuProducer::Count)> sProducerNames = {
        "terrain",
        "paged",
        "groundcover",
        "actor",
        "animation",
        "object",
        "effect",
        "sky",
        "water",
        "scene",
    };

    /// gpuscene_cull.comp's reason codes, by value.
    inline constexpr std::array<const char*, 10> sCullReasonNames = { "visible", "frustum", "small_feature", "occluded",
        "night_day", "lod_window", "chunk_unmarked", "mesh_dropped", "evicted", "terrain_extra" };

    template <class Tag>
    using GpuTally = std::array<std::size_t, static_cast<std::size_t>(Tag::Count)>;

    /// What section D of a capture prints.
    struct GpuState
    {
        struct Arena
        {
            std::string mName;
            std::size_t mCapacity = 0;
        };

        enum class Role : std::uint8_t
        {
            Other,
            Main,
            Cascade,
            Slot,
            WorldFace,
        };

        struct View
        {
            Role mRole = Role::Other;
            int mCascade = -1;
            std::uint32_t mChunks = 0;
            std::uint32_t mVisible = 0;
            std::uint32_t mCommands = 0;
            std::uint32_t mDraws = 0;
            std::uint32_t mOrdered = 0;
            std::uint32_t mDynamic = 0;
            std::uint32_t mDynamicCommands = 0;
            /// The cull's planes, relative to the origin.
            std::array<osg::Vec4f, 16> mPlanes{};
            std::uint32_t mPlaneCount = 0;
            osg::Vec3d mOrigin;
        };

        /// The occlusion cull, a frame late.
        struct Occlusion
        {
            std::uint32_t mSeeded = 0;
            std::uint32_t mTested = 0;
            std::uint32_t mHidden = 0;
            /// Sun casters tested, then culled, per cascade.
            std::array<std::uint32_t, 3> mCastersTested{};
            std::array<std::uint32_t, 3> mCastersHidden{};
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            std::uint32_t mLevels = 0;
            float mOccluderPixels = 0;
            bool mEnabled = false;
        };

        /// One pipeline the buckets drew with.
        struct Pipeline
        {
            std::shared_ptr<const Shader::SpirvProgram> mProgram;
            std::int64_t mBuildMicroseconds = 0;
        };

        struct Retired
        {
            std::uint64_t mValue = 0;
            std::size_t mCount = 0;
        };

        std::vector<Arena> mArenas;
        std::vector<View> mViews;
        std::vector<Pipeline> mPipelineRecords;
        std::vector<Retired> mRetired;
        /// Proxies at each mip tier.
        std::vector<std::size_t> mTiers;
        std::size_t mInstances = 0;
        std::size_t mInstanceExtent = 0;
        /// Instances by kind, then by producer.
        GpuTally<GpuKind> mKinds{};
        GpuTally<GpuProducer> mProducers{};
        std::size_t mChunks = 0;
        std::size_t mMeshes = 0;
        std::size_t mBuckets = 0;
        /// Bucket slots in use, without released ones.
        std::size_t mLiveBuckets = 0;
        std::size_t mBatches = 0;
        std::size_t mMaterials = 0;
        /// What the clustered cull uploaded this frame.
        std::size_t mPointLights = 0;
        std::size_t mTextures = 0;
        std::size_t mTextureBytes = 0;
        std::size_t mTextureBudget = 0;
        std::size_t mMeshBytes = 0;
        std::size_t mMeshBudget = 0;
        std::size_t mTextureEvictions = 0;
        std::size_t mMeshEvictions = 0;
        std::size_t mMeshRefusals = 0;
        std::size_t mUploadBytes = 0;
        std::size_t mViewCpuBytes = 0;
        std::size_t mSealedFrameCpuBytes = 0;
        std::size_t mMaterialFrameCpuBytes = 0;
        std::size_t mCaptureBatchCount = 0;
        std::size_t mCaptureBatchCapacity = 0;
        std::size_t mCaptureEntryCapacity = 0;
        std::size_t mStagingHigh = 0;
        /// Pass sets pooled since the last frame, without push descriptors.
        std::uint64_t mPooledSets = 0;
        /// Texel bytes staged since start, without host image copy.
        std::uint64_t mStagedBytes = 0;
        std::size_t mPipelines = 0;
        std::size_t mCompiles = 0;
        std::size_t mPipelinesDrawn = 0;
        /// Buckets an ordered dispatcher owns.
        std::size_t mSkippedOrdered = 0;
        /// Buckets whose twin or pipeline failed.
        std::size_t mSkippedProgram = 0;
        std::uint64_t mTimeline = 0;
        Occlusion mOcclusion;

        /// One weather particle system and its path.
        struct Weather
        {
            std::string mName;
            /// Why it runs on the CPU; empty on the GPU.
            std::string mFallback;
            std::uint32_t mAlive = 0;
            std::uint32_t mCapacity = 0;
        };
        std::vector<Weather> mWeather;

        /// Particle systems the main view drew last.
        struct Particles
        {
            std::uint32_t mDrawn = 0;
            std::uint32_t mWeather = 0;
            std::uint32_t mTails = 0;
        };
        Particles mMainParticles;
    };

    class GpuCaptureCallback;
    class GpuParticleCallback;
    class GpuChunkNode;
    class GpuSceneNode;
    class PostProcessor;
    struct GpuTemplate;
    struct GpuSceneVkFixture;

    /// Stores GPU scene geometry and instances.
    class GpuScene : public Terrain::GpuChunkFactory
    {
    public:
        using Id = std::uint32_t;
        static constexpr Id sInvalid = 0xffffffffu;
        static constexpr Id sPrepass = 0xfffffffeu;
        static constexpr std::size_t sMapCount = Shader::sMaterialMapCount;
        /// Standard maps and the sky mask retain their stable slots.
        static constexpr std::size_t sMaskSlot = sMapCount;
        static constexpr std::size_t sFallbackNormalSlot = sMapCount + 1;
        static constexpr std::size_t sFallbackSpecularSlot = sMapCount + 2;
        static constexpr std::size_t sSlotCount = sMapCount + 3;
        static constexpr Shader::MaterialMode sMaterialMode = Shader::MaterialMode::Bindless;
        using RayId = std::uint64_t;
        static constexpr RayId sInvalidRay = ~RayId{ 0 };

        struct RayHit
        {
            RayId mId = sInvalidRay;
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> mActor;
            osg::Vec3f mNormal;
            float mRatio = 0.f;
            bool mHit = false;
            bool mValid = false;
        };

        struct Instance
        {
            osg::Matrixd mWorld;
            osg::BoundingSphered mBounds;
            osg::BoundingBox mBox;
            osg::Vec3d mLodCenter;
            float mLodMin = 0.f;
            float mLodMax = 0.f;
            bool mLod = false;
            bool mSmallFeatureCulling = false;
            bool mTerrainExtra = false;
            Id mTerrainPair = sInvalid;
            /// Paged night-day modes; zero means always.
            unsigned int mModes = 0;
            /// Distance past which the cull drops it; zero keeps it.
            float mPagingReach = 0.f;
            /// Fade clock when it appeared; negative never fades.
            float mBorn = -1.f;
            /// Keeps paged copy visibility: no fades, reach or occlusion.
            bool mCopyRules = false;
            osg::ref_ptr<const osg::Geometry> mGeometry;
            Id mBucket = sInvalid;
            Id mMaterial = sInvalid;
            std::uint32_t mMaterialGeneration = 0;
        };

        struct Surface
        {
            Id mBucket = sInvalid;
            Id mMaterial = sInvalid;
            /// Tells a reused material id from the one taken.
            std::uint32_t mGeneration = 0;
        };

        /// What ShadowsBin casts a bucket with.
        struct CastingState
        {
            int mFunction = GL_ALWAYS;
            bool mBlend = false;
            bool mCullFace = true;
        };

        enum class MaterialUpdate
        {
            None,
            Record,
            State
        };

        GpuScene(Shader::ShaderManager& shaderManager, osg::Stats& stats);
        ~GpuScene() override;

        osg::ref_ptr<osg::Node> createTerrainChunk(
            Terrain::TerrainDrawable& drawable, const osg::Vec3d& worldOffset, bool lit) override;

        bool isSupported() const { return mSupported; }
        bool isEnabled() const { return mSupported && mEnabled; }
        /// Shadow passes draw every bucket under one leaf.
        bool ownsShadowLeaf(Id dispatcher) const
        {
            const Id owner = mShadowDispatcher.load(std::memory_order_relaxed);
            return owner == sInvalid || owner == dispatcher;
        }
        static Shader::MaterialMode getMaterialMode() { return sMaterialMode; }

        // New pipeline state, including material changes first encountered during cull.
        std::uint64_t materialRevision() const { return mMaterialRevision.load(std::memory_order_acquire); }
        /// Applies a texture budget setting in MiB.
        void setTextureBudget(int budget);
        /// Texture MiB from a device budget; shared memory is bounded.
        static std::size_t deviceTextureMib(std::size_t deviceBytes, bool shared);
        /// Cuts every scene graph link.
        void disconnect();
        void setEnabled(bool enabled, bool restore = true);
        /// The caller resolves every frame it seeds.
        void setOcclusionEnabled(bool enabled) { mOcclusionEnabled = enabled; }

        /// Scene roots: the world is zero.
        using Root = unsigned int;

        osg::Group* getNode();
        /// Adds a root; its node records the views.
        osg::Group* addRoot(SceneUtil::LightManager* lights = nullptr);
        /// Frees the root's slot for a later root.
        void releaseRoot(const osg::Group& node);
        /// Zero when the node is no root.
        Root rootOf(const osg::Group& node) const;
        /// Releases particle tails left in the previous world.
        void clearParticleTails();
        /// Weather tails draw only under an enabled sky.
        void setSkyEnabled(bool enabled) { mSkyEnabled.store(enabled, std::memory_order_relaxed); }
        void capture(osg::Node& node, GpuProducer producer, osg::Node::NodeMask mask = ~0u, Root root = 0);
        void captureActor(osg::Node& node, SceneUtil::PositionAttitudeTransform& actor, Root root = 0);
        void removeActor(SceneUtil::PositionAttitudeTransform& actor);
        /// Below one, the actor blends as one layer.
        void setActorFade(const SceneUtil::PositionAttitudeTransform& actor, float fade);
        /// A loaded object grows in from nothing.
        void fadeIn(const SceneUtil::PositionAttitudeTransform& object);
        /// Moves the clock births and switches fade by.
        void advanceFades(float dt);
        /// Completes births before the loaded scene appears.
        void finishBirths();
        float fadeClock() const { return mFadeClock.load(std::memory_order_relaxed); }
        RayId queueRay(const osg::Vec3d& from, const osg::Vec3d& to, bool ignorePlayer,
            std::span<SceneUtil::PositionAttitudeTransform* const> ignore);
        std::vector<RayHit> takeRayHits();

        /// A free-order bucket takes the reordered copy.
        Id getMesh(const osg::Geometry& geometry, Id bucket = sInvalid);
        /// Separates ordered or live passes.
        /// @param sharedUv Whether the geometry repeats its first UV set.
        Surface getSurface(const std::vector<const osg::StateSet*>& statePath, int order = 0,
            MaterialUpdate updates = MaterialUpdate::None, bool sharedUv = true);
        /// Rebuilds texture samplers.
        void refreshSamplers();
        static osgUtil::CullVisitor* makeCullVisitor();
        /// Hands the main view's debug nodes to a sink.
        static void setDebugSink(osgUtil::CullVisitor& visitor, DebugSink* sink, const osg::Camera* camera);
        /// Extracts GPU-drawable model geometry.
        std::unique_ptr<const GpuTemplate> extract(const osg::Node& node, unsigned int mask, bool bakeBillboards);
        /// State of a record-only cull updater chain.
        osg::ref_ptr<const osg::StateSet> liveStateSet(const osg::Callback& callback);
        void bindLiveMaterial(const osg::StateSet& stateSet, Id material);
        void appendInstances(const GpuTemplate& tmpl, const osg::Matrixd& refMatrix, float refScale,
            const osg::LOD::MinMaxPair& refDistances, bool smallFeatureCulling, std::vector<Instance>& out) const;
        /// False once a cached material retires.
        bool isTemplateLive(const GpuTemplate& tmpl) const;
        /// @param mask The chunk's node mask.
        /// @param fixture Whether a light owns it.
        osg::ref_ptr<osg::Node> createChunk(std::vector<Instance>&& instances, const osg::BoundingSphere& bound,
            bool lit, GpuProducer producer, unsigned int mask = ~0u, bool fixture = false);
        /// Rebakes a chunk's instance records in place.
        bool updateChunk(osg::Node& node, const std::vector<Instance>& instances, const osg::BoundingSphere& bound);
        /// Hides a chunk's instances from the next sealed frame.
        bool hideInstances(osg::Node& node, std::uint32_t first, std::uint32_t count);
        /// Culls residents without scene graph nodes.
        void addResident(osg::Node& node);
        void removeResident(osg::Node& node);
        /// Particle views draw the parked object from a registry.
        bool addParkedParticles(osg::Node& insert);
        void removeParkedParticles(const osg::Node& insert);
        void setCasterPrograms(const SceneUtil::CasterPrograms& programs);
        /// The casting twin for one alpha function.
        /// @param grass Bends groundcover with the wind, as its drawn pass does.
        /// @param colour Leaves colour cells; plain without colour programs.
        const osg::Program* castingProgram(
            int function, bool blocker = false, bool grass = false, bool colour = false) const;
        void setLightManager(SceneUtil::LightManager* lightManager);
        /// Current night-day mode.
        void setNightDayMode(unsigned int mode)
        {
            const unsigned int last = mNightDayMode.exchange(mode, std::memory_order_relaxed);
            if (last == mode)
                return;
            mLastNightDayMode.store(last, std::memory_order_relaxed);
            mNightDaySwitched.store(fadeClock(), std::memory_order_relaxed);
        }
        /// Where the main view's statics finish fading; zero keeps them.
        void setFadeDistance(float distance) { mFadeDistance.store(distance, std::memory_order_relaxed); }
        /// Background threads build texture tiers.
        void setWorkQueue(SceneUtil::WorkQueue* queue);
        /// Camera for the depth prepass.
        void setPrepassCamera(const osg::Camera* camera) { mPrepassCamera = camera; }
        /// Depth texture owner.
        void setPostProcessor(PostProcessor* postProcessor) { mPostProcessor = postProcessor; }
        /// Supplies inherited geometry material state.
        void setDefaultMaterial(const SceneUtil::Material* material);

        /// Counts uploads the record thread has not taken.
        unsigned int getPendingWork() const;
        void reportStats(unsigned int frame, osg::Stats& stats) const;

        /// Draws the pass's view; false without a dispatched record.
        bool draw(const Clockwork::DrawPass& pass, bool* complete = nullptr);
        void prepareBlend(const Clockwork::DrawPass& pass);

        /// True when the last casting pass recorded a caster.
        bool castersRecorded() const { return mCastersRecorded.load(std::memory_order_relaxed); }

        /// Null without a device.
        Clockwork::PipelineTable* pipelines() const;

        /// The passes a captured bucket's pipelines are requested for.
        void setPassProfile(const Clockwork::PassProfile& profile);

        /// Requests captured keys again; null post keeps drawn targets.
        void prepareWishes(bool slotSurface, const Clockwork::PostWish* post, bool dropSlots);

        /// Requests captured keys after a profile change; record thread idle.
        bool prepareProfile();

        /// True when the frame draws first person.
        bool drawsFirstPerson() const { return mFirstPersonDrawn.load(std::memory_order_relaxed); }

        /// True when a bucket the pass draws samples that input.
        bool readsPassInput(const Clockwork::DrawPass& pass, std::uint32_t binding);

        /// Counts same-frame water samples against the main depth.
        bool probeReflection(const Clockwork::DrawPass& pass, const Vulkan::ImageHandle& depth,
            const Vulkan::ImageHandle* colour = nullptr);

        /// Suppresses reflection commands only when no water sample survives.
        void suppressReflection(const osg::Camera* camera);

        /// Bounds the water at this height from the seed pyramid.
        void measureWater(float height);

        /// Builds the reflection stamp; loading frames only.
        bool prepareStamp(std::uint32_t colour, std::uint32_t depth);

        /// Near depth where the water reads no reflection.
        void stampReflection(std::uint32_t width, std::uint32_t height);

        /// Builds the sun blocker marks; loading frames only.
        bool prepareBlockerMarks(std::uint32_t depth);

        /// The camera's on-demand slice; record thread, after dispatch.
        std::optional<unsigned> viewSlice(const osg::Camera* camera) const;

        /// True when the camera's cull reached a scene node.
        bool dispatching(const osg::Camera* camera) const;

        /// True when the pass has a bucket to draw.
        bool hasRanges(const Clockwork::DrawPass& pass);

        /// True when the recorded main view holds a hot surface.
        bool hasHeat() const;

        /// Adds heat haze offsets to the distortion pass.
        void drawHeat(const Clockwork::DrawPass& pass);

        /// Sizes the depth-sorted layers; record thread, ring open.
        void setLayers(bool enabled, std::uint32_t width, std::uint32_t height, std::uint32_t samples);

        /// True when setLayers at this size would store layers.
        bool layersFit(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const;

        /// Whether the last recorded frame stored layers; empty before one.
        std::optional<bool> layersDrawn() const;

        /// The last frame's layers; before one, whether this size fits.
        bool layersExpected(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const;

        /// True when the main pass half stores layers.
        bool layered(const Clockwork::DrawPass& pass);

        /// Lays the stored layers over the pass's colour.
        void composeLayers(const Clockwork::DrawPass& pass);

        /// False while rebuilt twins wait for their pipelines.
        bool twinsCurrent() const;

        /// True until twins of the current defines draw.
        bool twinsPending() const;

        /// Overrides of the other GI state; empty builds none.
        void setFlipDefines(std::map<std::string, std::string> defines);

        /// True until the other GI state's pipelines exist.
        bool flipPending() const;

        /// Deferred draws that found no pipeline since the last call.
        std::size_t takeMisses();

        /// Frames that present no game compile twins on workers.
        void postTwins(bool post);

        /// Lookups since the last call that found twins compiling.
        std::size_t takeTwinWaits();

        /// The record thread builds compute passes before play.
        void prepareCompute(std::uint32_t samples);

        /// Preparation compiles first-use compute passes off the record thread.
        void asyncCompute(bool enabled);

        /// True while helper-built compute passes await their install.
        bool compilingCompute() const;

        /// The record thread builds composites before play.
        void prepareComposites();

        /// Queues material variants without registering scene resources.
        /// Mirrored ones draw clockwise, as parts on left bones.
        bool prepareMaterials(std::span<const MaterialRecipe> materials,
            std::span<const Clockwork::PassProfile> profiles, std::uint32_t sampledDepth, bool mirrored = false);

        /// @note Before any command reads the pyramid.
        /// Live slots allocate the shares; reach, the extra.
        /// @param divisor The upgrade passes' resolution divisor.
        void resizeDepthPyramid(
            const Vulkan::ImageHandle& depth, bool slots = true, bool reach = true, std::uint32_t divisor = 1);

        /// @note The record thread calls this.
        bool buildPyramid(const Vulkan::ImageHandle& depth);

        /// @note The record thread calls this; sun w marks lit.
        bool buildAmbient(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection, const osg::Vec4f& sun = {});
        /// Point light bounce from the depth, after the room maps.
        /// With a sun, the same dispatches build the occlusion.
        bool buildBounce(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection,
            const std::optional<osg::Vec4f>& toSun = std::nullopt, std::uint32_t receiver = 0);
        void buildActorBounce(const Clockwork::DrawPass& pass, const Vulkan::ImageHandle& depth,
            const Vulkan::ImageHandle* colour = nullptr);
        /// Whether casters can leave colour cells for the bounce.
        bool albedoReady() const;
        VkDescriptorImageInfo bounceView(bool ready) const;
        /// Empties colour cells before casters write them.
        bool clearAlbedo(std::uint32_t first, std::uint32_t count);
        /// Copies colour cells, as the face cache copies depth.
        bool copyAlbedo(std::uint32_t from, std::uint32_t to, std::uint32_t count);
        /// Filtered world shadow shares from the depth, after the bounce.
        bool buildWorldSoft(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection);
        /// Live actor slot shares per pixel from the slot surface.
        bool shadeSlots(const Vulkan::ImageHandle& surface, const osg::Matrixd& projection);

        /// Bounds main view clusters by the drawn depth.
        bool boundLights(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection);

        /// Counts unoccluded sun samples; clip holds centre and edges.
        void measureSun(const Vulkan::ImageHandle& depth, const std::array<osg::Vec4f, 3>& clip,
            const std::array<std::uint32_t, 8>& mask);

        /// The visible sun fraction a few frames back.
        float sunVisibility() const { return mSunVisibility.load(std::memory_order_relaxed); }

        /// @note From the record thread, ring open.
        void setAmbientOcclusion(bool enabled, float strength);

        /// Falloff cap, relief depth and backlit foliage amount.
        /// @note From the record thread, ring open.
        void setMaterialValues(const osg::Vec3f& values);

        /// Particles without upgrades draw no heat haze.
        void setHeatHaze(bool enabled) { mHeatHaze.store(enabled, std::memory_order_relaxed); }

        /// Fills and sums the fog volume; record thread.
        bool buildFog();

        /// Fills the layered surfaces' light volume; record thread.
        bool buildLayerLight();

        /// Unread layer light costs no volume or dispatch.
        void setLayerLight(bool read);

        /// Sizes the fog volume; before anything binds set 3.
        /// @param glow Local light glow size; zero scatters none.
        void setVolumetricFog(bool enabled, std::string_view quality, float glow);

        /// Sets held-light glow and meshless fog shadows.
        void setFogLighting(float firstPerson, bool meshlessShadows);

        /// Local lights scatter in the fog volume.
        bool volumetricLights() const;

        /// @note From the record thread, ring open.
        void setActorOcclusion(std::span<const SceneUtil::ActorCapsule> capsules);

        /// Null without shader water; the frame records the step.
        void setRipples(const Clockwork::RippleStep* step);

        /// Blended draws order around this surface, as classic.
        void setWaterSurface(const osg::Geometry* surface);

        /// True when this frame seeded a cull.
        bool occlusionSeeded() const;

        /// One read frame's Hi-Z results.
        struct OcclusionCounts
        {
            /// Main view instances hidden and drawn.
            std::uint32_t mHidden = 0;
            std::uint32_t mDrawn = 0;
            /// Sun casters tested and hidden, all cascades.
            std::uint32_t mCasters = 0;
            std::uint32_t mCastersHidden = 0;
        };

        /// Empty unless freshly read.
        std::optional<OcclusionCounts> takeOcclusionCounts();

        /// The next pyramid build keeps its levels.
        void wantPyramid();

        /// @note The record thread, once the frame finished.
        void readPyramid();

        /// Moves the read-back levels out.
        std::vector<Clockwork::PyramidLevel> takePyramid();

        /// The next slot mask build keeps its words.
        void wantSlotGrid();

        /// @note The record thread, once the frame finished.
        void readSlotGrid();

        /// Slot planes, then a skip word per cluster.
        std::vector<std::uint32_t> slotGridWords() const;

        /// @note The record thread calls this.
        void resolveOcclusion(bool ready);

        /// @note From the record thread, ring open.
        void setLocalShadows(const Clockwork::LocalShadowState& state);
        void setWorldShadows(const Clockwork::WorldShadowState& state);
        void prepareWorldBounds(const Vulkan::ImageHandle& depth);
        void buildWorldBounds(std::span<const Clockwork::WorldFaceWrite> writes);
        /// Measures redrawn cubes, all after a resize; record thread.
        void buildWorldRooms(std::span<const Clockwork::WorldRoomJob> drawn,
            std::span<const Clockwork::WorldRoomJob> all, float tangent);
        void setSunCascades(const Clockwork::SunCascadeState& state);

        /// Queues the distant term's uploads; record thread.
        void setTerrainHorizon(const Clockwork::HorizonFrame& frame);

        /// The cloud cover the frame's shadows read; record thread.
        void setCloudCover(std::shared_ptr<const Clockwork::CloudTexels> texels);

        /// World shadow caster bounds meeting a sphere.
        void casterBounds(const osg::BoundingSphere& sphere, std::vector<osg::BoundingSphere>& out) const;

        /// Changes since a revision; boundless means all.
        unsigned int casterChanges(unsigned int since, std::vector<SceneUtil::CasterChange>& out) const;

        /// Stable polls before a moved caster casts again.
        static constexpr unsigned int sCasterHold = 4;
        /// Frames within which every dynamic caster is polled.
        static constexpr unsigned int sCasterPeriod = 8;
        /// What a world face camera culls.
        static constexpr unsigned int sWorldCasterMask = Mask_Terrain | Mask_Object | Mask_Static;
        /// Lets a non-resident object cast world shadows.
        /// Joins only with a drawable a world face draws.
        void setDynamicCaster(osg::Node& node, bool caster);
        /// Checks dynamic caster poses; the update runs it.
        void pollDynamicCasters();
        /// Dynamic casters whose pose keeps changing, with moving parts.
        void moverBounds(std::vector<SceneUtil::MovingCaster>& out, std::vector<SceneUtil::WorldPart>& parts) const;

        /// Static chunks ever made, for the far sun map.
        unsigned int staticRevision() const { return mStaticRevision.load(std::memory_order_relaxed); }

        /// What one slot pass recorded this frame.
        struct SlotDraw
        {
            std::uint32_t mCommands = 0;
            std::uint32_t mRanges = 0;
            bool mRecorded = false;
        };
        using SlotDraws = std::array<std::array<SlotDraw, SceneUtil::LocalShadowManager::sPasses>,
            SceneUtil::LocalShadowManager::sMaxSlots>;
        const SlotDraws& slotDraws() const { return mSlotDraws; }
        /// The frame the uploaded masks came from.
        unsigned int maskFrame() const { return mMaskFrame; }

        /// The renderer lends the scene its device.
        void attachDevice(const Clockwork::SceneDevice& device, bool cacheReady = false);
        void detachDevice(bool restore = true);
        void sealFrame(unsigned int frame);
        struct ParticleReadback;
        void recordParticles(ParticleReadback& request);
        void finishParticles(ParticleReadback& request);
        void particlesSubmitted(std::uint64_t value);
        void discardParticles();
        void releaseParticleDriver(const Clockwork::FrameDriver& driver);
        /// @note The record thread calls this.
        void recordFrame(unsigned int frame, std::size_t slot, bool allowOcclusion = true, bool keepPrepass = true);
        /// @note From the record thread: totals for the stats displays.
        void setCounting(bool counting);
        void discardFrame(unsigned int frame);
        /// @note A captured frame reads this.
        GpuState state() const;

        /// Section D: dispatchers, buckets, batches, meshes.
        std::string drawTables() const;
        /// Section D: materials and their textures.
        std::string materialTables() const;
        /// Section D: chunks, skins and rigs.
        std::string sceneTables() const;

        /// The main view's lights with their shadow words.
        std::string lightTables() const;
        /// A captured frame's rows and the registries they index.
        struct CaptureTables;
        /// Copies what the row tables index, at the captured frame.
        std::shared_ptr<CaptureTables> copyTableRegistries() const;
        /// Moves the read-back rows and cull inputs in.
        void takeTableRows(CaptureTables& tables);

        /// The next cull writes rows and reasons.
        void wantTables();

        /// @note The record thread, once the frame finished.
        void readTables();

        /// Sends main view cull reasons to a trace; null stops.
        void traceVisibility(Diagnostics::TraceRecorder* recorder);

        /// Maps switch children to night-day modes.
        static unsigned int switchModes(unsigned int childCount, unsigned int child);

        struct RangeAllocator
        {
            std::map<std::uint32_t, std::uint32_t> mFree;
            std::uint32_t mExtent = 0;
            std::uint32_t mUsed = 0;
            /// sInvalid past the limit.
            std::uint32_t allocate(std::uint32_t count, std::uint32_t limit = 0xffffffffu);
            /// Whether allocate would succeed.
            bool fits(std::uint32_t count, std::uint32_t limit) const;
            void free(std::uint32_t first, std::uint32_t count);
        };

    private:
        static constexpr const char* slotName(std::size_t slot)
        {
            if (slot == sMaskSlot)
                return "maskMap";
            if (slot == sFallbackNormalSlot)
                return "fallbackNormalMap";
            if (slot == sFallbackSpecularSlot)
                return "fallbackSpecularMap";
            return Shader::sMaterialMapNames[slot];
        }

        struct Mesh
        {
            /// The scene graph owns the geometry.
            osg::observer_ptr<const osg::Geometry> mGeometry;
            /// Lookup key, never dereferenced.
            const osg::Geometry* mKey = nullptr;
            std::uint32_t mFirstIndex;
            std::uint32_t mIndexCount;
            std::int32_t mBaseVertex;
            std::uint32_t mVertexCount;
            std::uint32_t mUsers = 0;
            /// Last frame a template asked for it.
            unsigned int mLast = 0;
            /// A rejected upload leaves no data.
            bool mFailed = false;
            /// Increments when the slot is reused.
            std::uint32_t mGeneration = 0;
            std::uint32_t mSourceOffset = sInvalid;
            /// Triangles in vertex reuse order, for free-order buckets.
            bool mReordered = false;
            /// Each vertex is a record pair with UV sets 1-6.
            bool mWide = false;
            /// A wide pack of narrow geometry, keyed in mWideIds.
            bool mVariant = false;
        };

        struct GpuMaterial
        {
            /// Set 1 slots, one per map.
            // Pad to a vec4 boundary to match std430 GpuMaterial in GLSL.
            std::uint32_t mMaps[(sSlotCount + 3) / 4 * 4];
            float mDiffuse[4];
            float mAmbient[4];
            float mSpecular[4];
            float mEmission[4];
            float mEnvMapColor[4];
            float mParams[4];
            float mLumaBias[2];
            float mAlpha;
            float mActorFade;
            float mBumpMatrix[4];
            std::int32_t mModes[4];
            float mTexMatRows[16][4];
            /// A node's own sun ambient; w is one when set.
            float mSunAmbient[4];
        };
        static_assert(sizeof(GpuMaterial) == 480);
        // Mirrors GpuMaterial in material.glsl.
        static_assert(offsetof(GpuMaterial, mDiffuse) == 64);
        // Mirrors sampleMaskMap in the bindless module.
        static_assert(sMaskSlot == 11);
        static_assert(offsetof(GpuMaterial, mParams) == 144);
        static_assert(offsetof(GpuMaterial, mLumaBias) == 160);
        static_assert(offsetof(GpuMaterial, mAlpha) == 168);
        static_assert(offsetof(GpuMaterial, mActorFade) == 172);
        static_assert(offsetof(GpuMaterial, mModes) == 192);
        static_assert(offsetof(GpuMaterial, mTexMatRows) == 208);
        static_assert(offsetof(GpuMaterial, mSunAmbient) == 464);

        struct PendingMaterial
        {
            Id mIndex;
            GpuMaterial mRecord;
            std::shared_ptr<Terrain::CompositeMap> mComposite;
            /// Scene textures before tracking.
            std::array<const osg::Texture*, sSlotCount> mSources{};
            std::array<osg::ref_ptr<osg::Texture>, sSlotCount> mTextures;
            std::array<osg::ref_ptr<osg::Sampler>, sSlotCount> mSamplers;
            std::array<Id, sSlotCount> mProxies;
        };

        struct PendingRetire
        {
            PendingMaterial mMaterial;
            bool mFinal = false;
            std::size_t mBytes = 0;
            Id mProxy = sInvalid;
        };

        struct MaterialSource;

        enum class BinOrder : std::uint8_t
        {
            State,
            Depth,
            Traversal,
        };

        enum class DrawSource : std::uint8_t
        {
            Static,
            Dynamic,
            Mutable,
        };

        /// How a fading actor's draw takes part.
        enum class FadePhase : std::uint8_t
        {
            None,
            /// Depth of the whole actor, no colour.
            Depth,
            /// The body's fade into the target's alpha.
            Opacity,
            /// Parts in front lower that alpha.
            Cover,
            /// Colour on that depth, blended once.
            Layer,
            /// A part blended by its own material.
            Blended,
        };

        /// Where a blended draw sits against the water surface.
        enum class WaterSide : std::uint8_t
        {
            /// Beyond the surface, drawn before the opaque copy.
            Far,
            Surface,
            /// The camera's side.
            Near,
        };

        struct OrderedStatic
        {
            osg::Vec3f mCenter;
            Id mInstance = sInvalid;
            Id mBucket = sInvalid;
            float mRadius = 0.f;
            std::uint32_t mVertexCount = 0;
            std::uint32_t mIndexCount = 0;
        };

        /// A depth bucket's items in one cell, merged.
        struct DepthCenter
        {
            osg::Vec3f mCenter;
            Id mBucket = sInvalid;
            float mCount = 0.f;
        };

        struct OrderedItem
        {
            Id mBucket = sInvalid;
            Id mInstance = sInvalid;
            std::uint32_t mView = 0;
            std::uint32_t mCommand = 0;
            float mDepth = 0.f;
            std::uint64_t mIdentity = 0;
            DrawSource mSource = DrawSource::Static;
            BinOrder mOrder = BinOrder::State;
            int mBin = 0;
            bool mNested = true;
            FadePhase mFade = FadePhase::None;
            /// Height span relative to the view's origin.
            float mLow = 0.f;
            float mHigh = 0.f;
            WaterSide mSide = WaterSide::Near;
            /// Crosses the water; draws only its side's half.
            bool mCrossing = false;
            bool mLocalSlots = true;
            /// Drawn under an effect root.
            bool mEffect = false;
            /// A depth slab's commands for the bucket, if set.
            Id mSlab = sInvalid;
            std::uint32_t mVertexCount = 0;
            std::uint32_t mIndexCount = 0;
        };

        /// Reflection depth slabs; order holds between them.
        static constexpr std::uint32_t sSlabs = 32;
        /// Slab bucket order merges items within cells this wide.
        static constexpr float sDepthCell = 512.f;
        /// Nearer statics share the nearest slab.
        static constexpr float sSlabNear = 128.f;
        /// Reflections with fewer depth items keep per-item order.
        static constexpr std::uint32_t sSlabItems = 4096;

        /// Which fragments a layered draw stores.
        enum class LayerRound : std::uint8_t
        {
            None,
            All,
            /// Beyond the water from the eye.
            Far,
            /// The eye's side of the water.
            Near,
        };

        /// Which instances of a split view a static draw takes.
        enum class FadeSplit : std::uint8_t
        {
            /// Every visible instance.
            Whole,
            /// Instances outside any fade.
            Steady,
            /// Fading instances, drawn with fade holes.
            Fading,
        };

        struct PreparedRange
        {
            const osg::StateSet* mStateSet = nullptr;
            const osg::Program* mProgram = nullptr;
            Id mBucket = sInvalid;
            std::uint32_t mOffset = 0;
            std::uint32_t mCount = 0;
            DrawSource mSource = DrawSource::Static;
            CastingState mCasting{};
            FadePhase mFade = FadePhase::None;
            LayerRound mLayer = LayerRound::None;
            /// Water side kept: zero both, one far, two near.
            std::uint8_t mWaterSide = 0;
            /// The command holding the draw count, if any.
            std::uint32_t mGate = sInvalid;
            /// Drawn from the packed copy while it is current.
            bool mPacked = false;
            bool mLocalSlots = true;
            /// Layered stores keep the world shadow test.
            bool mLocalWorld = true;
            /// Effect particles take corner shadow pipelines.
            bool mEffect = false;
            FadeSplit mSplit = FadeSplit::Whole;
            /// Draws a depth slab's packed commands.
            bool mSlab = false;
            /// Blends after the composite under nearer kept layers.
            bool mFront = false;
            std::uint32_t mStream = sInvalid;
            std::uint32_t mReferences = 0;
        };

        struct Bucket
        {
            osg::ref_ptr<osg::StateSet> mStateSet;
            osg::ref_ptr<const osg::Program> mProgram;
            BinOrder mOrder = BinOrder::State;
            int mBin = 0;
            bool mNested = true;
            /// Only modes, attributes and the program differ.
            bool mDelta = false;
            bool mTerrainExtraOnly = false;
            bool mTerrainPair = false;
            /// Terrain layer past the first; each keeps its own bucket.
            int mLayer = 0;
            bool mLiveUniforms = false;
            /// Blended without depth writes: cull order.
            bool mCaptureOrder = false;
            /// Views without the prepass draw its fading statics apart.
            bool mSplitsFades = false;
            /// Layer or Blended for a fading actor's twin.
            FadePhase mFade = FadePhase::None;
            /// Fade clock at its first draw after a pipeline hold.
            float mBorn = 0.f;
            /// Surfaces and other buckets' twin entries holding it.
            std::uint32_t mUsers = 0;
            /// Released; its id waits for reuse.
            bool mFree = false;
            /// Holds groundcover, whose casters bend with the wind.
            bool mGrass = false;
            /// Its program reads UV sets 1-6.
            bool mWide = false;
            std::vector<Id> mBatches;
            std::uint32_t mCommandOffset = 0;
            std::uint32_t mCommandCount = 0;
            /// Index among depth-sorted buckets, for slab gates.
            Id mDepthIndex = sInvalid;
            /// First command among depth-sorted buckets' commands.
            std::uint32_t mDepthOffset = 0;
        };

        struct BinKey
        {
            int mHint = 0;
            int mNumber = 0;
            int mMode = 0;
            std::string mName;
            bool mNested = true;

            bool operator==(const BinKey& right) const
            {
                return mHint == right.mHint && mNumber == right.mNumber && mMode == right.mMode && mName == right.mName
                    && mNested == right.mNested;
            }
        };

        struct Dispatcher
        {
            BinKey mKey;
            osg::ref_ptr<osg::StateSet> mStateSet;
            osg::ref_ptr<osg::Drawable> mDrawable;
            std::vector<Id> mBuckets;
            BinOrder mOrder = BinOrder::State;
            bool mSeparate = false;
        };

        struct Batch
        {
            Id mBucket;
            Id mMesh;
            std::uint32_t mResident = 0;
            Id mCommand = sInvalid;
            /// The frame its last resident left.
            unsigned int mIdle = 0;
        };

        struct Chunk
        {
            /// Records hold positions relative to this.
            osg::Vec3d mAnchor;
            Id mGeneration = 0;
            std::uint32_t mFirstInstance = 0;
            std::uint32_t mInstanceCount = 0;
            std::vector<std::pair<Id, std::uint32_t>> mBatchCounts;
            std::vector<Id> mMeshes;
            std::vector<Id> mMaterials;
            std::vector<OrderedStatic> mOrdered;
            /// Depth-sorted buckets among mOrdered, ascending.
            std::vector<Id> mDepthBuckets;
            /// Depth bucket items merged per bucket and cell.
            std::vector<DepthCenter> mDepthCenters;
            /// Whether mOrdered holds traversal-order statics.
            bool mTraversal = false;
            /// Depth-sorted items among mOrdered.
            std::uint32_t mDepthItems = 0;
            osg::BoundingSphered mBounds;
            std::uint32_t mCaptures = 0;
            GpuProducer mProducer = GpuProducer::Paged;
            unsigned int mMask = ~0u;
            /// A light's own model never casts.
            bool mFixture = false;
            /// Instance transforms at the last move.
            std::vector<osg::Matrixd> mPoses;
            /// Instance ranges a later record write keeps hidden.
            std::vector<std::pair<std::uint32_t, std::uint32_t>> mHidden;
        };

        struct GpuInstance
        {
            float mRows[3][4];
            float mBounds[4];
            float mLod[4];
            std::uint32_t mMeta[4];
            std::uint32_t mMaterial[4];
        };
        // Mirrors Instance in gpuscene_types.glsl.
        static_assert(sizeof(GpuInstance) == 112);
        static_assert(offsetof(GpuInstance, mBounds) == 48);
        static_assert(offsetof(GpuInstance, mMeta) == 80);
        static_assert(offsetof(GpuInstance, mMaterial) == 96);

        static GpuInstance makeRecord(
            const Instance& instance, const osg::Vec3d& origin, Id batch, Id slot, Id generation, GpuProducer producer);

        struct GpuPlacement
        {
            osg::Vec4f mOffset;
            std::array<std::uint32_t, 4> mMeta{};
        };
        static_assert(sizeof(GpuPlacement) == 32);

        struct GpuOcclusion
        {
            float mMin[3];
            std::uint32_t mPad0;
            float mMax[3];
            std::uint32_t mPad1;
        };
        static_assert(sizeof(GpuOcclusion) == 32);
        // Mirrors Occlusion in gpuscene_cull.comp.
        static_assert(offsetof(GpuOcclusion, mMax) == 16);

        static GpuOcclusion makeOcclusion(const Instance& instance);

        struct GpuBatch
        {
            std::uint32_t mFirstIndex;
            std::uint32_t mIndexCount;
            std::int32_t mBaseVertex;
            std::uint32_t mFirstSlot;
            std::uint32_t mCommand;
            std::uint32_t mOrdered;
            /// First drawn after a pipeline hold, as float bits.
            std::uint32_t mBorn;
            /// The bucket, then its command count.
            std::uint32_t mGate[2];
            /// Slots per view where fades split, else zero.
            std::uint32_t mSlots = 0;
        };
        // Mirrors Batch in gpuscene_types.glsl.
        static_assert(sizeof(GpuBatch) == 40);
        static_assert(offsetof(GpuBatch, mFirstSlot) == 12);
        static_assert(offsetof(GpuBatch, mCommand) == 16);

        struct GpuOrder
        {
            std::uint32_t mInstance;
            std::uint32_t mView;
        };
        static_assert(sizeof(GpuOrder) == 8);

        struct PendingMesh
        {
            Id mMesh = sInvalid;
            std::uint32_t mVertexOffset;
            std::uint32_t mIndexOffset;
            std::vector<std::uint8_t> mVertices;
            std::vector<std::uint32_t> mIndices;
            /// Skinning reads its own vertex copy.
            std::uint32_t mSourceOffset = sInvalid;
            /// A failed grow deferred it; its upload clears mFailed.
            bool mRetry = false;
            bool mWide = false;
            bool mVariant = false;
        };

        struct PendingInstances
        {
            Id mChunk = sInvalid;
            Id mGeneration = 0;
            std::uint32_t mFirst;
            std::vector<GpuInstance> mRecords;
            std::vector<GpuOcclusion> mOcclusion;
            /// Covers part of the chunk after its full records.
            bool mPatch = false;
        };

        struct GpuSkinMatrix
        {
            float mCols[3][4];
        };

        struct GpuSkinTask
        {
            std::uint32_t mSourceOffset;
            std::uint32_t mVertexOffset;
            std::uint32_t mVertexCount;
            std::uint32_t mMatrixOffset;
            std::uint32_t mFlags;
        };

        struct GpuSkinGroup
        {
            std::uint32_t mFirst;
            std::uint32_t mCount;
        };

        struct GpuSkinInfluence
        {
            std::uint32_t mBone;
            float mWeight;
        };
        // Mirrors gpuscene_skin.comp record layouts.
        static_assert(sizeof(GpuSkinMatrix) == 48);
        static_assert(sizeof(GpuSkinTask) == 20);
        static_assert(sizeof(GpuSkinGroup) == 8);
        static_assert(sizeof(GpuSkinInfluence) == 8);

        /// A rig's static half: its transform and bone run.
        struct GpuRigRecord
        {
            std::uint32_t mFirstBone;
            std::uint32_t mBoneCount;
            std::uint32_t mPad[2];
            float mCols[3][4];
        };

        /// Inverse bind and skeleton index; ~0u is a missing bone.
        struct GpuBoneRecord
        {
            float mCols[3][4];
            std::uint32_t mSkeleton;
            std::uint32_t mPad[3];
        };

        /// One pose run; the kind sits above the count.
        struct GpuPoseTask
        {
            std::uint32_t mMeta;
            std::uint32_t mOutput;
            std::uint32_t mSource;
            std::uint32_t mSkeleton;
        };
        // Mirrors gpuscene_pose.comp's records.
        static_assert(sizeof(GpuRigRecord) == 64);
        static_assert(sizeof(GpuBoneRecord) == 64);
        static_assert(sizeof(GpuPoseTask) == 16);
        static constexpr std::uint32_t sPoseLiteral = 1u << 24;

        struct SkinMesh
        {
            std::uint32_t mGroupFirst;
            std::uint32_t mGroupCount;
            std::uint32_t mInfluenceFirst;
            std::uint32_t mInfluenceCount;
            std::uint32_t mBoneCount;
            Id mRecord = sInvalid;
            std::uint32_t mBoneFirst = sInvalid;
            unsigned int mTransformGeneration = 0;
        };

        struct PendingSkin
        {
            Id mMesh = sInvalid;
            std::uint32_t mFirst;
            std::vector<std::uint32_t> mGroups;
            std::uint32_t mGroupFirst;
            std::vector<GpuSkinGroup> mGroupRanges;
            std::uint32_t mInfluenceFirst;
            std::vector<GpuSkinInfluence> mInfluences;
        };

        /// A rig record upload; bones ride the first one.
        struct PendingRig
        {
            Id mMesh = sInvalid;
            Id mRecord = sInvalid;
            std::uint32_t mBoneFirst = sInvalid;
            GpuRigRecord mData;
            std::vector<GpuBoneRecord> mBones;
        };

        struct SkinPose
        {
            unsigned int mFrame = 0;
            unsigned int mSnapshot = 0;
            std::uint32_t mFirst = 0;
            std::uint32_t mCount = 0;
        };

        /// What the pose compute forms one frame's poses from.
        struct PoseSource
        {
            std::vector<GpuSkinMatrix> mMatrices;
            std::vector<GpuPoseTask> mTasks;
            std::uint32_t mCount = 0;
            /// The longest task, in threads.
            std::uint32_t mWidest = 0;
        };

        struct SkinPoseFrame
        {
            std::mutex mMutex;
            unsigned int mFrame = 0;
            bool mValid = false;
            std::unordered_map<const void*, SkinPose> mPoses;
            std::unordered_map<const SceneUtil::Skeleton*, std::uint32_t> mSkeletons;
            PoseSource mSource;
        };

        struct RayBatch;

        struct SnapshotRange
        {
            std::uint32_t mFirstVertex = 0;
            std::uint32_t mVertexCount = 0;
            std::uint32_t mFirstIndex = 0;
            std::uint32_t mIndexCount = 0;
        };

        struct ParticleStorage;

        struct ParticleCommands
        {
            std::shared_ptr<ParticleStorage> mStorage;
            SceneUtil::ParticleBatch mBatch;
            SceneUtil::ParticleSystem* mSystem = nullptr;
        };

        struct ParticleRender
        {
            std::shared_ptr<ParticleStorage> mStorage;
            SceneUtil::ParticleView mView;
            std::uint32_t mFirst = 0;
        };

        /// A pack's bytes in a sealed buffer, by version.
        struct SealedPack
        {
            const SceneUtil::PackedGeometry* mPack = nullptr;
            std::uint64_t mVersion = 0;
            std::size_t mVertexBytes = 0;
            std::size_t mIndexCount = 0;
        };

        /// Snapshot buffers that keep their contents between frames.
        struct SealedBuffers
        {
            struct Free
            {
                std::vector<std::uint8_t> mVertices;
                std::vector<std::uint32_t> mIndices;
                std::vector<SealedPack> mPacks;
            };
            std::mutex mMutex;
            std::vector<Free> mFree;
        };

        struct SealedFrame
        {
            SealedFrame() = default;
            SealedFrame(const SealedFrame&) = delete;
            SealedFrame& operator=(const SealedFrame&) = delete;
            ~SealedFrame();

            std::shared_ptr<SealedBuffers> mPool;
            std::vector<SceneUtil::ParticleQuad> mParticles;
            std::vector<ParticleCommands> mSimulation;
            std::vector<ParticleRender> mParticleViews;
            std::uint32_t mParticleCount = 0;
            std::vector<std::uint8_t> mVertices;
            std::vector<std::uint32_t> mIndices;
            /// The packs in mVertices and mIndices, in order.
            std::vector<SealedPack> mPacks;
            std::vector<SnapshotRange> mRanges;
            PoseSource mPoses;
            /// The record thread takes it.
            mutable std::shared_ptr<RayBatch> mRays;
            std::uint32_t mInstanceExtent = 0;
        };

        struct ViewBytes
        {
            std::size_t mTotal = 0;
            std::size_t mSealed = 0;
            std::size_t mMaterial = 0;
            std::size_t mCaptureBatches = 0;
            std::size_t mCaptureCapacity = 0;
            std::size_t mCaptureEntries = 0;
        };

        struct ActorBatch;

        struct SkinUpdate
        {
            Id mMesh = sInvalid;
            std::uint32_t mGeneration = 0;
            SkinPose mPose;
        };

        /// What a view's clustered cull needs.
        struct ClusterState
        {
            std::vector<SceneUtil::PointLight> mLights;
            std::vector<std::uint32_t> mMasks;
            std::vector<int> mLightIds;
            std::string mMaskReason;
            osg::Matrixd mProjection;
            osg::Matrixd mViewInverse;
            osg::Vec2f mScreenRes;
            float mFar = 0.f;
            /// Clusters past this depth cap their lights.
            float mCapDepth = std::numeric_limits<float>::max();
            osg::Vec3i mGrid;
            std::uint32_t mWorkGroup = 0;
            std::uint32_t mPerCluster = 0;
            /// The frame the masks were read for.
            unsigned int mMaskFrame = 0;
        };

        struct ActorPart
        {
            osg::ref_ptr<osg::Drawable> mDrawable;
            osg::ref_ptr<osg::Geometry> mGeometry;
            SceneUtil::RigGeometry* mRig = nullptr;
            Id mTransform = sInvalid;
            Id mMesh = sInvalid;
            Id mMaterial = sInvalid;
            std::uint32_t mVertex = 0;
            std::uint32_t mPalette = 0;
            std::uint32_t mMatrixCount = 0;
            bool mClockwise = false;
        };

        /// A template's group ranges and weights, uploaded once.
        struct ActorTopology
        {
            std::vector<std::uint32_t> mWords;
            /// Word offset in the topology arena; sInvalid until uploaded.
            std::uint32_t mFirst = sInvalid;
        };

        struct PendingTopology
        {
            std::shared_ptr<ActorTopology> mTopology;
        };

        struct ActorBatch
        {
            struct Transform
            {
                osg::ref_ptr<osg::Transform> mNode;
                Id mParent;
            };
            std::vector<Transform> mTransforms;
            osg::ref_ptr<osg::Geometry> mGeometry;
            Id mMesh = sInvalid;
            Id mBucket = sInvalid;
            std::vector<ActorPart> mParts;
            std::shared_ptr<ActorTopology> mTopology;
            std::uint32_t mMatrixCount = 0;
            /// A palette entry a carried limb folds.
            struct Fold
            {
                std::uint32_t mEntry;
                /// The rig transform it folds under, or none.
                Id mRig;
            };
            /// The entries of the last limb folded.
            const osg::Node* mFoldLimb = nullptr;
            std::vector<Fold> mFolds;
        };

        struct DynamicInstance
        {
            SkinPose mPose;
            std::shared_ptr<const ActorBatch> mBatch;
            osg::ref_ptr<const osg::Geometry> mGeometry;
            osg::Matrixf mWorld;
            osg::Vec3f mCenter;
            float mRadius = 0.f;
            std::uint64_t mOrder = 0;
            Id mMesh = sInvalid;
            std::uint32_t mGeneration = 0;
            Id mBucket = sInvalid;
            Id mMaterial = sInvalid;
            Id mSnapshot = sInvalid;
            GpuKind mKind = GpuKind::Transform;
            GpuProducer mProducer = GpuProducer::Object;
            bool mLocalSlots = true;
            /// Drawn under a node with the effect mask.
            bool mEffect = false;
            /// The actor's opacity, one when it does not fade.
            float mFade = 1.f;
            /// The fading actor's group, zero for none.
            std::uint32_t mFadeGroup = 0;
            /// The actor receiver, one-based within its view.
            std::uint32_t mReceiver = 0;
        };

        struct ParticleSchedule
        {
            struct Node
            {
                osg::ref_ptr<osg::Node> mNode;
                osg::ref_ptr<osg::Callback> mCallback;
                osg::Matrixd mWorld;
                unsigned int mFrame = ~0u;
                std::vector<std::pair<osg::ref_ptr<osgParticle::Operator>, osg::ref_ptr<osgParticle::Operator>>>
                    mWeatherOperators;
            };
            ~ParticleSchedule();
            void begin(unsigned int frame);
            void setEnabled(bool enabled);

            std::vector<Node> mNodes;
            std::vector<std::size_t> mOrder;
            osg::observer_ptr<osg::Node> mAnchor;
            std::optional<unsigned int> mFrame;
            bool mAttached = true;
        };

        struct ParticleEntry
        {
            osg::ref_ptr<SceneUtil::ParticleSystem> mSystem;
            std::vector<osg::ref_ptr<const osg::StateSet>> mStates;
            std::shared_ptr<ParticleSchedule> mSchedule;
            osg::ref_ptr<osg::Group> mTail;
            osg::ref_ptr<osg::Group> mAnimation;
            osg::observer_ptr<const osg::Callback> mAnimationSource;
            std::size_t mAnimationState = 0;
            unsigned int mAnimationFrame = ~0u;
            unsigned int mDrawFrame = ~0u;
            /// The frame whose cull last found the attached path.
            unsigned int mPathFrame = ~0u;
            std::shared_ptr<ParticleStorage> mStorage;
            DynamicInstance mDraw;
            osg::Matrixd mWorld;
            Root mRoot = 0;
            /// The world epoch of the latest attached frame.
            unsigned int mEpoch = 0;
            bool mOutputDenied = false;
            bool mWeather = false;
            /// Drawn from the parked registry, so always attached.
            bool mParked = false;
            /// Why weather runs on the CPU; null on the GPU.
            const char* mFallback = nullptr;
            /// Weather's name in reports.
            std::string mName;
            /// Its object carries a light; unknown before a cull.
            std::optional<bool> mLit;
            /// Glow colour and cover for the material, bucket and generation.
            osg::Vec4f mGlow;
            std::tuple<Id, Id, std::uint32_t> mGlowKey{ sInvalid, sInvalid, 0 };
            struct Feedback
            {
                osg::BoundingBox mBounds;
                std::uint64_t mEnd = 0;
                std::uint64_t mBirths = 0;
                std::uint32_t mAlive = 0;
                std::uint32_t mOccupied = 0;
                bool mValid = false;
                bool mApplied = false;
            } mFeedback;
        };

        struct ParticleCapture
        {
            osg::ref_ptr<osg::Referenced> mSystem;
            osg::ref_ptr<osg::Geometry> mGeometry;
            osg::Matrixf mModelView;
            std::shared_ptr<ParticleStorage> mStorage;
        };

        struct CaptureBatch
        {
            struct Entry
            {
                Id mMesh = sInvalid;
                osg::ref_ptr<const osg::Geometry> mGeometry;
            };

            struct ChunkRef
            {
                Id mSlot = sInvalid;
                Id mGeneration = 0;
            };

            std::vector<Entry> mEntries;
            std::vector<ChunkRef> mChunks;
        };

        struct GpuView
        {
            std::array<osg::Vec4f, 16> mPlanes;
            osg::Vec4f mPixelSizeVector;
            osg::Vec4f mViewPoint;
            osg::Vec4f mParams;
            std::array<std::uint32_t, 4> mMeta;
            std::array<osg::Vec4f, 4> mViewProj;
            osg::Vec4f mSweep;
            osg::Vec4f mReceivers;
            osg::Vec4f mFade;
        };
        // Mirrors View in gpuscene_types.glsl.
        static_assert(sizeof(GpuView) == 432);
        static_assert(offsetof(GpuView, mPixelSizeVector) == 256);
        static_assert(offsetof(GpuView, mViewProj) == 320);
        static_assert(offsetof(GpuView, mSweep) == 384);
        static_assert(offsetof(GpuView, mReceivers) == 400);
        static_assert(offsetof(GpuView, mFade) == 416);

        struct ViewRecord
        {
            osg::Vec3d mOrigin;
            osg::Matrixd mRelativeView;
            osg::Matrixd mProjection;
            /// Cull traversal the records below belong to.
            const osgUtil::RenderStage* mStage = nullptr;
            /// The root whose entries this view records.
            Root mRoot = 0;
            /// Preview roots can override the world's active location profile.
            std::optional<bool> mLocationProfileActive;
            bool mHasParams = false;
            /// Culled by a frame dispatch.
            bool mDispatched = false;
            bool mPrepared = false;
            std::uint32_t mViewIndex = 0;
            std::vector<osg::Vec4f> mPlanes;
            osg::Vec4f mPixelSizeVector;
            float mSmallFeaturePixelSize = 0.f;
            osg::Vec3f mViewPoint;
            float mLodScale = 1.f;
            osg::Matrixf mViewProj;
            bool mOcclusion = false;
            bool mShadow = false;
            bool mWorldFace = false;
            /// Draws the main view's chunk crossfades.
            bool mCrossfades = false;
            bool mChunkSwaps = true;
            /// The sun cascade this view casts, or -1.
            int mCascade = -1;
            struct ChunkRef
            {
                std::uint64_t mOrder = 0;
                osg::Vec3f mOffset;
                Id mSlot = sInvalid;
                Id mGeneration = 0;
                std::uint32_t mOrderedCount = 0;
                /// The chunk's sphere around mOffset; negative is unknown.
                float mRadius = -1.f;
            };

            std::uint64_t mNextOrder = 0;
            ClusterState mCluster;
            std::vector<ChunkRef> mChunks;
            std::vector<OrderedStatic> mOrdered;
            std::vector<DynamicInstance> mDynamic;
            std::vector<osg::ref_ptr<const osg::Node>> mReceivers;
            /// Actor spheres a shadow view casts from.
            std::vector<osg::Vec4f> mActorBounds;
            std::vector<SkinUpdate> mSkins;
            std::unique_ptr<std::vector<ParticleCapture>> mParticles;
            /// World boxes of hot air over captured objects.
            std::vector<osg::BoundingBoxd> mHeat;
            std::shared_ptr<const SealedFrame> mFrame;
            std::shared_ptr<CaptureBatch> mCapture;
        };

        static bool isCulled(const ViewRecord& view, const osg::BoundingSphered& bound);
        static osg::Vec3f boundCenter(
            const osg::Geometry& geometry, const osg::Matrixd& world, const osg::Vec3d& origin);

        struct Vk;
        struct Textures;
        struct RayRequest;
        struct RaySkin;
        struct RayState;
        class RayReadOperation;

        using ViewKey = std::pair<unsigned int, const osg::Camera*>;

        struct PendingWork
        {
            std::vector<PendingMesh> mMeshes;
            std::vector<PendingInstances> mInstances;
            std::vector<PendingSkin> mSkins;
            std::vector<PendingRig> mRigs;
            std::vector<PendingTopology> mTopologies;
            std::vector<PendingMaterial> mMaterials;
            std::vector<PendingRetire> mRetired;
            std::vector<GpuBatch> mBatches;
            std::uint32_t mInstanceExtent = 0;
            std::uint32_t mSlotCount = 0;
            std::uint32_t mCommandCount = 0;
            /// Each bucket's first command and command count.
            std::vector<std::array<std::uint32_t, 2>> mBucketSpans;
            /// Depth-sorted buckets' spans among their own commands.
            std::vector<std::array<std::uint32_t, 2>> mDepthSpans;
            /// Batch, depth index and slab command per batch.
            std::vector<std::array<std::uint32_t, 4>> mDepthBatches;
            std::uint32_t mDepthCommandCount = 0;
            bool mBatchesRebuilt = false;
        };

        struct FrameUpdates
        {
            unsigned int mFrame = 0;
            std::vector<PendingInstances> mInstances;
            std::vector<PendingMaterial> mMaterials;
            std::vector<PendingRetire> mRetired;
        };

        using SurfacePath = std::vector<osg::ref_ptr<const osg::StateSet>>;

        enum class CullPass
        {
            Full,
            Seed,
            Resolve,
        };

        struct PathHash
        {
            using is_transparent = void;

            std::size_t operator()(const SurfacePath& path) const;
            std::size_t operator()(const std::vector<const osg::StateSet*>& path) const;
        };

        struct PathEqual
        {
            using is_transparent = void;

            bool operator()(const SurfacePath& left, const SurfacePath& right) const;
            bool operator()(const SurfacePath& left, const std::vector<const osg::StateSet*>& right) const;
            bool operator()(const std::vector<const osg::StateSet*>& left, const SurfacePath& right) const;
        };

        void rebuildBatches(PendingWork& work);
        Id getMeshLocked(const osg::Geometry& geometry, const osg::Geometry* source = nullptr, bool wide = false);
        /// @param wide Only record pairs answer.
        Id findMeshLocked(const osg::Geometry& geometry, bool reordered = false, bool wide = false);
        Id insertMeshLocked(
            const osg::Geometry& geometry, PendingMesh&& pending, bool skinSource = false, bool reordered = false);
        Id adoptPackedMeshLocked(const osg::Geometry& geometry, PendingMesh&& pending, bool reordered = false);
        Id chunkMeshLocked(const osg::Geometry& geometry, bool reordered, bool wide = false);
        bool readsUvSets(const osg::Program& program);
        /// Wide buckets need record pairs, even for shared sets.
        static bool packMesh(const osg::Geometry& geometry, PendingMesh& pending, bool wide);
        bool reordersLocked(Id bucket, GpuProducer producer) const;
        std::uint32_t meshLimitLocked() const;
        bool meshFitsLocked(std::uint32_t vertexCount, bool skinSource);
        Id refuseMeshLocked();
        void releaseMeshLocked(Id mesh);
        void queueMeshRelease(Id mesh);
        void queueMaterialRelease(Surface surface);
        void drainMeshReleasesLocked();
        void dropMeshLocked(Id mesh);
        void dropSkinLocked(Id mesh);
        void dropChunkDrawsLocked(Id slot, Id generation);
        /// Lowers resident counts; empty batches wait for release.
        void dropResidentsLocked(const std::vector<std::pair<Id, std::uint32_t>>& counts);
        /// Frees batches no chunk held for two frames.
        void drainBatchReleasesLocked(unsigned int frame);
        std::size_t evictMeshesLocked(unsigned int frame, std::size_t wanted);
        bool registerSkinLocked(Id mesh, const SceneUtil::RigGeometry& rig);
        bool queueSkinSource(Id mesh, const osg::Geometry& source);
        Surface getSurfaceLocked(const std::vector<const osg::StateSet*>& statePath, int order, MaterialUpdate updates,
            bool sharedUv, const std::shared_ptr<Terrain::CompositeMap>& composite = {});
        Id getBucketLocked(osg::StateSet& pipeline, const osg::Program& program, int order, bool liveUniforms = false,
            FadePhase fade = FadePhase::None);
        Id getActorBucket(Id bucket, bool full);
        /// Queues the bucket's release once nothing holds it.
        void dropBucketLocked(Id bucket);
        /// Frees buckets no frame in flight still draws.
        void drainBucketReleasesLocked(unsigned int frame);
        void releaseBucketLocked(Id bucket);
        /// The bucket's twin that discards on the fade pattern.
        Id getDitherBucketLocked(Id bucket);
        static bool dithers(const osg::StateSet& state);
        /// The bucket's twin that blends a fading actor.
        Id getFadeBucketLocked(Id bucket);
        static bool fades(const osg::StateSet& state);
        float actorFadeLocked(const osg::Node& actor) const;
        /// The nearest fading actor on the path, or null.
        std::pair<const osg::Node*, float> pathFadeLocked(const osg::NodePath& path) const;
        /// Shadow views dither the actor; the rest blend it.
        void fadeLocked(ViewRecord& view, DynamicInstance& instance, const osg::Node* actor, float fade);
        std::uint32_t receiverLocked(ViewRecord& view, const osg::Node& actor);
        std::unique_ptr<MaterialSource> makeSource(
            const std::vector<const osg::StateSet*>& statePath, const osg::Program& program, bool sharedUv) const;
        PendingMaterial makeMaterial(MaterialSource& source, Id index);
        void addMaterialLocked(Id material);
        void requestMaterialLocked(Id material);
        void dropMaterialLocked(Id material);
        void markMaterialLocked(Id material, unsigned int frame);
        void retireMaterialsLocked(unsigned int frame);
        void publishMaterialLocked(Id material);
        /// False for a published, reused or untaken id.
        bool liveMaterialLocked(Id material, std::uint32_t generation) const;
        /// Its emission reads as glowing, as surface.glsl.
        bool selfLitLocked(Id material) const;
        /// Refreshes the material's self-lit byte.
        void noteGlowLocked(Id material);
        /// Keeps a hot captured object's air for the main view.
        void addHeatLocked(ViewRecord& view, const DynamicInstance& instance, const osg::Geometry& geometry,
            const osg::Matrixd& world, const SceneUtil::ParticleSystem* particles) const;
        /// The hot air over a self-lit flat surface.
        std::optional<osg::BoundingBoxd> heatBoxLocked(
            Id material, const osg::BoundingBox& local, const osg::Matrixd& world) const;
        std::vector<osg::BoundingBoxd> heatBoxesLocked(const std::vector<Instance>& instances) const;
        /// Replaces a chunk slot's hot boxes and the count.
        void setChunkHeatLocked(Id slot, const std::vector<Instance>& instances);
        /// Keeps the main view's nearest hot boxes for its draws.
        void gatherHeatLocked(const ViewRecord& view);
        /// A mesh's glowing patches under one material, cached.
        const std::vector<SceneUtil::GlowPatch>* glowPatchesLocked(const Instance& instance);
        /// A chunk's glowing patches, less hidden instance ranges.
        void setChunkGlowLocked(Id slot, const std::vector<Instance>& instances, GpuProducer producer, bool fixture,
            const std::vector<std::pair<std::uint32_t, std::uint32_t>>& hidden = {});
        /// Keeps glowing patches near the main view's eye.
        void gatherGlowLocked(const ViewRecord& view);
        void gatherEmittersLocked(const osg::Vec3d& eye);
        osg::Vec4f particleGlowLocked(ParticleEntry& entry);
        void refreshMaterialLocked(Id material, unsigned int frame, bool samplers = false);
        void takePendingWork(PendingWork& work, unsigned int frame);
        /// False when the batch table could not grow.
        bool upload(PendingWork& work);
        /// @param meshes The mesh arenas failed to grow.
        void failUploads(PendingWork& work, bool meshes);
        osg::ref_ptr<osg::Node> buildTerrainChunk(
            Terrain::TerrainDrawable& drawable, const osg::Vec3d& worldOffset, bool lit);
        /// Bounds the retries of refused terrain per frame.
        bool takeTerrainRetry(unsigned int frame);
        GpuView makeView(const ViewRecord& record) const;
        void capture(osg::Node& node, SceneUtil::PositionAttitudeTransform* actor, GpuProducer producer,
            osg::Node::NodeMask mask, Root root);
        void removeActorLocked(SceneUtil::PositionAttitudeTransform& actor, std::vector<Id>* retired = nullptr);
        void restoreRigsLocked();
        void updateRigCullLocked();
        void recordRegisteredRigs(
            osgUtil::CullVisitor& cv, ViewRecord& view, bool nearFar, const osg::Matrix& modelView);
        CaptureBatch& captureBatch(ViewRecord& view);
        void addChunk(ViewRecord& view, Id slot, Id generation, unsigned int frame);
        void retainCapture(ViewRecord& view, Id mesh, const osg::Geometry& geometry);
        void retainParticle(ViewRecord& view, Id mesh, osg::Geometry& geometry, SceneUtil::ParticleSystem& particles,
            const osg::Matrixf& modelView);
        GpuState::Particles countParticlesLocked(const ViewRecord& view) const;
        bool dispatch(const std::vector<GpuView>& views, std::uint32_t instanceExtent,
            const std::vector<GpuPlacement>& placementData, std::uint32_t ordered, CullPass pass);
        bool record(osgUtil::CullVisitor& cv, osg::Geometry& geometry, bool updateMesh,
            const GpuCaptureCallback& callback, bool billboard, SceneUtil::RigGeometry* rig = nullptr,
            SceneUtil::ParticleSystem* particles = nullptr);
        bool recordLocked(osgUtil::CullVisitor& cv, osg::Geometry& geometry, bool updateMesh,
            const GpuCaptureCallback& callback, bool billboard, SceneUtil::RigGeometry* rig,
            SceneUtil::ParticleSystem* particles, const osg::NodePath& path,
            std::vector<const osg::StateSet*>& statePath, const osg::Matrixd& world, const osg::Matrixd& modelView,
            bool liveMaterial);
        bool recordRig(
            osgUtil::CullVisitor& cv, SceneUtil::RigGeometry& rig, const GpuCaptureCallback& callback, bool billboard);
        /// The frame's pose slot, cleared when the frame changes.
        SkinPoseFrame& poseFrameLocked(unsigned int frame);
        /// Copies the skeleton's bones once per frame.
        std::uint32_t skeletonPoseLocked(SkinPoseFrame& slot, const SceneUtil::Skeleton& skeleton);
        /// Queues the rig's record when missing or changed.
        bool ensureRigLocked(SceneUtil::RigGeometry& rig, Id mesh);
        /// Appends a rig task; false until the rig is ready.
        bool rigPoseLocked(SkinPoseFrame& slot, SceneUtil::RigGeometry& rig, Id mesh);
        static std::uint32_t appendLiteral(PoseSource& source, std::span<const GpuSkinMatrix> matrices);
        /// Columns of three, as the shaders read them.
        static void packMatrix(const osg::Matrixf& matrix, float (&cols)[3][4]);
        static GpuSkinMatrix packMatrix(const osg::Matrixf& matrix);
        bool getSkinPose(unsigned int frame, SceneUtil::RigGeometry& rig, Id mesh, SkinPose& out);
        bool getBatchPose(unsigned int frame, const ActorBatch& batch, SkinPose& out);
        /// Points the pose at a copy without the limb.
        void foldLimbPose(
            unsigned int frame, ActorBatch& batch, const osg::Node& limb, const osg::Matrixf& world, SkinPose& pose);
        /// Forms the frame's poses on the device.
        bool formPoses(const PoseSource& source);
        /// @param limb Skipped for the slot's own light.
        void recordActorBatch(osgUtil::CullVisitor& cv, ViewRecord& view, const std::shared_ptr<ActorBatch>& batch,
            const osg::Matrixf& world, const osg::Node* actor, float fade, const osg::Node* limb);
        /// A slot's light skips the limb holding it.
        static bool skipsCarried(osgUtil::CullVisitor& cv);
        bool runSkin(const std::vector<GpuSkinTask>& tasks, std::uint32_t maxVertices);
        bool applySkin(const std::vector<SkinUpdate>& skins, std::uint32_t poses, unsigned int frame);
        bool applyRaySkin(const RayBatch& batch);
        /// Returns whether the view's depth statics draw in slabs.
        bool prepareChunks(ViewRecord& record, std::span<GpuPlacement> placements, const osg::Vec4f& depthAxis,
            std::uint32_t view, bool orderFree, std::vector<OrderedItem>& ordered, bool slabbed = false) const;
        void listDepthBuckets(Chunk& chunk) const;
        void prepareDynamic(std::vector<std::vector<DynamicInstance>>& dynamic,
            const std::vector<osg::Vec4f>& depthAxes, unsigned int frame, std::size_t slot, const SealedFrame* sealed,
            std::vector<std::vector<OrderedItem>>& ordered);
        bool streamOrder(std::vector<std::vector<OrderedItem>>& ordered);
        /// @param mainView Classic's scene camera, split at the water.
        void prepareOrder(std::vector<std::vector<OrderedItem>>& ordered, std::uint32_t mainView);
        static bool joinsOrdered(const OrderedItem& previous, const OrderedItem& item);
        /// Run starts of consecutive joinable items, then the item count.
        static void collectOrderedRuns(const std::vector<OrderedItem>& view, std::vector<std::uint32_t>& starts);
        static void referenceOrder(std::vector<OrderedItem>& ordered, bool split);
        /// @param kept Set when blends follow the composite.
        void collectRanges(std::uint32_t view, const Clockwork::DrawPass& pass, std::vector<PreparedRange>& ranges,
            bool* kept = nullptr) const;
        void prepareCasting(std::vector<PreparedRange>& ranges, const Clockwork::DrawPass& pass) const;
        bool prepareCasting(PreparedRange& range, const Clockwork::DrawPass& pass, bool grass) const;
        void instanceCasting(
            const std::vector<osg::ref_ptr<osg::Program>>& programs, std::vector<osg::ref_ptr<osg::Program>>& list);
        ViewBytes viewBytesLocked() const;
        /// Palettes go into the frame's pose source.
        std::shared_ptr<RayBatch> makeRayBatchLocked(std::vector<RayRequest>&& requests, PoseSource& poses);
        bool runRay(std::shared_ptr<RayBatch>& batch);
        static RayHit decodeRay(const RayBatch& batch, std::size_t ray, const void* hit, bool valid);
        static void finishRay(
            const std::shared_ptr<RayState>& state, const RayBatch& batch, const void* hits, bool valid);
        void finishFrame();
        /// Admits main view buckets whose pipelines exist.
        void settlePipelines(std::vector<Id>& fresh, std::uint32_t buckets);
        /// Writes a counted frame's totals once its counts return.
        void reportCounts();
        /// Hands a finished slot's reasons to the trace.
        void readTrace();
        /// Completes the batch the device finished.
        void finishRays();

        friend class GpuCaptureCallback;
        friend class GpuParticleCallback;
        friend class GpuParticleRecorder;
        friend class GpuSceneNode;
        friend class GpuChunkNode;
        friend class GpuTerrainRetry;
        friend struct GpuSceneVkFixture;

        ViewRecord& cullRecord(osgUtil::CullVisitor& cv, unsigned int frame);
        void recordView(osgUtil::CullVisitor& cv, Root root, bool residents = true);
        /// World faces and slot blockers draw dynamic casters.
        void recordDynamicCasters(osgUtil::CullVisitor& cv);
        void advanceParticles(osgUtil::CullVisitor& cv, Root root);
        /// fallback names why reserving storage failed.
        std::shared_ptr<ParticleStorage> reserveParticles(
            SceneUtil::ParticleSystem& system, const char** fallback = nullptr);
        /// Logs weather's move to the CPU once.
        void noteWeatherPath(ParticleEntry& entry, const char* fallback);
        std::vector<GpuState::Weather> weatherParticles() const;
        void restoreParticles();
        void restoreParticles(const std::shared_ptr<ParticleStorage>& storage, bool deny = false);
        void simulateParticles(const std::vector<ParticleCommands>& commands);
        void recordParticleBounds(const std::vector<ParticleCommands>& commands, std::size_t slot);
        /// Uploads one bounds task per system; false without any.
        bool streamParticleBounds(const std::vector<ParticleCommands>& commands, std::size_t slot);
        /// Needs the streamed tasks visible to compute.
        void dispatchParticleBounds();
        /// Needs the dispatched bounds visible to copies.
        void copyParticleBounds();
        void readParticleBounds(std::size_t slot);
        void applyParticleBounds(ParticleEntry& entry);
        /// Forced retirement drops live particles too.
        bool retireParticles(ParticleEntry& entry, bool force = false);
        std::shared_ptr<ParticleReadback> readParticles(const std::shared_ptr<ParticleStorage>& storage = {});
        void closeParticleReader();
        std::unordered_map<SceneUtil::ParticleSystem*, ParticleEntry> mParticleSystems;
        /// A node on a parked object's particle paths.
        struct ParkedStep
        {
            osg::ref_ptr<osg::Node> mNode;
            /// The parent's world matrix, which holds the bound.
            osg::Matrixd mParent;
            /// The parent step; none for the insert.
            std::uint32_t mUp = ~0u;
            /// Runs a processor at its world matrix.
            osg::ref_ptr<osg::MatrixTransform> mHolder;
            /// A leaf's path from the light manager.
            osg::NodePath mPath;
            /// The LOD nodes on a processor's path.
            osg::NodePath mLods;
            /// An emitter whose particle system world stays fixed.
            NifOsg::Emitter* mEmitter = nullptr;
            osg::Matrixd mSystemInverse;
            /// The child index under a parent LOD.
            std::uint32_t mLodChild = ~0u;
            /// A processor below an LOD node.
            bool mUnderLod = false;
        };
        struct ParkedObject
        {
            osg::observer_ptr<osg::Node> mInsert;
            std::vector<ParkedStep> mSteps;
        };
        std::vector<ParkedObject> mParkedObjects;
        void removeParkedLocked(const osg::Node& insert);
        /// Walks registered paths as the cull traversal would.
        void recordParked(
            osgUtil::CullVisitor& cv, const ViewRecord& view, const osg::Matrixd& modelView, bool nearFar);
        void recordParkedDraw(osgUtil::CullVisitor& cv, const ViewRecord& view, const ParkedStep& step,
            const osg::Matrixd& modelView, bool nearFar);
        void runParkedProcessor(
            osgUtil::CullVisitor& cv, const ParkedStep& step, const osg::Matrixd& modelView, bool direct);
        /// Weather systems the GPU path refused, by name.
        std::vector<std::pair<osg::observer_ptr<SceneUtil::ParticleSystem>, std::string>> mWeatherRefused;
        /// The world's manager for root zero.
        SceneUtil::LightManager* rootLightsLocked(Root root) const;
        void markChunk(osgUtil::CullVisitor& cv, Id slot, Id generation, bool lit);
        void releaseChunk(GpuChunkNode& node, Id slot);
        void releaseChunkLocked(Id slot);
        void drainChunkReleasesLocked(unsigned int frame);
        struct PendingChunkRelease
        {
            Id mSlot;
            unsigned int mFrame;
        };
        std::vector<PendingChunkRelease> mPendingChunkReleases;
        ChunkFades mChunkFades;
        /// The main view's fade clock, frame time and frustum.
        double mFadeTime = 0;
        double mFadeStamp = 0;
        std::vector<osg::Vec4f> mFadePlanes;
        osg::Vec3d mFadeOrigin;
        void fadeChunksLocked(ViewRecord& main, std::span<ViewRecord* const> inheriting, unsigned int frame);
        void removeResidentLocked(GpuChunkNode& chunk);
        void update(unsigned int frame);
        void refreshLiveMaterials(osg::NodeVisitor& nv);
        osg::BoundingSphere getResidentBound() const;

        Shader::ShaderManager& mShaderManager;
        SceneUtil::LightManager* mLightManager = nullptr;
        osg::ref_ptr<const SceneUtil::Material> mDefaultMaterial;
        std::atomic<std::uint64_t> mMaterialRevision{ 0 };
        std::atomic<bool> mSupported{ false };
        std::atomic<Id> mShadowDispatcher{ sInvalid };
        bool mDisconnected = false;
        std::atomic<bool> mEnabled{ true };
        std::atomic<bool> mOcclusionEnabled{ false };
        std::atomic<bool> mHeatHaze{ true };
        std::atomic<bool> mWantPyramid{ false };
        std::atomic<float> mSunVisibility{ 0.f };
        /// setLayers' outcome: -1 before a frame, else 0 or 1.
        std::atomic<int> mLayersDrawn{ -1 };
        mutable std::mutex mPyramidMutex;
        std::vector<Clockwork::PyramidLevel> mPyramidLevels;
        mutable std::mutex mSlotGridMutex;
        std::vector<std::uint32_t> mSlotGridWords;
        std::atomic<bool> mWantTables{ false };
        mutable std::mutex mTableMutex;
        /// The main view's cluster state a capture keeps.
        ClusterState mLightTable;
        /// Twelve words per instance, then a reason per view.
        std::vector<std::uint32_t> mTableRows;
        std::vector<std::uint32_t> mTableReasons;
        std::uint32_t mTableInstances = 0;
        std::uint32_t mTableViews = 0;
        std::atomic<Diagnostics::TraceRecorder*> mTrace{ nullptr };
        /// Held while the record thread uses the recorder.
        std::mutex mTraceMutex;
        std::atomic<unsigned int> mNightDayMode{ 0 };
        std::atomic<float> mFadeDistance{ 0.f };
        std::atomic<float> mFadeClock{ 0.f };
        std::atomic<unsigned int> mLastNightDayMode{ 0 };
        std::atomic<float> mNightDaySwitched{ 0.f };
        struct Birth
        {
            osg::observer_ptr<const osg::Node> mNode;
            const osg::Node* mKey = nullptr;
            float mStart = 0.f;
        };
        /// Loaded objects still fading in, under mMutex.
        std::vector<Birth> mBirths;
        std::atomic<unsigned int> mStaticRevision{ 0 };
        /// A lookup key, never dereferenced.
        std::atomic<const osg::Geometry*> mWaterSurface{ nullptr };
        osg::ref_ptr<GpuSceneNode> mNode;
        /// Ordered pass dispatchers under one opaque bin.
        osg::ref_ptr<osg::Group> mOrderedNode;

        mutable std::mutex mMutex;
        std::unordered_map<const osg::Geometry*, Id> mMeshIds;
        /// Free-order chunk meshes, keyed apart from mMeshIds.
        std::unordered_map<const osg::Geometry*, Id> mReorderedIds;
        /// Wide packs of narrow geometry, by geometry and order.
        std::map<std::pair<const osg::Geometry*, bool>, Id> mWideIds;
        std::vector<Mesh> mMeshes;
        std::vector<Id> mFreeMeshes;
        RangeAllocator mVertices;
        /// UV records of wide meshes, outside the vertex budget.
        std::atomic<std::uint32_t> mWideRecords{ 0 };
        RangeAllocator mSkinVertices;
        RangeAllocator mIndices;
        /// Vertex byte eviction target, zero unlimited; inserts may pass it.
        std::size_t mMeshBudgetBytes = 0;
        /// Draw thread cap after a failed grow.
        std::atomic<std::size_t> mMeshCapBytes{ 0 };
        /// Texture budget and reserved bytes at the capped grow.
        std::pair<std::size_t, std::size_t> mMeshCapInputs;
        /// Meshes past the capped arena, requeued when the cap lifts.
        std::vector<PendingMesh> mFailedMeshes;
        std::uint64_t mMeshEvictions = 0;
        std::uint64_t mMeshRefusals = 0;
        unsigned int mEvictSweepFrame = std::numeric_limits<unsigned int>::max();
        unsigned int mTerrainRetryFrame = std::numeric_limits<unsigned int>::max();
        unsigned int mTerrainRetries = 0;
        bool mMeshBudgetWarned = false;
        bool mGrowthWarned = false;
        /// Users dropped by callbacks dying under mMutex.
        std::mutex mReleaseMutex;
        std::vector<Id> mPendingReleases;
        std::vector<Surface> mPendingMaterialReleases;
        RangeAllocator mSkinGroups;
        RangeAllocator mSkinInfluences;
        RangeAllocator mRigRecords;
        RangeAllocator mRigBones;
        RangeAllocator mTopologyWords;
        /// Marks paths whose geometry keeps its own UV sets.
        osg::ref_ptr<osg::StateSet> mOwnUvState = new osg::StateSet;
        std::unordered_map<SurfacePath, Surface, PathHash, PathEqual> mSurfaces;
        /// Paths without a material, by last use.
        std::unordered_map<SurfacePath, unsigned int, PathHash, PathEqual> mFailedSurfaces;
        /// Programs whose failure the log already names.
        std::unordered_set<const osg::Program*> mReportedPrograms;
        std::vector<Bucket> mBuckets;
        std::vector<Id> mFreeBuckets;
        struct PendingBucketRelease
        {
            Id mBucket;
            unsigned int mFrame;
        };
        std::vector<PendingBucketRelease> mPendingBucketReleases;
        /// The state a released bucket keeps.
        osg::ref_ptr<osg::StateSet> mFreeState = new osg::StateSet;
        /// Buckets the record thread has not seen.
        std::vector<Id> mFreshBuckets;
        /// Reused ids whose record thread state starts over.
        std::vector<Id> mRecycledBuckets;
        const osg::Camera* mPrepassCamera = nullptr;
        /// A camera whose subgraph holds a dispatcher.
        struct Dispatching
        {
            unsigned int mFrame = 0;
            Root mRoot = 0;
            osg::ref_ptr<const osg::StateSet> mBaseState;
        };
        std::map<std::pair<const osg::Camera*, const osgUtil::CullVisitor*>, Dispatching> mDispatchingViews;
        struct RigEntry
        {
            osg::ref_ptr<SceneUtil::RigGeometry> mRig;
            SceneUtil::PositionAttitudeTransform* mActor;
            Id mMesh = sInvalid;
            Surface mSurface;
            osg::ref_ptr<SceneUtil::LightListCallback> mLightList;
            osg::ref_ptr<osg::Node> mLightNode;
            Root mRoot = 0;
            bool mBatched = false;
        };
        /// The nodes of the roots past the world.
        std::vector<osg::ref_ptr<GpuSceneNode>> mRoots;
        /// Their light managers, released with them.
        std::vector<SceneUtil::LightManager*> mRootLights;
        std::vector<RigEntry> mRigRegistry;
        std::unordered_map<const SceneUtil::PositionAttitudeTransform*, std::vector<std::shared_ptr<ActorBatch>>>
            mActorBatches;
        std::vector<std::shared_ptr<const ActorBatch>> mRetiredBatches;
        std::vector<std::weak_ptr<ActorBatch>> mActorTemplates;
        std::map<std::pair<Id, bool>, Id> mActorBuckets;
        std::map<Id, Id> mDitherBuckets;
        std::map<Id, Id> mFadeBuckets;
        std::vector<std::pair<const osg::Node*, float>> mActorFades;
        struct ActorSnapshot
        {
            std::uint32_t mMask = 0;
            osg::Matrixd mWorld;
        };
        /// Update-thread copies for draw-thread rays.
        std::unordered_map<const SceneUtil::PositionAttitudeTransform*, ActorSnapshot> mActorSnapshots;
        std::vector<RayRequest> mPendingRays;
        bool mRayInvalidate = false;
        RayId mNextRay = 0;
        std::shared_ptr<RayState> mRayState;
        /// Outlives the scene for callbacks that die later.
        struct CaptureLife
        {
            std::mutex mMutex;
            GpuScene* mScene = nullptr;
        };
        std::shared_ptr<CaptureLife> mCaptureLife;
        struct ParticleLife
        {
            std::mutex mMutex;
            std::condition_variable mIdle;
            GpuScene* mScene = nullptr;
            unsigned int mReaders = 0;
        };
        std::shared_ptr<ParticleLife> mParticleLife;
        std::shared_ptr<SealedBuffers> mSealedBuffers = std::make_shared<SealedBuffers>();
        std::atomic<bool> mRaySupported{ false };
        PostProcessor* mPostProcessor = nullptr;
        osg::ref_ptr<osg::Drawable> mPrepassDrawable;
        std::vector<osg::StateAttribute::GLMode> mDeltaModes;
        std::vector<osg::StateAttribute::TypeMemberPair> mDeltaAttributes;
        std::vector<Dispatcher> mDispatchers;
        std::vector<PendingMaterial> mMaterials;
        std::vector<std::unique_ptr<MaterialSource>> mMaterialSources;
        std::vector<unsigned int> mMaterialFrames;
        std::vector<bool> mMaterialRequested;
        enum class MaterialState : std::uint8_t
        {
            Active,
            Queued,
            Published,
        };
        std::vector<std::uint32_t> mMaterialUsers;
        std::vector<unsigned int> mMaterialLast;
        std::vector<MaterialState> mMaterialStates;
        /// Publication bumps it; a held surface must match.
        std::vector<std::uint32_t> mMaterialGenerations;
        /// One when a material reads as self-lit.
        std::vector<std::uint8_t> mMaterialGlow;
        /// World boxes of air over each chunk's self-lit floors.
        std::vector<std::vector<osg::BoundingBoxd>> mChunkHeat;
        /// Resident chunks with hot air over them.
        std::uint32_t mHotChunks = 0;
        /// A chunk's glowing patch in world space.
        struct WorldGlow
        {
            osg::Vec3d mCentre;
            osg::Vec3f mNormal;
            osg::Vec3f mAcross;
            osg::Vec3f mAlong;
            osg::Vec3f mFlux;
            /// Night-day modes; zero means always.
            unsigned int mModes = 0;
            /// The chunk instance it came from.
            std::uint32_t mInstance = 0;
        };
        std::vector<std::vector<WorldGlow>> mChunkGlow;
        /// Chunks holding glowing patches.
        std::uint32_t mGlowChunks = 0;
        struct GlowMesh
        {
            /// Keeps the key's address from reuse.
            osg::ref_ptr<const osg::Geometry> mGeometry;
            std::uint32_t mGeneration = 0;
            std::vector<SceneUtil::GlowPatch> mPatches;
        };
        std::map<std::pair<const osg::Geometry*, Id>, GlowMesh> mGlowMeshes;
        /// Published ids whose final retirement passed.
        std::vector<Id> mFreeMaterials;
        /// Slots the sweeps visit; published ids leave.
        std::vector<Id> mActiveMaterials;
        struct LiveMaterials
        {
            osg::ref_ptr<osg::StateSet> mStateSet;
            std::vector<osg::ref_ptr<osg::Callback>> mUpdaters;
            std::vector<Id> mMaterials;
        };
        /// Resident materials whose records animate.
        std::map<std::vector<std::uintptr_t>, LiveMaterials> mLiveMaterials;
        unsigned int mLiveFrame = 0;
        std::vector<SurfacePath> mMaterialPaths;
        unsigned int mLifetimeFrame = 0;
        /// Shadow casting programs indexed by alpha function.
        std::vector<osg::ref_ptr<osg::Program>> mCastingProgramList;
        std::vector<osg::ref_ptr<osg::Program>> mBlockerProgramList;
        std::vector<osg::ref_ptr<osg::Program>> mGrassProgramList;
        std::vector<osg::ref_ptr<osg::Program>> mColourProgramList;
        std::vector<osg::ref_ptr<osg::Program>> mGrassColourProgramList;
        osg::ref_ptr<osg::Stats> mStats;
        std::map<std::pair<Id, Id>, Id> mBatchIds;
        std::vector<Batch> mBatches;
        std::vector<Id> mFreeBatches;
        /// Batches whose residents reached zero.
        std::vector<Id> mIdleBatches;
        std::vector<Chunk> mChunks;
        std::vector<Id> mFreeChunks;
        std::unordered_set<GpuChunkNode*> mChunkNodes;
        struct Resident
        {
            Id mSlot;
            Id mGeneration;
            bool mLit;
        };

        /// One caster change the cache reads.
        struct CasterChange
        {
            unsigned int mRevision = 0;
            osg::BoundingSphered mBounds;
            float mMotion = 0.f;
        };

        /// An object world shadow views draw by node.
        struct DynamicCaster
        {
            osg::observer_ptr<osg::Node> mNode;
            osg::BoundingSphered mBounds;
            /// Boxes of the drawables world faces draw.
            std::vector<SceneUtil::WorldPart> mParts;
            /// Parts seen moving; only they hold a light.
            std::vector<bool> mMoved;
            std::vector<SceneUtil::WorldPart> mHousing;
            std::size_t mPose = 0;
            /// Polls its pose has held.
            unsigned int mHeld = 0;
            bool mCasting = false;
            /// Its pose changed since it last cast.
            bool mMoving = false;
        };

        static bool worldCaster(const Chunk& chunk);
        void noteCasterChange(const Chunk& chunk, const osg::BoundingSphered& bounds,
            float motion = std::numeric_limits<float>::infinity());
        void pushCasterChange(
            const osg::BoundingSphered& bounds, float motion = std::numeric_limits<float>::infinity());
        void pollDynamicCastersLocked();
        void pollDynamicCasterLocked(DynamicCaster& entry);
        std::vector<DynamicCaster> mDynamicCasters;
        std::size_t mCasterCursor = 0;
        std::vector<Resident> mResidents;
        std::deque<CasterChange> mCasterChanges;
        unsigned int mCasterRevision = 0;
        std::vector<GpuChunkNode*> mResidentNodes;
        Id mNextGeneration = 1;
        RangeAllocator mInstances;
        std::deque<PendingMesh> mPendingMeshes;
        std::vector<PendingInstances> mPendingInstances;
        std::deque<PendingSkin> mPendingSkins;
        std::deque<PendingRig> mPendingRigs;
        std::deque<PendingTopology> mPendingTopologies;
        std::vector<PendingMaterial> mPendingMaterials;
        std::vector<PendingRetire> mPendingRetired;
        std::deque<FrameUpdates> mFrameUpdates;
        std::vector<std::pair<osg::ref_ptr<osg::Drawable>, bool>> mPendingDrawables;
        bool mBatchesDirty = false;
        bool mBoundDirty = false;
        /// Released chunks leave the bound too large.
        bool mResidentBoundStale = false;
        osg::BoundingSphered mResidentBound;
        std::map<ViewKey, ViewRecord> mViews;
        std::vector<std::shared_ptr<CaptureBatch>> mCaptureBatches;
        std::vector<osg::observer_ptr<GpuCaptureCallback>> mCaptureCallbacks;
        /// Size that triggers the next compaction.
        std::size_t mCaptureWatermark = 1024;

        unsigned int mUpdateFrame = 0;
        std::unordered_set<const osg::Geometry*> mUpdatedMeshes;
        unsigned int mDispatchFrame = 0;
        unsigned int mMaskFrame = 0;
        SlotDraws mSlotDraws{};
        std::uint32_t mDispatchedViews = 0;
        std::unordered_map<Id, SkinMesh> mSkinMeshes;
        std::array<SkinPoseFrame, 4> mSkinPoseFrames;
        std::atomic<bool> mSkinSupported{ true };
        std::atomic<bool> mParticleSupported{ false };
        std::atomic<bool> mSkyEnabled{ true };
        unsigned int mParticleEpoch = 0;
        GpuState::Particles mMainParticles;
        std::size_t mParticleBufferLimit = 0;
        std::atomic<std::size_t> mDynamicCount{ 0 };
        std::atomic<std::size_t> mDynamicCommands{ 0 };
        std::atomic<bool> mFirstPersonDrawn{ false };
        std::atomic<bool> mCastersRecorded{ true };
        std::atomic<std::size_t> mTextureHandles{ 0 };
        std::atomic<std::size_t> mResidentScans{ 0 };
        std::atomic<std::size_t> mViewRecords{ 0 };

        std::unique_ptr<Vk> mVk;
        std::unique_ptr<Textures> mTextures;
    };

    struct GpuGeometry
    {
        osg::ref_ptr<const osg::Geometry> mGeometry;
        GpuScene::Surface mSurface;
        osg::Matrixd mMatrix;
        osg::BoundingBox mBounds;
        const osg::LOD* mLod = nullptr;
        unsigned int mLodChild = 0;
        osg::Vec3d mLodCenter;
        float mLodScale = 1.f;
        const osg::Drawable* mDrawable = nullptr;
        unsigned int mModes = 0;
        /// Under an alpha controller; keeps the paged copy rules.
        bool mCopyRules = false;
    };

    struct GpuTemplate
    {
        std::vector<GpuGeometry> mGeometries;
        std::unordered_set<const osg::Drawable*> mClaimed;
        bool mLegacy = false;
        /// Some geometry keeps the copy's visibility rules.
        bool mCopyRules = false;
    };
}

#endif
