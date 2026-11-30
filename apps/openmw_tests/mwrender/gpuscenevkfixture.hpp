#ifndef OPENMW_OPENMW_TESTS_MWRENDER_GPUSCENEVKFIXTURE_H
#define OPENMW_OPENMW_TESTS_MWRENDER_GPUSCENEVKFIXTURE_H

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/gpuscenevk.hpp>

#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/Matrixf>
#include <osg/Program>
#include <osg/Stats>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osgUtil/CullVisitor>
#include <osgUtil/SceneView>

#include <gtest/gtest.h>

namespace MWRender
{
    /// Reaches the device half the renderer owns.
    struct GpuSceneVkFixture
    {
        static auto reserveParticles(GpuScene& scene, SceneUtil::ParticleSystem& system)
        {
            return scene.reserveParticles(system);
        }

        static auto& particleEntry(GpuScene& scene, SceneUtil::ParticleSystem& system)
        {
            return scene.mParticleSystems.at(&system);
        }

        static void setParticleSupported(GpuScene& scene, bool supported)
        {
            scene.mParticleSupported.store(supported, std::memory_order_relaxed);
        }

        static void recordParticleBounds(GpuScene& scene, const GpuScene::ParticleReadback& request, std::size_t slot)
        {
            scene.recordParticleBounds(request.mCommands, slot);
        }

        static void applyParticleBounds(GpuScene& scene, SceneUtil::ParticleSystem& system, std::size_t slot)
        {
            scene.readParticleBounds(slot);
            scene.applyParticleBounds(scene.mParticleSystems.at(&system));
        }

        using Instance = GpuScene::GpuInstance;
        using SceneInstance = GpuScene::Instance;
        using PendingInstances = GpuScene::PendingInstances;
        using SkinUpdate = GpuScene::SkinUpdate;
        using Batch = GpuScene::GpuBatch;
        using Placement = GpuScene::GpuPlacement;
        using View = GpuScene::GpuView;
        using Vertex = SceneUtil::PackedVertex;
        using SkinTask = GpuScene::GpuSkinTask;
        using SkinMatrix = GpuScene::GpuSkinMatrix;
        using PoseTask = GpuScene::GpuPoseTask;
        using Pose = GpuScene::SkinPose;
        using ActorBatch = GpuScene::ActorBatch;
        using ActorPart = GpuScene::ActorPart;
        using PoseSource = GpuScene::PoseSource;
        using SkinGroup = GpuScene::GpuSkinGroup;
        using SkinInfluence = GpuScene::GpuSkinInfluence;
        using RayBatch = GpuScene::RayBatch;
        using Pending = GpuScene::PendingMaterial;
        using Retire = GpuScene::PendingRetire;
        using Work = GpuScene::PendingWork;
        using Bytes = GpuScene::ViewBytes;
        using FrameUpdates = GpuScene::FrameUpdates;
        using Device = GpuScene::Vk;
        using Occlusion = GpuScene::GpuOcclusion;
        using Pass = GpuScene::CullPass;
        using Arena = GpuScene::Vk::Arena;
        using BinOrder = GpuScene::BinOrder;
        using DrawSource = GpuScene::DrawSource;
        using WaterSide = GpuScene::WaterSide;
        using FadePhase = GpuScene::FadePhase;
        using Item = GpuScene::OrderedItem;
        using Range = GpuScene::PreparedRange;
        using LayerRound = GpuScene::LayerRound;
        using Bucket = GpuScene::Bucket;
        using Chunk = GpuScene::Chunk;
        using Dynamic = GpuScene::DynamicInstance;
        using Mesh = GpuScene::Mesh;
        using Record = GpuScene::ViewRecord;
        using Sealed = GpuScene::SealedFrame;
        using Capture = GpuScene::CaptureBatch;
        using Cluster = GpuScene::ClusterState;
        static constexpr std::uint32_t sSlabs = GpuScene::sSlabs;
        static constexpr std::uint32_t sSlabItems = GpuScene::sSlabItems;

        static bool particleReaderClosed(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mParticleLife->mMutex);
            return scene.mParticleLife->mScene == nullptr;
        }

        static GpuSceneVkFixture::Device& device(GpuScene& scene) { return *scene.mVk; }

        /// Queued uploads with their meshes' reorder flags.
        static auto pendingMeshes(GpuScene& scene)
        {
            const std::lock_guard<std::mutex> lock(scene.mMutex);
            std::vector<std::pair<bool, GpuScene::PendingMesh>> result;
            result.reserve(scene.mPendingMeshes.size());
            for (const GpuScene::PendingMesh& pending : scene.mPendingMeshes)
                result.emplace_back(scene.mMeshes[pending.mMesh].mReordered, pending);
            return result;
        }

        /// One render's view stage inputs.
        struct ParticleViewParams
        {
            VkDeviceAddress mStates;
            VkDeviceAddress mView;
            VkDeviceAddress mSlots;
            VkDeviceAddress mQuads;
            std::uint32_t mCapacity;
            std::uint32_t mQuadBase;
        };

        /// One render through a one-task view table.
        static bool dispatchParticleView(
            GpuSceneVkFixture::Device& device, const ParticleViewParams& params, std::uint32_t groups)
        {
            struct Task
            {
                VkDeviceAddress mStates;
                VkDeviceAddress mView;
                VkDeviceAddress mSlots;
                std::uint32_t mCapacity;
                std::uint32_t mQuadBase;
                std::uint32_t mFirstGroup;
                std::uint32_t mGroups;
            };
            const Task task{ params.mStates, params.mView, params.mSlots, params.mCapacity, params.mQuadBase, 0,
                groups };
            device.barrier();
            if (device.stream(device.mParticleViews, &task, sizeof(task)) == 0)
                return false;
            device.barrier();
            struct Push
            {
                VkDeviceAddress mTasks;
                VkDeviceAddress mQuads;
                std::uint32_t mTaskCount;
                std::uint32_t mFirstGroup;
            };
            const Push push{ device.mParticleViews.mAddress, params.mQuads, 1, 0 };
            return device.dispatch(GpuScene::Vk::StageParticleView, &push, sizeof(push), groups, 1);
        }

        /// One system's bounds stage inputs.
        struct ParticleBoundsTask
        {
            VkDeviceAddress mStates;
            std::uint32_t mCapacity;
            std::uint32_t mPadding;
        };

        /// Every system in one dispatch, results in task order.
        static bool dispatchParticleBounds(
            GpuSceneVkFixture::Device& device, std::span<const ParticleBoundsTask> tasks, VkDeviceAddress bounds)
        {
            device.barrier();
            if (device.stream(device.mParticleBounds, tasks.data(), tasks.size_bytes()) == 0)
                return false;
            device.barrier();
            struct Push
            {
                VkDeviceAddress mTasks;
                VkDeviceAddress mBounds;
                std::uint32_t mFirstTask;
                std::uint32_t mPadding;
            };
            const Push push{ device.mParticleBounds.mAddress, bounds, 0, 0 };
            return device.dispatch(
                GpuScene::Vk::StageParticleBounds, &push, sizeof(push), static_cast<std::uint32_t>(tasks.size()), 1);
        }

        static bool dispatchParticleBounds(
            GpuSceneVkFixture::Device& device, VkDeviceAddress states, VkDeviceAddress bounds, std::uint32_t capacity)
        {
            const ParticleBoundsTask task{ states, capacity, 0 };
            return dispatchParticleBounds(device, std::span<const ParticleBoundsTask>(&task, 1), bounds);
        }

        static unsigned int dispatchFrame(const GpuScene& scene) { return scene.mDispatchFrame; }

        static bool dispatch(GpuScene& scene, const std::vector<View>& views, std::uint32_t extent,
            const std::vector<Placement>& placements, std::uint32_t ordered = 0, Pass pass = Pass::Full)
        {
            if (!scene.mVk->resizeViews(static_cast<std::uint32_t>(views.size()), extent, ordered))
                return false;
            scene.mVk->mSetStale = true;
            return scene.dispatch(views, extent, placements, ordered, pass);
        }

        /// A captured frame's cull, with rows and reasons.
        static bool dispatchTables(GpuScene& scene, const std::vector<View>& views, std::uint32_t extent,
            const std::vector<Placement>& placements)
        {
            scene.wantTables();
            if (scene.mVk->mReasonPipeline == VK_NULL_HANDLE)
                return false;
            if (!scene.mVk->resizeViews(static_cast<std::uint32_t>(views.size()), extent, 0, true))
                return false;
            scene.mVk->mTablesFrame = true;
            scene.mVk->mSetStale = true;
            return scene.dispatch(views, extent, placements, 0, Pass::Full);
        }

        /// A traced frame's cull; view zero is the main view.
        static bool dispatchTrace(GpuScene& scene, const std::vector<View>& views, std::uint32_t extent,
            const std::vector<Placement>& placements, unsigned int frame)
        {
            Device& device = *scene.mVk;
            if (!device.buildReasons(scene)
                || !device.resizeViews(static_cast<std::uint32_t>(views.size()), extent, 0, true))
                return false;
            device.mTracing = true;
            device.mTracedFrame = frame;
            device.mTally.mMainView = 0;
            device.mSetStale = true;
            return scene.dispatch(views, extent, placements, 0, Pass::Full);
        }

        static void readTrace(GpuScene& scene) { scene.readTrace(); }

        static std::vector<std::uint32_t> reasons(GpuScene& scene) { return scene.mTableReasons; }

        static std::vector<std::uint32_t> rows(GpuScene& scene) { return scene.mTableRows; }

        static bool skin(GpuScene& scene, const std::vector<SkinTask>& tasks, const std::vector<SkinMatrix>& matrices)
        {
            Device& device = *scene.mVk;
            if (device.stream(device.mSkinMatrix, matrices.data(), matrices.size() * sizeof(SkinMatrix)) == 0)
                return false;
            device.barrier();
            return scene.runSkin(tasks, 3);
        }

        static bool ray(GpuScene& scene, std::shared_ptr<RayBatch>& batch) { return scene.runRay(batch); }

        static osg::Vec3f center(const osg::Geometry& geometry, const osg::Matrixd& world, const osg::Vec3d& origin)
        {
            return GpuScene::boundCenter(geometry, world, origin);
        }

        static GpuScene::Id bucket(GpuScene& scene, osg::StateSet& state, const osg::Program& program)
        {
            return scene.getBucketLocked(state, program, 0);
        }

        static GpuScene::Id fadeBucket(GpuScene& scene, GpuScene::Id bucket)
        {
            return scene.getFadeBucketLocked(bucket);
        }

        static bool chunks(GpuScene& scene, Record& record, std::span<Placement> placements, const osg::Vec4f& axis,
            std::uint32_t view, std::vector<Item>& items, bool orderFree = false, bool slabbed = false)
        {
            return scene.prepareChunks(record, placements, axis, view, orderFree, items, slabbed);
        }

        static void depthBuckets(const GpuScene& scene, Chunk& chunk) { scene.listDepthBuckets(chunk); }

        static void dynamic(GpuScene& scene, std::vector<std::vector<Dynamic>>& instances,
            const std::vector<osg::Vec4f>& axes, unsigned int frame, std::vector<std::vector<Item>>& items,
            std::vector<bool> orderFree = {})
        {
            orderFree.resize(instances.size(), false);
            scene.mVk->mOrderFree = std::move(orderFree);
            scene.prepareDynamic(instances, axes, frame, 0, nullptr, items);
        }

        static bool stream(GpuScene& scene, std::vector<std::vector<Item>>& items) { return scene.streamOrder(items); }

        static void order(
            GpuScene& scene, std::vector<std::vector<Item>>& items, std::uint32_t mainView = GpuScene::sInvalid)
        {
            scene.prepareOrder(items, mainView);
        }

        static void reference(std::vector<Item>& items, bool split = false) { GpuScene::referenceOrder(items, split); }

        static void ranges(GpuScene& scene, std::uint32_t view, bool sky, std::vector<Range>& ranges,
            Clockwork::DrawPhase phase = Clockwork::DrawPhase::All, std::optional<unsigned> shadowMap = {})
        {
            Clockwork::DrawPass pass;
            pass.mSkyOnly = sky;
            pass.mPhase = phase;
            pass.mShadowMap = shadowMap;
            scene.collectRanges(view, pass, ranges);
        }

        static void sunVisibility(GpuScene& scene, float value) { scene.mSunVisibility.store(value); }

        static std::vector<Bucket>& buckets(GpuScene& scene) { return scene.mBuckets; }

        static std::size_t materialSlots(GpuScene& scene) { return scene.mMaterials.size(); }

        static std::vector<Chunk>& chunks(GpuScene& scene) { return scene.mChunks; }

        static ChunkFades& fades(GpuScene& scene) { return scene.mChunkFades; }

        static double& fadeTime(GpuScene& scene) { return scene.mFadeTime; }

        static View view(const GpuScene& scene, const Record& record) { return scene.makeView(record); }

        static std::vector<Mesh>& meshes(GpuScene& scene) { return scene.mMeshes; }

        static GpuScene::Id reserve(GpuScene& scene, std::uint32_t count) { return scene.mInstances.allocate(count); }

        static osg::ref_ptr<GpuChunkNode> node(GpuScene& scene, GpuScene::Id slot, GpuScene::Id generation)
        {
            return new GpuChunkNode(scene, slot, generation, false, {});
        }

        static void release(GpuScene& scene, GpuScene::Id slot) { scene.releaseChunkLocked(slot); }

        /// Rebuilds both fog integrations from edited source.
        static bool editFogIntegrate(GpuScene& scene, const std::function<std::string(const std::string&)>& edit)
        {
            GpuScene::Vk& vk = *scene.mVk;
            for (const GpuScene::Vk::Stage stage :
                { GpuScene::Vk::StageFogIntegrate, GpuScene::Vk::StageFogIntegrateLights })
            {
                if (!vk.mRunnable[stage])
                    return false;
                const VkPipeline pipeline = vk.compileCompute(
                    scene, "fog integrate", edit(vk.mComputeSources[stage]), "edited fog integrate");
                if (pipeline == VK_NULL_HANDLE)
                    return false;
                vk.installStage(stage, pipeline);
            }
            return true;
        }

        /// The fog integrations a frame dispatches.
        static std::array<VkPipeline, 2> fogIntegrate(GpuScene& scene)
        {
            const GpuScene::Vk& vk = *scene.mVk;
            return { vk.mPipelines[GpuScene::Vk::StageFogIntegrate],
                vk.mPipelines[GpuScene::Vk::StageFogIntegrateLights] };
        }

        /// Stands in for the light manager's answer.
        static bool setCluster(GpuScene& scene, unsigned int frame, const osg::Camera* camera, Cluster state)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const auto found = scene.mViews.find({ frame, camera });
            if (found == scene.mViews.end())
                return false;
            found->second.mCluster = std::move(state);
            return true;
        }

        static void holdChunkSwaps(GpuScene& scene, unsigned int frame)
        {
            const std::lock_guard<std::mutex> lock(scene.mMutex);
            for (auto& [key, view] : scene.mViews)
                if (key.first == frame)
                    view.mChunkSwaps = true;
        }

        static bool hasView(GpuScene& scene, unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return std::any_of(scene.mViews.begin(), scene.mViews.end(),
                [frame](const auto& entry) { return entry.first.first == frame; });
        }

        static std::vector<std::shared_ptr<const Sealed>> sealed(GpuScene& scene, unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            std::vector<std::shared_ptr<const Sealed>> result;
            for (const auto& [key, view] : scene.mViews)
                if (key.first == frame)
                    result.push_back(view.mFrame);
            return result;
        }

        static std::vector<Dynamic> viewDynamics(GpuScene& scene, unsigned int frame, const osg::Camera* camera)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const auto found = scene.mViews.find({ frame, camera });
            return found != scene.mViews.end() ? found->second.mDynamic : std::vector<Dynamic>{};
        }

        /// A view's particle captures before the frame seals.
        using ParticleCapture = GpuScene::ParticleCapture;
        static std::vector<ParticleCapture> viewParticles(
            GpuScene& scene, unsigned int frame, const osg::Camera* camera)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const auto found = scene.mViews.find({ frame, camera });
            if (found == scene.mViews.end() || found->second.mParticles == nullptr)
                return {};
            return *found->second.mParticles;
        }

        /// The compute-skinned rigs of the frame's first view.
        static std::vector<SkinUpdate> skins(GpuScene& scene, unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            for (const auto& [key, view] : scene.mViews)
                if (key.first == frame)
                    return view.mSkins;
            return {};
        }

        static std::vector<Dynamic> dynamics(GpuScene& scene, unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            for (const auto& [key, view] : scene.mViews)
                if (key.first == frame)
                    return view.mDynamic;
            return {};
        }

        static Pending material(GpuScene& scene, GpuScene::Id material)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mMaterials.at(material);
        }

        static std::vector<Pending> pending(GpuScene& scene, std::size_t first)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            if (first >= scene.mPendingMaterials.size())
                return {};
            return { std::next(scene.mPendingMaterials.begin(), static_cast<std::ptrdiff_t>(first)),
                scene.mPendingMaterials.end() };
        }

        static std::size_t pendingCount(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mPendingMaterials.size();
        }

        static void queueMaterial(GpuScene& scene, Pending material)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            scene.mPendingMaterials.push_back(std::move(material));
        }

        static void queueRetire(GpuScene& scene, Retire retired)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            scene.mPendingRetired.push_back(std::move(retired));
        }

        static Work takeWork(GpuScene& scene, unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            Work result;
            scene.takePendingWork(result, frame);
            return result;
        }

        /// Poses an actor's rig without a view retaining its mesh.
        static bool poseActor(GpuScene& scene, unsigned int frame, const SceneUtil::PositionAttitudeTransform& actor)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const auto found = std::find_if(scene.mRigRegistry.begin(), scene.mRigRegistry.end(),
                [&](const auto& entry) { return entry.mActor == &actor; });
            if (found == scene.mRigRegistry.end())
                return false;
            Pose pose;
            return scene.getSkinPose(frame, *found->mRig, found->mMesh, pose);
        }

        static Bytes viewBytes(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.viewBytesLocked();
        }

        static void update(GpuScene& scene, unsigned int frame) { scene.update(frame); }

        static void resolveTextures(GpuScene& scene, std::size_t deviceBytes)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            scene.mTextures->resolve(deviceBytes, false);
        }

        static bool meshFailed(GpuScene& scene, GpuScene::Id mesh)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mMeshes[mesh].mFailed;
        }

        static GpuScene::Id meshOf(GpuScene& scene, const osg::Geometry& geometry, bool wide)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.findMeshLocked(geometry, false, wide);
        }

        static bool meshWide(GpuScene& scene, GpuScene::Id mesh)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mMeshes[mesh].mWide;
        }

        static std::size_t pendingMaterialBytes(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mPendingMaterials.capacity() * sizeof(Pending)
                + scene.mPendingRetired.capacity() * sizeof(Retire);
        }

        static std::size_t bucketCount(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mBuckets.size();
        }

        static std::size_t batchCount(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mBatches.size();
        }

        /// Batch slots not on the free list.
        static std::size_t liveBatches(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return static_cast<std::size_t>(std::count_if(scene.mBatches.begin(), scene.mBatches.end(),
                [](const GpuScene::Batch& batch) { return batch.mBucket != GpuScene::sInvalid; }));
        }

        /// Batch ids the bucket lists hold.
        static std::size_t listedBatches(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            std::size_t listed = 0;
            for (const Bucket& bucket : scene.mBuckets)
                listed += bucket.mBatches.size();
            return listed;
        }

        /// Each dispatcher's bucket list, as the draw walks them.
        static std::vector<std::vector<GpuScene::Id>> dispatcherBuckets(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            std::vector<std::vector<GpuScene::Id>> result;
            result.reserve(scene.mDispatchers.size());
            for (const auto& dispatcher : scene.mDispatchers)
                result.push_back(dispatcher.mBuckets);
            return result;
        }

        /// Released slots keep no program.
        static std::size_t freeBuckets(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return static_cast<std::size_t>(std::count_if(scene.mBuckets.begin(), scene.mBuckets.end(),
                [](const Bucket& bucket) { return bucket.mProgram == nullptr; }));
        }

        static std::uint32_t drawCount(GpuScene& scene) { return scene.mVk->mDraws; }

        static bool fades(GpuScene& scene, GpuScene::Id bucket)
        {
            const std::lock_guard<std::mutex> lock(scene.mMutex);
            return GpuScene::fades(*scene.mBuckets.at(bucket).mStateSet);
        }

        static bool dithers(GpuScene& scene, GpuScene::Id bucket)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return GpuScene::dithers(*scene.mBuckets.at(bucket).mStateSet);
        }

        static void appendDynamic(GpuScene& scene, unsigned int frame, Dynamic instance)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            for (auto& [key, view] : scene.mViews)
                if (key.first == frame)
                {
                    view.mDynamic.push_back(std::move(instance));
                    return;
                }
        }

        static GpuScene::Id reuseMesh(
            GpuScene& scene, osg::Geometry& old, GpuScene::Id mesh, osg::Geometry& replacement)
        {
            auto* callback = dynamic_cast<GpuCaptureCallback*>(old.getCullCallback());
            if (callback != nullptr)
                callback->detach();
            std::lock_guard<std::mutex> lock(scene.mMutex);
            scene.releaseMeshLocked(mesh);
            return scene.getMeshLocked(replacement);
        }

        static bool actorBatched(
            GpuScene& scene, const SceneUtil::PositionAttitudeTransform& actor, const osg::Drawable& drawable)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const auto found = scene.mActorBatches.find(&actor);
            if (found == scene.mActorBatches.end())
                return false;
            for (const auto& batch : found->second)
                if (std::any_of(batch->mParts.begin(), batch->mParts.end(),
                        [&](const auto& part) { return part.mDrawable == &drawable; }))
                    return true;
            return false;
        }

        static std::vector<PendingInstances> takeInstances(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            std::vector<PendingInstances> result(std::make_move_iterator(scene.mPendingInstances.begin()),
                std::make_move_iterator(scene.mPendingInstances.end()));
            scene.mPendingInstances.clear();
            return result;
        }

        static void destroy(GpuScene& scene, GpuChunkNode& node)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            node.detach();
            scene.mChunkNodes.erase(&node);
            scene.releaseChunkLocked(node.getSlot());
        }

        static bool preparePlacement(GpuScene& scene, unsigned int frame, const GpuChunkNode& chunk)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            if (scene.mSkinMeshes.size() != 1)
                return false;
            const GpuScene::Id meshId = scene.mSkinMeshes.begin()->first;
            const GpuScene::SkinMesh& skinMesh = scene.mSkinMeshes.begin()->second;

            SkinMatrix matrix{};
            matrix.mCols[0][0] = 1.f;
            matrix.mCols[1][1] = 1.f;
            matrix.mCols[2][2] = 1.f;
            GpuScene::SkinPoseFrame& poses = scene.mSkinPoseFrames[frame % scene.mSkinPoseFrames.size()];
            poses.mFrame = frame;
            poses.mValid = true;
            poses.mSource = {};
            const std::vector<SkinMatrix> block(skinMesh.mBoneCount + 1, matrix);
            GpuScene::appendLiteral(poses.mSource, block);

            Record& view = scene.mViews[{ frame, nullptr }];
            view.mHasParams = true;
            view.mRelativeView.makeIdentity();
            view.mViewProj.makeIdentity();
            const Chunk& resident = scene.mChunks[chunk.getSlot()];
            view.mChunks.push_back({ 1, osg::Vec3f(resident.mAnchor - view.mOrigin), chunk.getSlot(),
                chunk.getGeneration(), static_cast<std::uint32_t>(resident.mOrdered.size()) });
            view.mOrdered.insert(view.mOrdered.end(), resident.mOrdered.begin(), resident.mOrdered.end());
            SkinUpdate update;
            update.mMesh = meshId;
            update.mGeneration = scene.mMeshes[meshId].mGeneration;
            update.mPose = { frame, frame, 0, skinMesh.mBoneCount + 1 };
            view.mSkins.push_back(update);
            return true;
        }

        static std::size_t skinMeshes(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mSkinMeshes.size();
        }

        static std::size_t failedSurfaces(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            return scene.mFailedSurfaces.size();
        }

        /// Takes the vertex pool up to its insert limit.
        static std::pair<GpuScene::Id, std::uint32_t> fillMeshPool(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const std::size_t limit = scene.mMeshBudgetBytes * 2 / SceneUtil::sBudgetVertexBytes + scene.mWideRecords;
            const auto count = static_cast<std::uint32_t>(limit - scene.mVertices.mExtent);
            return { scene.mVertices.allocate(count), count };
        }

        static void freeMeshPool(GpuScene& scene, std::pair<GpuScene::Id, std::uint32_t> range)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            scene.mVertices.free(range.first, range.second);
        }

        static std::pair<std::int32_t, std::uint32_t> skinRange(GpuScene& scene)
        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            const GpuScene::Id mesh = scene.mSkinMeshes.begin()->first;
            return { scene.mMeshes[mesh].mBaseVertex, scene.mMeshes[mesh].mVertexCount };
        }

        static void overwritePoses(GpuScene& scene, unsigned int frame, unsigned int replacement, float offset)
        {
            GpuScene::SkinPoseFrame& poses = scene.mSkinPoseFrames[frame % scene.mSkinPoseFrames.size()];
            std::lock_guard<std::mutex> lock(poses.mMutex);
            poses.mFrame = replacement;
            poses.mPoses.clear();
            for (SkinMatrix& matrix : poses.mSource.mMatrices)
                matrix.mCols[0][3] = 0.f;
            if (!poses.mSource.mMatrices.empty())
                poses.mSource.mMatrices.front().mCols[0][3] = offset;
        }

        static Vertex snapshotVertex(const Sealed& sealed, GpuScene::Id snapshot)
        {
            Vertex result{};
            const std::size_t offset = std::size_t{ sealed.mRanges[snapshot].mFirstVertex } * sizeof(Vertex);
            std::memcpy(&result, sealed.mVertices.data() + offset, sizeof(result));
            return result;
        }

        static std::array<Pending, 2> materials(
            GpuScene& scene, const std::shared_ptr<Terrain::CompositeMap>& composite, const osg::StateSet& state)
        {
            GpuScene::MaterialSource source;
            source.mPath.push_back(&state);
            source.mComposite = composite;
            source.mUnits.fill(-1);
            source.mUnits[0] = 0;
            std::array<Pending, 2> result;
            result[0] = scene.makeMaterial(source, 0);
            scene.mTextures->makeBindless(result[0]);
            composite->mTexture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
            result[1] = scene.makeMaterial(source, 0);
            scene.mTextures->makeBindless(result[1]);
            return result;
        }

        static Pending bindlessMaterial(GpuScene& scene, const osg::StateSet& state, GpuScene::Id index)
        {
            osg::ref_ptr<osg::Program> program = new osg::Program;
            const std::unique_ptr<GpuScene::MaterialSource> source = scene.makeSource({ &state }, *program, true);
            Pending result = scene.makeMaterial(*source, index);
            scene.mTextures->makeBindless(result);
            return result;
        }
    };
}

namespace MWRender::GpuSceneVkTest
{
    struct Device
    {
        std::unique_ptr<Vulkan::Instance> mInstance;
        std::unique_ptr<Vulkan::Device> mDevice;
        std::unique_ptr<Vulkan::FrameRing> mRing;
        std::unique_ptr<Vulkan::PipelineCache> mCache;
        std::unique_ptr<Vulkan::Layouts> mLayouts;
        std::unique_ptr<Vulkan::Set1> mSet;
        std::unique_ptr<Vulkan::Images> mImages;
        std::string mError;
    };

    struct CullMatrixWitness : osg::DrawableCullCallback
    {
        bool cull(osg::NodeVisitor* visitor, osg::Drawable*, osg::RenderInfo*) const override
        {
            const osgUtil::CullVisitor* cv = visitor->asCullVisitor();
            if (cv != nullptr)
                mMatrices.emplace_back(*cv->getModelViewMatrix());
            return false;
        }

        mutable std::vector<osg::Matrixf> mMatrices;
    };

    Device& shared();

    /// Skips device tests when the shared device is missing.
    class MWRenderGpuSceneVk : public testing::Test
    {
    protected:
        void SetUp() override;

        /// Fails on any VUID or sync hazard the test raised.
        void TearDown() override;

    private:
        std::uint32_t mErrors = 0;
        std::uint32_t mHazards = 0;
    };

    Shader::SpirvTarget deviceTarget(const Device& value);

    Clockwork::SceneDevice sceneDevice(Device& value);

    Clockwork::SceneDevice sceneDevice(Device& value, Shader::SpirvTarget target);

    /// One scene on the shared device.
    struct Scene
    {
        Shader::ShaderManager mShaders;
        osg::ref_ptr<osg::Stats> mStats = new osg::Stats("test");
        osg::ref_ptr<SceneUtil::Material> mMaterial = new SceneUtil::Material;
        std::unique_ptr<GpuScene> mScene;
        /// How the render helpers take missing pipelines.
        Clockwork::PipelineMode mPipelines = Clockwork::PipelineMode::Build;
        /// The sun's penumbra the shadow frames draw.
        osg::Vec4f mSunSoft{ 1.f, Clockwork::sSunSoftest, 0.f, 1.f };
        /// The main eye terrain morphs from.
        osg::Vec3d mLodEye;
        /// The wind and the clock both shadow frame passes draw under.
        float mWindSpeed = 0.f;
        double mSimulationTime = 0.;

        explicit Scene(Device& value, const Shader::ShaderManager::DefineMap& extra = {})
            : Scene(value, deviceTarget(value), extra)
        {
        }

        Scene(Device& value, Shader::SpirvTarget target, const Shader::ShaderManager::DefineMap& extra = {})
        {
            const std::filesystem::path shaderPath
                = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
            mShaders.setShaderPath(shaderPath);
            Shader::ShaderManager::DefineMap defines = TestingOpenMW::collectVulkanDefaults(shaderPath);
            // The renderer sets it from the device.
            defines["earlyBlockers"] = value.mDevice->caps().mFloatBlend ? "1" : "0";
            for (const auto& [key, text] : extra)
                defines[key] = text;
            mShaders.setGlobalDefines(defines);
            mScene = std::make_unique<GpuScene>(mShaders, *mStats);
            mScene->setDefaultMaterial(mMaterial);
            mScene->attachDevice(sceneDevice(value, target));
            // The frame driver wants the cubes with the define.
            mScene->setWorldShadows({ VK_NULL_HANDLE, defines["localWorldShadows"] == "1" });
        }

        ~Scene() { mScene->detachDevice(); }
    };

    class TestTransparencyUpdater final : public SceneUtil::StateSetUpdater
    {
    public:
        TestTransparencyUpdater(float alpha, float fade)
            : mAlpha(alpha)
            , mFade(fade)
        {
        }

        void setValues(float alpha, float fade)
        {
            mAlpha = alpha;
            mFade = fade;
        }

    protected:
        void setDefaults(osg::StateSet* state) override
        {
            state->addUniform(new osg::Uniform("alpha", mAlpha));
            state->addUniform(new osg::Uniform("actorFade", mFade));
        }

        void apply(osg::StateSet* state, osg::NodeVisitor*) override
        {
            state->getUniform("alpha")->set(mAlpha);
            state->getUniform("actorFade")->set(mFade);
        }

    private:
        float mAlpha;
        float mFade;
    };

    struct TransparencySurface
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osg::Geometry> mGeometry;
        osg::ref_ptr<TestTransparencyUpdater> mUpdater;
    };

    void setTransparency(osg::StateSet& state, float alpha, float fade, osg::StateAttribute::OverrideValue mode);

    TransparencySurface makeSurface(osg::Program& program, osg::Texture2D* texture, float left, float materialAlpha,
        SceneUtil::VertexColorModes mode, float alpha, float fade, float alphaRef, bool live = true);

    void cullFrame(osg::Node& root, osgUtil::SceneView& view, unsigned int frame, double simulationTime = 0.0);

    struct RenderedScene
    {
        std::vector<std::byte> mPixels;
        std::uint32_t mDraws = 0;
    };

    constexpr std::uint32_t sTransparencyWidth = 112;
    constexpr std::uint32_t sTransparencyHeight = 32;

    void imageBarrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to,
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT, std::uint32_t layer = 0);

    std::vector<std::byte> readLevel(Device& value, std::size_t frame, const Vulkan::ImageHandle& handle,
        std::uint32_t level, std::uint32_t bytes, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        std::uint32_t layer = 0, VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    /// An arena's first bytes, as words.
    std::vector<std::uint32_t> readArena(Device& value, const GpuSceneVkFixture::Arena& arena, VkDeviceSize bytes);

    /// @param adjust Changes the pass before it draws.
    /// @param format The colour target; RGBA16F keeps light past one.
    RenderedScene renderScene(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, bool withDepth = false, bool firstPerson = false, bool wireframe = false,
        std::vector<std::byte>* depthPixels = nullptr, const std::function<void(Clockwork::DrawPass&)>& adjust = {},
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM);

    void expectAlpha(const RenderedScene& scene, std::size_t column, std::size_t row, float expected);

    void expectRgb(
        const RenderedScene& scene, std::size_t column, std::size_t row, const std::array<unsigned char, 3>& expected);

    void expectWorldAlpha(const RenderedScene& scene, float x, float y, float expected);

    osg::ref_ptr<osg::Geometry> makeBound(float x);

    osg::ref_ptr<osg::Geometry> makeTriangles(std::size_t count, float first);

    osg::ref_ptr<SceneUtil::RigGeometry> makeRig(osg::Program& program, bool ordered);

    osg::ref_ptr<osg::StateSet> makeBin(int number, const std::string& name, bool nested);

    osg::ref_ptr<osgUtil::SceneView> makeCullView(osg::Node& root);

    std::uint32_t syncHazards(const Vulkan::Instance& instance);

    std::uint32_t vuidMessages(const Vulkan::Instance& instance);

    template <class T>
    std::span<const T> mapArena(Device& value, GpuSceneVkFixture::Arena& arena, std::size_t first, std::size_t count)
    {
        const VkDeviceSize offset = VkDeviceSize{ first } * sizeof(T);
        const VkDeviceSize bytes = VkDeviceSize{ count } * sizeof(T);
        Vulkan::check(vmaInvalidateAllocation(value.mDevice->allocator(), arena.mMemory, offset, bytes),
            "vmaInvalidateAllocation");
        return { static_cast<const T*>(arena.mMapped) + first, count };
    }

    osg::ref_ptr<osg::Image> makeImage();

    osg::ref_ptr<osg::Image> makePixels(
        int width, int height, unsigned int format, const std::vector<unsigned char>& pixels);

    osg::ref_ptr<osg::Texture2D> makeTexture(osg::Image* image);

    void setUnitAlpha(TransparencySurface& surface);

    /// The 4x4 Bayer rank a fade must exceed.
    int bayerRank(std::size_t column, std::size_t row);

    struct DepthTargets
    {
        Vulkan::ImageHandle mColour;
        Vulkan::ImageHandle mDepth;
        Vulkan::ImageHandle mOpaque;
    };

    struct DepthFrame
    {
        std::vector<std::byte> mPixels;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::uint32_t mDraws = 0;
    };

    DepthTargets makeTargets(Device& value, std::uint32_t width, std::uint32_t height, VkFormat format,
        VkFormat colour = VK_FORMAT_R8G8B8A8_UNORM);

    void dropTargets(Device& value, const DepthTargets& targets);

    /// The main pass's images above one sample.
    struct SampledTargets
    {
        Vulkan::ImageHandle mColour;
        Vulkan::ImageHandle mDepth;
        Vulkan::ImageHandle mNormals;

        Clockwork::MainSamples samples(bool resolveDepth = false) const
        {
            return { &mColour, &mDepth, mNormals.mImage != VK_NULL_HANDLE ? &mNormals : nullptr, resolveDepth };
        }
    };

    /// @param normals Adds the normals attachment's twin.
    SampledTargets makeSampledTargets(Device& value, const DepthTargets& resolved, VkSampleCountFlagBits samples,
        VkFormat normals = VK_FORMAT_UNDEFINED);

    void dropSampledTargets(Device& value, const SampledTargets& targets);

    DepthFrame renderDepth(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame, std::size_t slot,
        const DepthTargets& targets, bool ready);

    void expectPixel(const DepthFrame& frame, float x, float y, float expected);

    osg::ref_ptr<osg::Program> makeDepthProgram(Scene& scene, bool soft, bool textured);

    osg::ref_ptr<osg::Camera> makeShadowCamera(int cascade, int size);

    void placeSurface(TransparencySurface& surface, float x, float z, float low = -0.8f, float high = 0.8f);

    osg::ref_ptr<osgUtil::SceneView> makeDepthView(osg::Node& root);

    void setDepthBin(TransparencySurface& surface, int number, bool nested);

    osg::ref_ptr<osg::Program> makeColdProgram(Scene& scene);

    TransparencySurface makeColdSurface(osg::Program& program, float left, float alpha);

    /// A surface instanced once at the origin.
    struct SurfaceChunk
    {
        std::size_t mInstances = 0;
        /// Null without a template or a chunk.
        osg::ref_ptr<osg::Node> mNode;
    };

    SurfaceChunk makeSurfaceChunk(Scene& scene, const TransparencySurface& surface);

    /// The surface as one chunk born at the fade clock.
    osg::ref_ptr<osg::Node> makeBornChunk(Scene& scene, const TransparencySurface& surface);

    /// Moves the fade clock in frames under its cap.
    void advanceFadeFrames(GpuScene& scene, float seconds);

    Shader::ShaderManager::DefineMap shadowDefines(unsigned int cascades);

    /// @param colour Casters that leave colour cells for the bounce.
    std::vector<osg::ref_ptr<osg::Program>> castingPrograms(
        Scene& scene, bool blocker = false, bool grass = false, bool colour = false);

    /// Plain casters, and the families asked for.
    SceneUtil::CasterPrograms casterPrograms(
        Scene& scene, bool blocker = false, bool grass = false, bool colour = false);

    /// A scene with the casterPrograms families set.
    struct CasterScene : Scene
    {
        explicit CasterScene(Device& value, const Shader::ShaderManager::DefineMap& extra = {}, bool blocker = false,
            bool grass = false, bool colour = false);
    };

    osg::ref_ptr<osg::Program> makeReceiverProgram(Scene& scene, bool textured, bool perPixel = false);

    /// The classic water program.
    osg::ref_ptr<osg::Program> makeWaterProgram(Scene& scene, bool refraction);

    constexpr float sShadowExtent = 40.f;
    constexpr float sCasterExtent = 10.f;
    constexpr float sCasterHeight = 20.f;
    constexpr std::uint32_t sShadowWidth = 64;
    constexpr std::uint32_t sCascadeWidth = 256;

    /// The groundcover template, alpha tested, without stomping.
    osg::ref_ptr<osg::Program> makeGroundcoverProgram(Scene& scene);

    osg::ref_ptr<osg::Group> makeQuadNode(osg::Program& program, const osg::Vec3f& corner, const osg::Vec3f& across,
        const osg::Vec3f& along, osg::Texture2D* texture, unsigned int mask);

    osg::ref_ptr<osg::Group> makeShadowQuad(
        osg::Program& program, float height, float extent, osg::Texture2D* texture, unsigned int mask);

    struct ShadowFixture
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osg::Camera> mCascade;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    osg::Matrixd shadowEye(float height = 0.f);

    /// @param floor The floor's program; null takes the objects receiver.
    /// @param floorNormals The floor's normal map; null leaves none.
    ShadowFixture makeShadowFixture(Scene& scene, osg::Texture2D* casterTexture, bool caster,
        float casterHeight = sCasterHeight, std::uint32_t mainWidth = sShadowWidth, osg::Program* floor = nullptr,
        osg::Texture2D* floorTexture = nullptr, osg::Texture2D* floorNormals = nullptr);

    struct ShadowViews
    {
        Clockwork::ViewDesc mMain;
        Clockwork::ViewDesc mCascade;
    };

    std::optional<ShadowViews> captureShadowViews(osgUtil::SceneView& view, const osg::Camera& cascade);

    Vulkan::ImageHandle makeCascadeTarget(Device& value, std::uint32_t width = sCascadeWidth);

    /// @param colour Unset follows the device, as the renderer does.
    Vulkan::ImageHandle makeBlockerTarget(Device& value, std::optional<bool> colour = {});

    Clockwork::DrawPass makeShadowPass(std::uint32_t width, std::uint32_t height);

    /// Sun diffuse and ambient from the pass.
    constexpr float sLit = 0.8f;
    constexpr float sShadowed = 0.2f;

    struct ShadowRender
    {
        std::vector<std::byte> mPixels;
        std::vector<std::byte> mDepth;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
    };

    /// The distant terrain term a shadow frame uploads.
    struct HorizonSetup
    {
        Clockwork::HorizonFrame mFrame;
        /// Toward the sun, in world space.
        osg::Vec4f mSun;
        float mFadeStart = 1.f;
        /// The shadow camera draws the far map instead.
        bool mFar = false;
        Clockwork::WeatherLightState mWeather;
    };

    /// With cells the fog fill reads the cascade.
    /// @param samples The main pass's count; the cascade keeps one.
    /// @param adjust Changes the main pass before it draws.
    /// @param blockers Takes the world behind the casters.
    /// @param layer The layer light runs before the fill.
    /// @param slots Slots showing the map; adjust sets their matrices.
    ShadowRender renderShadowFrame(Device& value, Scene& scene, const ShadowViews& views,
        const Vulkan::ImageHandle& cascade, const Clockwork::ShadowCasting& casting, bool bind,
        std::uint32_t mainWidth = sShadowWidth, float depth = 120.f, std::vector<std::byte>* cells = nullptr,
        std::vector<std::byte>* summed = nullptr, const HorizonSetup* horizon = nullptr,
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
        const std::function<void(Clockwork::DrawPass&)>& adjust = {}, const Vulkan::ImageHandle* blockers = nullptr,
        std::vector<std::byte>* layer = nullptr, std::size_t slots = 1, unsigned int frame = 1);

    /// Depth-only pipelines keep one sample beside the main count.
    void expectSampleCounts(GpuScene& scene, VkSampleCountFlagBits main);

    float shade(const ShadowRender& frame, float x, float y);

    /// The shader manager a GUI pass compiles from.
    Shader::ShaderManager& guiShaders();

    /// Decodes one half float, as fog and ripple images store them.
    float halfToFloat(std::uint16_t bits);

    /// Keeps every worker of a table busy until released.
    struct HeldWorkers
    {
        std::promise<void> mRelease;
        bool mReleased = false;

        explicit HeldWorkers(Clockwork::PipelineTable& table)
        {
            const std::shared_future<void> released = mRelease.get_future().share();
            for (std::size_t worker = 0; worker < table.workers(); ++worker)
                table.post([released] { released.wait(); });
        }

        HeldWorkers(const HeldWorkers&) = delete;
        HeldWorkers& operator=(const HeldWorkers&) = delete;

        ~HeldWorkers() { release(); }

        void release()
        {
            if (!std::exchange(mReleased, true))
                mRelease.set_value();
        }
    };
}

#endif
