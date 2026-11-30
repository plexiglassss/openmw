#ifndef OPENMW_MWRENDER_GPUSCENEINTERNAL_H
#define OPENMW_MWRENDER_GPUSCENEINTERNAL_H

#include "animation.hpp"
#include "debugsink.hpp"
#include "gpuscene.hpp"
#include "renderbin.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <string_view>
#include <tuple>
#include <typeinfo>

#include <osg/AlphaFunc>
#include <osg/Billboard>
#include <osg/BlendFunc>
#include <osg/BufferObject>
#include <osg/Callback>
#include <osg/Camera>
#include <osg/ColorMask>
#include <osg/ContextData>
#include <osg/Depth>
#include <osg/Drawable>
#include <osg/FrameBufferObject>
#include <osg/FrontFace>
#include <osg/GLDefines>
#include <osg/Geometry>
#include <osg/GraphicsContext>
#include <osg/GraphicsThread>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/Multisample>
#include <osg/PolygonMode>
#include <osg/PrimitiveSet>
#include <osg/Sampler>
#include <osg/Sequence>
#include <osg/State>
#include <osg/Stats>
#include <osg/Switch>
#include <osg/Texture2D>
#include <osg/Texture>
#include <osg/TriangleIndexFunctor>
#include <osg/VertexArrayState>
#include <osg/observer_ptr>
#include <osgAnimation/MorphGeometry>
#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderStage>
#include <osgUtil/StateGraph>

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/nifosg/autotransform.hpp>
#include <components/nifosg/controller.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/glextensions.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/particlesystem.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/riggeometryosgaextension.hpp>
#include <components/sceneutil/shadowsbin.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/sceneutil/util.hpp>
#include <components/sceneutil/workqueue.hpp>
#include <components/sceneutil/worldshadows.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/terrain/terraindrawable.hpp>
#include <components/terrain/viewdata.hpp>

#include "gpuscenekeys.hpp"
#include "postprocessor.hpp"
#include "vismask.hpp"

namespace MWRender
{
    class GpuCullVisitor final : public osgUtil::CullVisitor
    {
    public:
        GpuCullVisitor() = default;

        GpuCullVisitor(const GpuCullVisitor& copy)
            : osg::Object(copy)
            , osgUtil::CullVisitor(copy)
            , mDebugSink(copy.mDebugSink)
            , mDebugCamera(copy.mDebugCamera)
        {
        }

        GpuCullVisitor* clone() const override { return new GpuCullVisitor(*this); }

        /// Only the main camera's debug nodes reach the sink.
        void setDebugSink(DebugSink* sink, const osg::Camera* camera)
        {
            mDebugSink = sink;
            mDebugCamera = camera;
        }

        void apply(osg::Node& node) override
        {
            if (!takeDebug(node))
                osgUtil::CullVisitor::apply(node);
        }

        void apply(osg::Drawable& node) override
        {
            if (!takeDebug(node))
                osgUtil::CullVisitor::apply(node);
        }

        void apply(osg::Group& node) override
        {
            if (!takeDebug(node))
                osgUtil::CullVisitor::apply(node);
        }

        bool pushBillboard()
        {
            if (mBillboard == nullptr)
                return false;
            osg::RefMatrix* matrix = createOrReuseMatrix(*getModelViewMatrix());
            mBillboard->computeMatrix(*matrix, getEyeLocal(), mBillboard->getPosition(mIndex));
            pushModelViewMatrix(matrix, osg::Transform::RELATIVE_RF);
            return true;
        }

        void popBillboard() { popModelViewMatrix(); }

        void apply(osg::Billboard& node) override
        {
            if (isCulled(node))
                return;

            osg::StateSet* nodeState = node.getStateSet();
            if (nodeState != nullptr)
                pushStateSet(nodeState);

            const osg::Vec3 eye = getEyeLocal();
            const osg::RefMatrix& modelView = *getModelViewMatrix();
            for (unsigned int i = 0; i < node.getNumDrawables(); ++i)
            {
                osg::Drawable* drawable = node.getDrawable(i);
                bool culled = false;
                if (drawable->getCullCallback() != nullptr)
                {
                    osg::DrawableCullCallback* callback = drawable->getCullCallback()->asDrawableCullCallback();
                    if (callback != nullptr)
                    {
                        osg::Billboard* previous = mBillboard;
                        const unsigned int previousIndex = mIndex;
                        mBillboard = &node;
                        mIndex = i;
                        culled = callback->cull(this, drawable, &getRenderInfo());
                        mBillboard = previous;
                        mIndex = previousIndex;
                    }
                }
                if (culled)
                    continue;

                osg::RefMatrix* matrix = createOrReuseMatrix(modelView);
                const osg::Vec3& position = node.getPosition(i);
                node.computeMatrix(*matrix, eye, position);
                if (_computeNearFar && drawable->getBoundingBox().valid())
                    updateCalculatedNearFar(*matrix, *drawable, true);
                const float depth = getDistanceFromEyePoint(position, false);
                osg::StateSet* stateSet = drawable->getStateSet();
                if (stateSet != nullptr)
                    pushStateSet(stateSet);
                if (!std::isnan(depth))
                    addDrawableAndDepth(drawable, matrix, depth);
                if (stateSet != nullptr)
                    popStateSet();
            }

            if (nodeState != nullptr)
                popStateSet();
        }

    private:
        /// Debug subtrees draw in their own pass.
        bool takeDebug(osg::Node& node)
        {
            if (node.getNodeMask() != Mask_Debug)
                return false;
            if (mDebugSink != nullptr && getCurrentCamera() == mDebugCamera)
                mDebugSink->take(node, *this);
            return true;
        }

        osg::Billboard* mBillboard = nullptr;
        unsigned int mIndex = 0;
        DebugSink* mDebugSink = nullptr;
        const osg::Camera* mDebugCamera = nullptr;
    };

    class BillboardScope
    {
    public:
        explicit BillboardScope(osgUtil::CullVisitor& visitor)
            : mVisitor(dynamic_cast<GpuCullVisitor*>(&visitor))
            , mActive(mVisitor != nullptr && mVisitor->pushBillboard())
        {
        }

        ~BillboardScope()
        {
            if (mActive)
                mVisitor->popBillboard();
        }

        bool active() const { return mActive; }

    private:
        GpuCullVisitor* mVisitor;
        bool mActive;
    };

    /// osg::computeLocalToWorld, started at the last absolute holder.
    inline osg::Matrix holderLocalToWorld(const osg::NodePath& path)
    {
        for (std::size_t i = path.size(); i-- > 1;)
        {
            const osg::Node* const node = path[i];
            if (const osg::Camera* const camera = node->asCamera())
            {
                // OSG starts after this camera itself.
                if (camera->getReferenceFrame() != osg::Transform::RELATIVE_RF || camera->getParents().empty())
                    break;
                continue;
            }
            // A visited absolute matrix ignores every node above it.
            if (typeid(*node) == typeid(osg::MatrixTransform) && node->getNodeMask() != 0
                && static_cast<const osg::MatrixTransform*>(node)->getReferenceFrame() == osg::Transform::ABSOLUTE_RF)
            {
                // Plain nodes below the holder keep its matrix.
                if (std::none_of(path.begin() + static_cast<std::ptrdiff_t>(i) + 1, path.end(),
                        [](const osg::Node* below) { return below->asTransform() != nullptr; }))
                    return static_cast<const osg::MatrixTransform*>(node)->getMatrix();
                thread_local osg::NodePath tail;
                tail.assign(path.begin() + static_cast<std::ptrdiff_t>(i), path.end());
                return osg::computeLocalToWorld(tail);
            }
        }
        return osg::computeLocalToWorld(path);
    }

    class GpuParticleRecorder final : public osg::NodeCallback
    {
    public:
        GpuParticleRecorder() = default;
        GpuParticleRecorder(std::weak_ptr<GpuScene::ParticleSchedule> schedule, std::size_t index)
            : mSchedule(std::move(schedule))
            , mIndex(index)
        {
        }
        GpuParticleRecorder(const GpuParticleRecorder& copy, const osg::CopyOp& copyop)
            : osg::Object(copy, copyop)
            , osg::Callback(copy, copyop)
            , osg::NodeCallback(copy, copyop)
            , mSchedule(copy.mSchedule)
            , mIndex(copy.mIndex)
        {
        }
        META_Object(MWRender, GpuParticleRecorder)

        static bool supports(const osg::Node& node)
        {
            const osg::Callback* callback = node.getCullCallback();
            return callback == nullptr
                || (dynamic_cast<const GpuParticleRecorder*>(callback) != nullptr
                    && callback->getNestedCallback() == nullptr);
        }

        void operator()(osg::Node* node, osg::NodeVisitor* nv) override
        {
            const osg::NodePath& path = nv->getNodePath();
            note(
                node, *nv,
                [&](const osg::Node* anchor) { return std::find(path.begin(), path.end(), anchor) != path.end(); },
                [&] { return holderLocalToWorld(path); });
            traverse(node, nv);
        }

        /// Schedules the processor once per frame.
        template <class Anchored, class World>
        void note(const osg::Node* node, const osg::NodeVisitor& nv, Anchored&& anchored, World&& world)
        {
            const osg::FrameStamp* stamp = nv.getFrameStamp();
            // Later views of a recorded frame skip the schedule.
            const bool due = stamp != nullptr && stamp->getFrameNumber() != mRecorded
                && nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR;
            const auto schedule = due ? mSchedule.lock() : nullptr;
            if (schedule == nullptr || !schedule->mAttached)
                return;
            auto& record = schedule->mNodes[mIndex];
            if (record.mNode == node && record.mFrame != stamp->getFrameNumber() && anchored(schedule->mAnchor.get()))
            {
                schedule->begin(stamp->getFrameNumber());
                record.mFrame = stamp->getFrameNumber();
                record.mWorld = world();
                schedule->mOrder.push_back(mIndex);
                mRecorded = record.mFrame;
            }
        }

    private:
        std::weak_ptr<GpuScene::ParticleSchedule> mSchedule;
        std::size_t mIndex = 0;
        unsigned int mRecorded = ~0u;
    };

    class GpuCaptureCallback : public osg::DrawableCullCallback
    {
    public:
        GpuCaptureCallback(
            GpuScene& scene, osg::Callback* previous, bool updateMesh, GpuProducer producer, GpuScene::Root root)
            : mScene(&scene)
            , mLife(scene.mCaptureLife)
            , mPrevious(previous)
            , mUpdateMesh(updateMesh)
            , mProducer(producer)
            , mRoot(root)
        {
        }

        /// A drawable captured under two roots serves every root.
        void addRoot(GpuScene::Root root)
        {
            if (root != mRoot)
                mRoot = sEveryRoot;
        }

        bool serves(GpuScene::Root root) const { return mRoot == sEveryRoot || mRoot == root; }

        bool cull(osg::NodeVisitor* nv, osg::Drawable* drawable, osg::RenderInfo* renderInfo) const override
        {
            if (mPrevious != nullptr)
            {
                const osg::DrawableCullCallback* callback = mPrevious->asDrawableCullCallback();
                if (callback != nullptr && callback->cull(nv, drawable, renderInfo))
                    return true;
            }
            osgUtil::CullVisitor* cv = nv->asCullVisitor();
            GpuScene* const scene = mScene.load(std::memory_order_acquire);
            if (scene == nullptr || !scene->isEnabled() || cv == nullptr)
                return false;
            BillboardScope billboard(*cv);
            if ((drawable->isCullingActive() && cv->isCulled(drawable->getBoundingBox()))
                || GpuScene::skipsCarried(*cv))
                return true;
            if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(drawable))
            {
                if (!scene->recordRig(*cv, *rig, *this, billboard.active()))
                    return false;
                if (cv->getComputeNearFarMode() != osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR
                    && rig->getBoundingBox().valid())
                    cv->updateCalculatedNearFar(*cv->getModelViewMatrix(), *rig, billboard.active());
                return true;
            }
            osg::Geometry* geometry = drawable->asGeometry();
            if (geometry == nullptr || !scene->record(*cv, *geometry, mUpdateMesh, *this, billboard.active()))
                return false;
            if (cv->getComputeNearFarMode() != osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR
                && geometry->getBoundingBox().valid())
                cv->updateCalculatedNearFar(*cv->getModelViewMatrix(), *geometry, billboard.active());
            return true;
        }

        /// Drawables die under the scene lock too.
        ~GpuCaptureCallback() override
        {
            // Disconnect cannot reach a callback already dying.
            const std::lock_guard<std::mutex> lock(mLife->mMutex);
            GpuScene* const scene = mScene.load(std::memory_order_acquire);
            if (scene == nullptr || mLife->mScene != scene)
                return;
            for (const Cache& cache : mCache)
            {
                if (cache.mMesh != GpuScene::sInvalid)
                    scene->queueMeshRelease(cache.mMesh);
                if (cache.mSurface.mMaterial != GpuScene::sInvalid)
                    scene->queueMaterialRelease(cache.mSurface);
            }
        }

        void detach() { mScene.store(nullptr, std::memory_order_release); }
        /// Holds a captured mesh until a view records it.
        void holdMeshLocked(const osg::Geometry& geometry, GpuScene::Id mesh) const
        {
            Cache& cache = mCache[mNextCache++ % mCache.size()];
            adoptMeshLocked(cache, mesh);
            adoptSurfaceLocked(cache, {});
            cache.mGeometry = &geometry;
            cache.mPath.clear();
        }
        bool belongsTo(const GpuScene& scene) const { return mScene.load(std::memory_order_acquire) == &scene; }
        void resetPath() const { mLiveMaterial.store(-1, std::memory_order_relaxed); }
        /// A morph's two buffers keep one pack each.
        SceneUtil::PackedGeometry& packFor(const osg::Geometry& geometry) const
        {
            if (mPacks == nullptr)
                mPacks = std::make_unique<Packs>();
            Packs& packs = *mPacks;
            for (std::size_t i = 0; i < packs.mPacks.size(); ++i)
                if (packs.mGeometries[i] == &geometry)
                    return packs.mPacks[i];
            const std::size_t slot = packs.mNext++ % packs.mPacks.size();
            packs.mGeometries[slot] = &geometry;
            return packs.mPacks[slot];
        }
        const osg::Callback* getWrapped() const { return mPrevious.get(); }
        osg::Callback* getPrevious() const { return mPrevious.get(); }

    private:
        friend class GpuScene;
        friend class GpuParticleCallback;

        struct Cache
        {
            const osg::Geometry* mGeometry = nullptr;
            std::vector<osg::ref_ptr<const osg::StateSet>> mPath;
            GpuScene::Id mMesh = GpuScene::sInvalid;
            GpuScene::Surface mSurface;
        };

        struct Packs
        {
            std::array<const osg::Geometry*, 2> mGeometries{};
            std::array<SceneUtil::PackedGeometry, 2> mPacks;
            std::size_t mNext = 0;
        };

        std::pair<GpuScene::Id, GpuScene::Surface> resolveLocked(osg::Geometry& geometry,
            const std::vector<const osg::StateSet*>& path, unsigned int frame, bool liveMaterial,
            const SceneUtil::RigGeometry* rig) const;
        void adoptMeshLocked(Cache& cache, GpuScene::Id mesh) const;
        void adoptSurfaceLocked(Cache& cache, GpuScene::Surface surface) const;
        bool hasLiveMaterial(const osg::NodePath& path) const;

        std::atomic<GpuScene*> mScene;
        std::shared_ptr<GpuScene::CaptureLife> mLife;
        osg::ref_ptr<osg::Callback> mPrevious;
        bool mUpdateMesh;
        GpuProducer mProducer;
        mutable std::array<Cache, 4> mCache;
        mutable std::unique_ptr<SceneUtil::GeometryFacets> mFacets;
        mutable std::unique_ptr<Packs> mPacks;
        mutable unsigned int mNextCache = 0;
        mutable std::atomic<int> mLiveMaterial{ -1 };
        static constexpr GpuScene::Root sEveryRoot = ~0u;
        GpuScene::Root mRoot;
    };

    /// A particle draw's placeholder quad.
    class GpuParticleSource final : public osg::Geometry
    {
    public:
        /// Holds CPU-built or empty arrays.
        bool mBuilt = true;
    };

    class GpuParticleCallback final : public GpuCaptureCallback
    {
        friend class GpuScene;

    public:
        GpuParticleCallback(GpuScene& scene, osg::Callback* previous, GpuProducer producer, GpuScene::Root root)
            : GpuCaptureCallback(scene, previous, true, producer, root)
        {
        }

        bool cull(osg::NodeVisitor* nv, osg::Drawable* drawable, osg::RenderInfo* renderInfo) const override;

    private:
        osg::Geometry& source(unsigned int frame) const;
        static bool capturePath(GpuScene::ParticleEntry& entry, const osg::NodePath& path);
        void prepareTail(GpuScene::ParticleEntry& entry, unsigned int frame) const;

        mutable unsigned int mFrame = std::numeric_limits<unsigned int>::max();
        mutable std::size_t mNext = 0;
        mutable std::vector<osg::ref_ptr<GpuParticleSource>> mSources;
    };

    struct GpuScene::RayRequest
    {
        RayId mId = sInvalidRay;
        osg::Vec3d mFrom;
        osg::Vec3d mTo;
        bool mIgnorePlayer = false;
        std::vector<osg::observer_ptr<SceneUtil::PositionAttitudeTransform>> mIgnore;
    };

    struct GpuScene::RaySkin
    {
        Id mMesh = sInvalid;
        osg::ref_ptr<const osg::Geometry> mGeometry;
        std::uint32_t mFirst = 0;
        std::uint32_t mCount = 0;
    };

    struct GpuScene::RayBatch
    {
        struct GpuRay
        {
            float mOrigin[4];
            float mDelta[4];
        };

        struct GpuTask
        {
            std::uint32_t mMeta[4];
            float mRows[3][4];
        };

        struct GpuHit
        {
            std::uint32_t mRatio;
            std::uint32_t mTask;
            std::uint32_t mTriangle;
            std::uint32_t mBaryX;
            std::uint32_t mBaryY;
            std::uint32_t mNormalX;
            std::uint32_t mNormalY;
            std::uint32_t mNormalZ;
        };

        static_assert(sizeof(GpuRay) == 32);
        static_assert(sizeof(GpuTask) == 64);
        static_assert(sizeof(GpuHit) == 32);

        std::vector<RayRequest> mRequests;
        std::vector<GpuRay> mRays;
        std::vector<GpuTask> mTasks;
        std::vector<osg::ref_ptr<SceneUtil::PositionAttitudeTransform>> mActors;
        std::vector<RaySkin> mSkins;
        std::uint32_t mMaxTriangles = 0;
        bool mValid = true;
    };

    struct GpuScene::RayState
    {
        std::mutex mMutex;
        std::vector<RayHit> mCompleted;
        bool mAlive = true;
    };

    namespace
    {
        using GpuVertex = SceneUtil::PackedVertex;
        using SceneUtil::packGeometry;

        inline bool isMutableGeometry(const osg::Drawable& drawable)
        {
            if (dynamic_cast<const SceneUtil::MorphGeometry*>(&drawable) != nullptr
                || dynamic_cast<const osgAnimation::MorphGeometry*>(&drawable) != nullptr
                || dynamic_cast<const SceneUtil::OsgaRigGeometry*>(&drawable) != nullptr
                || dynamic_cast<const SceneUtil::RigGeometryHolder*>(&drawable) != nullptr)
                return true;
            const osg::Geometry* const geometry = drawable.asGeometry();
            return geometry != nullptr && geometry->getDataVariance() == osg::Object::DYNAMIC;
        }

        constexpr const char* sMaterialUniforms[]
            = { "material.diffuse", "material.ambient", "material.specular", "material.emission", "material.shininess",
                  "material.emissiveMult", "material.specStrength", "material.vertexColorMode", "alpha", "actorFade",
                  "effectFade", "alphaRef", "envMapColor", "envMapLumaBias", "bumpMapMatrix", "texMat0", "texMat1",
                  "texMat2", "texMat3", "texMat4", "texMat5", "texMat6", "texMat7", "texMat8", "texMat9" };
        constexpr const char* sTexMatNames[]
            = { "texMat0", "texMat1", "texMat2", "texMat3", "texMat4", "texMat5", "texMat6", "texMat7" };

        struct GpuCommand
        {
            std::uint32_t mCount;
            std::uint32_t mInstanceCount;
            std::uint32_t mFirstIndex;
            std::int32_t mBaseVertex;
            std::uint32_t mBaseInstance;
        };
        // Mirrors GL draw-indirect commands.
        static_assert(sizeof(GpuCommand) == 20);
        static_assert(offsetof(GpuCommand, mBaseInstance) == 16);

        constexpr unsigned int sFlagSmallFeature = 1;
        constexpr unsigned int sFlagLod = 2;
        // Bits encode paged night-day modes.
        constexpr unsigned int sFlagModeShift = 2;
        constexpr unsigned int sModeCount = 3;
        constexpr unsigned int sFlagTerrainExtra = 1 << 5;
        /// Kinds the occlusion test may not hide.
        constexpr unsigned int sFlagNoOcclusion = 1 << 6;
        /// Actor fragments read no capsules.
        constexpr unsigned int sFlagActor = 1 << 7;
        /// Dynamic records reuse the terrain bit for effect roots.
        constexpr unsigned int sFlagEffect = sFlagTerrainExtra;
        /// A static record's second material word: it fades, see gpuscene_cull.comp.
        constexpr std::uint32_t sStaticFades = 1;
        /// The record's last material word holds its paging reach.
        constexpr std::uint32_t sStaticReach = 2;
        /// The record's last material word holds its birth time.
        constexpr std::uint32_t sStaticBorn = 4;
        /// Terrain casters morph like the views, see instance.glsl.
        constexpr std::uint32_t sTerrainMorph = 8;
        /// Births and night-day switches cross over this time.
        constexpr float sFadeInSeconds = 0.3f;
        /// The fade clocks' largest step per frame.
        constexpr float sMaxFadeStep = 0.05f;
        /// Index bits below the cull's fade byte.
        constexpr std::uint32_t sInstanceIndexBits = 24;
        constexpr unsigned int sWorkGroupSize = 256;
        /// Projected size that seeds the depth prepass.
        constexpr float sOccluderPixelSize = 256.f;
        constexpr unsigned int sSkinGroupSize = 64;
        constexpr unsigned int sMaxPlanes = 16;
        /// Views one dispatch culls.
        constexpr std::size_t sMaxGroupViews = 64;

        /// Blends that drop the destination still write depth like opaque draws.
        inline bool opaqueBlend(const osg::StateSet& state)
        {
            const auto* blend = static_cast<const osg::BlendFunc*>(state.getAttribute(osg::StateAttribute::BLENDFUNC));
            return blend != nullptr && blend->getDestination() == GL_ZERO && blend->getDestinationAlpha() == GL_ZERO;
        }

        /// The second half admits alpha tests.
        inline bool prepassRestBucket(const osg::StateSet& state)
        {
            return ((state.getMode(GL_BLEND) & osg::StateAttribute::ON) == 0 || opaqueBlend(state))
                && state.getBinNumber() <= 0 && state.getRenderingHint() < osg::StateSet::TRANSPARENT_BIN;
        }

        /// False pyramid depth would hide instances.
        inline bool prepassBucket(const osg::StateSet& state)
        {
            return state.getAttribute(osg::StateAttribute::ALPHAFUNC) == nullptr && prepassRestBucket(state);
        }

        /// Added light hides nothing behind it.
        inline bool additive(const osg::StateSet& state)
        {
            const auto* blend = static_cast<const osg::BlendFunc*>(state.getAttribute(osg::StateAttribute::BLENDFUNC));
            return (state.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0 && blend != nullptr
                && blend->getDestination() == GL_ONE;
        }

        /// Whether a world face draws a surface's depth.
        inline bool worldCasts(const osg::StateSet& state)
        {
            const auto* alpha = static_cast<const osg::AlphaFunc*>(state.getAttribute(osg::StateAttribute::ALPHAFUNC));
            if (alpha != nullptr && alpha->getFunction() == osg::AlphaFunc::NEVER)
                return false;
            if (state.getBinName() == "Distortion")
                return false;
            return !additive(state);
        }

        /// Groundcover nests its own bin zero.
        inline bool prepassBin(int mode, int number)
        {
            return mode == osg::StateSet::INHERIT_RENDERBIN_DETAILS || number == RenderBin_Default;
        }

        /// Source geometry a captured actor part batches from.
        inline const osg::Geometry* partGeometry(osg::Drawable& drawable)
        {
            if (const auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
                return rig->getSourceGeometry();
            if (const auto* morph = dynamic_cast<SceneUtil::MorphGeometry*>(&drawable))
                return morph->getSourceGeometry().get();
            return drawable.asGeometry();
        }

        inline bool orderDependentPath(const std::vector<const osg::StateSet*>& statePath)
        {
            bool ordered = false;
            for (const osg::StateSet* state : statePath)
            {
                if (state->useRenderBinDetails())
                {
                    const std::string& name = state->getBinName();
                    ordered = name == "DepthSortedBin" || name == "SORT_BACK_TO_FRONT" || name == "TraversalOrderBin";
                }
            }
            return ordered;
        }

        template <class Pair, class Find>
        const Pair* resolvePair(const std::vector<const osg::StateSet*>& path, Find&& find)
        {
            const Pair* result = nullptr;
            for (const osg::StateSet* stateSet : path)
            {
                const Pair* incoming = find(*stateSet);
                if (incoming == nullptr)
                    continue;
                if (result == nullptr || !(result->second & osg::StateAttribute::OVERRIDE)
                    || (incoming->second & osg::StateAttribute::PROTECTED))
                    result = incoming;
            }
            return result;
        }

        template <class T>
        T uniformValue(const osg::StateSet::RefUniformPair* pair, const T& fallback)
        {
            T value = fallback;
            if (pair != nullptr)
                pair->first->get(value);
            return value;
        }

        inline void put(float* out, const osg::Vec4f& v)
        {
            for (int i = 0; i < 4; ++i)
                out[i] = v[i];
        }

        bool hasUpdater(const osg::Callback* callback)
        {
            for (; callback != nullptr; callback = callback->getNestedCallback())
                if (dynamic_cast<const SceneUtil::StateSetUpdater*>(callback) != nullptr
                    || dynamic_cast<const NifOsg::VisController*>(callback) != nullptr
                    || dynamic_cast<const UpdateVfxCallback*>(callback) != nullptr)
                    return true;
            return false;
        }

        using LODRange = osg::LOD::MinMaxPair;

        inline LODRange intersection(const LODRange& left, const LODRange& right)
        {
            return { std::max(left.first, right.first), std::min(left.second, right.second) };
        }

        inline bool empty(const LODRange& r)
        {
            return r.first >= r.second;
        }

        float uniformScale(const osg::Matrixd& matrix)
        {
            const float x = static_cast<float>(osg::Matrixd::transform3x3(osg::Vec3d(1, 0, 0), matrix).length());
            const float y = static_cast<float>(osg::Matrixd::transform3x3(osg::Vec3d(0, 1, 0), matrix).length());
            const float z = static_cast<float>(osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), matrix).length());
            const float maxScale = std::max({ x, y, z });
            const float minScale = std::min({ x, y, z });
            if (maxScale <= 0.f || (maxScale - minScale) > maxScale * 1e-3f)
                return -1.f;
            return maxScale;
        }

        struct CaptureBounds final : osg::Node::ComputeBoundingSphereCallback
        {
            osg::BoundingSphere computeBound(const osg::Node& node) const override
            {
                osg::BoundingSphere bound = node.asGroup()->osg::Group::computeBound();
                osg::Matrix matrix;
                node.asTransform()->computeLocalToWorldMatrix(matrix, nullptr);
                SceneUtil::transformBoundingSphere(osg::Matrixd(matrix), bound);
                return bound;
            }
        };

        inline osg::Matrixd relativeMatrix(const osg::Matrixd& world, const osg::Vec3d& origin)
        {
            osg::Matrixd result(world);
            result.setTrans(world.getTrans() - origin);
            return result;
        }

        inline osg::BoundingBoxd worldBound(const osg::BoundingBox& local, const osg::Matrixd& world)
        {
            osg::BoundingBoxd result;
            for (unsigned int corner = 0; corner < 8; ++corner)
                result.expandBy(osg::Vec3d(local.corner(corner)) * world);
            return result;
        }

        inline osg::BoundingBox relativeBound(const osg::BoundingBoxd& box, const osg::Vec3d& origin)
        {
            return osg::BoundingBox(osg::Vec3f(box._min - origin), osg::Vec3f(box._max - origin));
        }

        inline bool intersects(const osg::BoundingBoxd& box, const osg::Vec3d& from, const osg::Vec3d& to)
        {
            if (!box.valid())
                return false;
            const osg::Vec3d delta = to - from;
            double near = 0.;
            double far = 1.;
            for (int axis = 0; axis < 3; ++axis)
            {
                if (std::abs(delta[axis]) < 1e-7f)
                {
                    if (from[axis] < box._min[axis] || from[axis] > box._max[axis])
                        return false;
                    continue;
                }
                const double inverse = 1. / delta[axis];
                double first = (box._min[axis] - from[axis]) * inverse;
                double last = (box._max[axis] - from[axis]) * inverse;
                if (first > last)
                    std::swap(first, last);
                near = std::max(near, first);
                far = std::min(far, last);
                if (near > far)
                    return false;
            }
            return true;
        }

        inline void restoreProxy(osg::Node& node)
        {
            if (node.getNodeMask() == MWRender::Mask_GpuProxy)
                node.setNodeMask(~0u);
            osg::Group* group = node.asGroup();
            if (group != nullptr)
                for (unsigned int i = 0; i < group->getNumChildren(); ++i)
                    restoreProxy(*group->getChild(i));
        }

        /// True when an alpha controller drives the chain.
        bool drivesAlpha(const osg::Callback& callback)
        {
            const auto isAlpha = [](const osg::Callback* candidate) {
                return candidate != nullptr && typeid(*candidate) == typeid(NifOsg::AlphaController);
            };
            for (const osg::Callback* cb = &callback; cb != nullptr; cb = cb->getNestedCallback())
            {
                auto* composite = dynamic_cast<SceneUtil::CompositeStateSetUpdater*>(const_cast<osg::Callback*>(cb));
                if (composite == nullptr && isAlpha(cb))
                    return true;
                if (composite != nullptr)
                    for (std::size_t i = 0; i < composite->getNumControllers(); ++i)
                        if (isAlpha(composite->getController(i)))
                            return true;
            }
            return false;
        }

        const osg::Callback* foreignCullCallback(const osg::Drawable& drawable)
        {
            const osg::Callback* callback = drawable.getCullCallback();
            if (const auto* capture = dynamic_cast<const GpuCaptureCallback*>(callback))
                return capture->getWrapped();
            return callback;
        }

        class GpuExtractor
        {
        public:
            GpuExtractor(
                GpuScene& scene, osg::Node::NodeMask mask, bool bakeBillboards, bool nightDay, GpuTemplate& out)
                : mScene(scene)
                , mMask(mask)
                , mBakeBillboards(bakeBillboards)
                , mNightDay(nightDay)
                , mOut(out)
            {
            }

            void visit(const osg::Node* node, const osg::Matrixd& matrix, const osg::LOD* lod, unsigned int lodChild,
                const osg::Vec3d& lodCenter, float lodScale, bool root = false)
            {
                if (!(node->getNodeMask() & mMask))
                    return;
                if (dynamic_cast<const osg::Billboard*>(node) != nullptr)
                {
                    mOut.mLegacy = true;
                    return;
                }
                if (dynamic_cast<const osgParticle::ParticleProcessor*>(node) != nullptr
                    || dynamic_cast<const osgParticle::ParticleSystemUpdater*>(node) != nullptr)
                    return;
                const bool trackedSwitch = node->asSwitch() != nullptr && node->getName() == Constants::NightDayLabel;
                // Paged copies discard node update callbacks.
                if ((!mBakeBillboards && !root && node->getUpdateCallback() != nullptr && !trackedSwitch)
                    || (node->getStateSet() != nullptr && node->getStateSet()->requiresUpdateTraversal()))
                {
                    mOut.mLegacy = true;
                    return;
                }
                const osg::Callback* cullCallback = node->asDrawable() != nullptr
                    ? foreignCullCallback(*node->asDrawable())
                    : node->getCullCallback();
                osg::ref_ptr<const osg::StateSet> live;
                if (cullCallback != nullptr && !root)
                {
                    if (node->asDrawable() == nullptr)
                        live = mScene.liveStateSet(*cullCallback);
                    if (live == nullptr)
                    {
                        mOut.mLegacy = true;
                        return;
                    }
                }

                const std::size_t depth = mStates.size();
                if (node->getStateSet() != nullptr)
                    mStates.push_back(node->getStateSet());
                const bool alpha = live != nullptr && drivesAlpha(*cullCallback);
                if (live != nullptr)
                {
                    mStates.push_back(live.get());
                    mLive.push_back(live.get());
                }
                if (alpha)
                    ++mAlphaDepth;

                if (const osg::Drawable* drawable = node->asDrawable())
                    visitDrawable(drawable, matrix, lod, lodChild, lodCenter, lodScale);
                else if (const osg::Switch* sw = node->asSwitch())
                {
                    // Capture each night-day child.
                    if (mNightDay && trackedSwitch)
                    {
                        const unsigned int outer = mModes;
                        for (unsigned int i = 0; i < sw->getNumChildren(); ++i)
                        {
                            const unsigned int modes = GpuScene::switchModes(sw->getNumChildren(), i);
                            if (modes == 0)
                                continue;
                            mModes = modes;
                            visit(sw->getChild(i), matrix, lod, lodChild, lodCenter, lodScale);
                        }
                        mModes = outer;
                    }
                    else
                    {
                        for (unsigned int i = 0; i < sw->getNumChildren(); ++i)
                            if (sw->getValue(i))
                                visit(sw->getChild(i), matrix, lod, lodChild, lodCenter, lodScale);
                    }
                }
                else if (const osg::LOD* nested = dynamic_cast<const osg::LOD*>(node))
                {
                    const float scale = uniformScale(matrix);
                    if (lod != nullptr || nested->getRangeMode() != osg::LOD::DISTANCE_FROM_EYE_POINT || scale < 0.f)
                        mOut.mLegacy = true;
                    else
                    {
                        const osg::Vec3d center = osg::Vec3d(nested->getCenter()) * matrix;
                        for (unsigned int i = 0; i < nested->getNumChildren(); ++i)
                            visit(nested->getChild(i), matrix, nested, i, center, scale);
                    }
                }
                else if (const osg::Sequence* sq = dynamic_cast<const osg::Sequence*>(node))
                    visit(sq->getChild(sq->getValue() != -1 ? sq->getValue() : 0), matrix, lod, lodChild, lodCenter,
                        lodScale);
                else if (const osg::Transform* transform = node->asTransform())
                {
                    const auto* autoTransform = dynamic_cast<const NifOsg::AutoTransform*>(node);
                    if (autoTransform != nullptr && !mBakeBillboards)
                        mOut.mLegacy = true;
                    else
                    {
                        osg::Matrix local(matrix);
                        if (autoTransform != nullptr)
                            local.preMult(autoTransform->computeMatrix(nullptr));
                        else
                            transform->computeLocalToWorldMatrix(local, nullptr);
                        for (unsigned int i = 0; i < transform->getNumChildren(); ++i)
                            visit(transform->getChild(i), local, lod, lodChild, lodCenter, lodScale);
                    }
                }
                else if (const osg::Group* group = node->asGroup())
                {
                    for (unsigned int i = 0; i < group->getNumChildren(); ++i)
                        visit(group->getChild(i), matrix, lod, lodChild, lodCenter, lodScale);
                }
                else
                    mOut.mLegacy = true;

                mStates.resize(depth);
                if (live != nullptr)
                    mLive.pop_back();
                if (alpha)
                    --mAlphaDepth;
            }

        private:
            void visitDrawable(const osg::Drawable* drawable, const osg::Matrixd& matrix, const osg::LOD* lod,
                unsigned int lodChild, const osg::Vec3d& lodCenter, float lodScale)
            {
                if (dynamic_cast<const osgParticle::ParticleSystem*>(drawable) != nullptr
                    || dynamic_cast<const SceneUtil::OsgaRigGeometry*>(drawable) != nullptr)
                    return;
                const osg::Geometry* geometry = nullptr;
                if (const auto* rig = dynamic_cast<const SceneUtil::RigGeometry*>(drawable))
                    geometry = rig->getSourceGeometry();
                else if (const auto* morph = dynamic_cast<const SceneUtil::MorphGeometry*>(drawable))
                    geometry = morph->getSourceGeometry();
                else
                    geometry = drawable->asGeometry();

                const float scale = geometry != nullptr ? uniformScale(matrix) : -1.f;
                if (geometry == nullptr || scale < 0.f || foreignCullCallback(*geometry) != nullptr)
                {
                    mOut.mLegacy = true;
                    return;
                }

                const std::size_t depth = mStates.size();
                if (geometry != drawable && geometry->getStateSet() != nullptr)
                    mStates.push_back(geometry->getStateSet());
                const GpuScene::MaterialUpdate updates
                    = mLive.empty() ? GpuScene::MaterialUpdate::None : GpuScene::MaterialUpdate::Record;
                const GpuScene::Surface surface
                    = mScene.getSurface(mStates, 0, updates, SceneUtil::sharesFirstUv(*geometry));
                // The bucket picks the mesh copy its chunks draw.
                const GpuScene::Id mesh = surface.mBucket != GpuScene::sInvalid
                    ? mScene.getMesh(*geometry, surface.mBucket)
                    : GpuScene::sInvalid;
                mStates.resize(depth);
                if (mesh == GpuScene::sInvalid || surface.mBucket == GpuScene::sInvalid)
                {
                    mOut.mLegacy = true;
                    return;
                }

                mOut.mClaimed.insert(drawable);
                for (const osg::StateSet* live : mLive)
                    mScene.bindLiveMaterial(*live, surface.mMaterial);
                mOut.mGeometries.push_back(GpuGeometry{ geometry, surface, matrix, geometry->getBoundingBox(), lod,
                    lodChild, lodCenter, lodScale, drawable, mModes, mAlphaDepth != 0 });
                mOut.mCopyRules = mOut.mCopyRules || mAlphaDepth != 0;
            }

            GpuScene& mScene;
            osg::Node::NodeMask mMask;
            bool mBakeBillboards;
            bool mNightDay;
            GpuTemplate& mOut;
            std::vector<const osg::StateSet*> mStates;
            std::vector<const osg::StateSet*> mLive;
            unsigned int mModes = 0;
            unsigned int mAlphaDepth = 0;
        };

        class ParticleVisitor : public osg::NodeVisitor
        {
        public:
            explicit ParticleVisitor(osg::Node* skip)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mSkip(skip)
            {
                setNodeMaskOverride(~0u);
            }

            void apply(osg::Node& node) override
            {
                if (&node == mSkip)
                    return;
                if (auto* processor = dynamic_cast<osgParticle::ParticleProcessor*>(&node); processor != nullptr
                    && std::find(mProcessors.begin(), mProcessors.end(), processor) == mProcessors.end())
                    mProcessors.push_back(processor);
                if (auto* updater = dynamic_cast<osgParticle::ParticleSystemUpdater*>(&node);
                    updater != nullptr && std::find(mUpdaters.begin(), mUpdaters.end(), updater) == mUpdaters.end())
                    mUpdaters.push_back(updater);
                traverse(node);
            }

            void apply(osg::Drawable& drawable) override
            {
                if (auto* particles = dynamic_cast<SceneUtil::ParticleSystem*>(&drawable); particles != nullptr
                    && std::find(mParticles.begin(), mParticles.end(), particles) == mParticles.end())
                    mParticles.push_back(particles);
            }

            std::vector<SceneUtil::ParticleSystem*> mParticles;
            std::vector<osgParticle::ParticleProcessor*> mProcessors;
            std::vector<osgParticle::ParticleSystemUpdater*> mUpdaters;

        private:
            osg::Node* mSkip;
        };

        struct FlatTriangles
        {
            void operator()(unsigned int a, unsigned int b, unsigned int c)
            {
                if (mArea)
                    return;
                if (std::max({ a, b, c }) >= std::min(mVertices->size(), mGroups->size()))
                {
                    mArea = true;
                    return;
                }
                // One bone group moves all three alike.
                const std::vector<std::uint32_t>& groups = *mGroups;
                if (groups[a] != groups[b] || groups[a] != groups[c])
                {
                    mArea = true;
                    return;
                }
                const osg::Vec3f first = (*mVertices)[b] - (*mVertices)[a];
                const osg::Vec3f second = (*mVertices)[c] - (*mVertices)[a];
                // Collinear within float rounding.
                mArea = (first ^ second).length2() > 1e-10f * first.length2() * second.length2();
            }

            const osg::Vec3Array* mVertices = nullptr;
            const std::vector<std::uint32_t>* mGroups = nullptr;
            bool mArea = false;
        };

        /// True when no skin pose gives a triangle area.
        inline bool isFlatRig(const osg::Drawable& drawable)
        {
            const auto* rig = dynamic_cast<const SceneUtil::RigGeometry*>(&drawable);
            const osg::ref_ptr<osg::Geometry> source = rig != nullptr ? rig->getSourceGeometry() : nullptr;
            if (source == nullptr || source->getNumPrimitiveSets() == 0)
                return false;
            const auto* vertices = dynamic_cast<const osg::Vec3Array*>(source->getVertexArray());
            if (vertices == nullptr)
                return false;
            for (unsigned int i = 0; i < source->getNumPrimitiveSets(); ++i)
            {
                const GLenum mode = source->getPrimitiveSet(i)->getMode();
                if (mode < osg::PrimitiveSet::TRIANGLES || mode > osg::PrimitiveSet::POLYGON)
                    return false;
            }
            osg::TriangleIndexFunctor<FlatTriangles> triangles;
            triangles.mVertices = vertices;
            triangles.mGroups = &rig->getSkinGroups();
            source->accept(triangles);
            return !triangles.mArea;
        }

        class CaptureVisitor : public osg::NodeVisitor
        {
        public:
            struct CapturedRig
            {
                SceneUtil::RigGeometry* mRig;
                std::vector<const osg::StateSet*> mStates;
                bool mUpdater;
            };

            struct Part
            {
                osg::Drawable* mDrawable;
                osg::Group* mParent;
                std::vector<const osg::StateSet*> mStates;
                std::vector<osg::ref_ptr<osg::Transform>> mTransforms;
            };

            explicit CaptureVisitor(osg::Node* skip, bool actor = false)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mSkip(skip)
                , mActor(actor)
            {
            }

            void apply(osg::Node& node) override
            {
                // The debug pass takes debug subtrees.
                if (&node == mSkip || node.getNodeMask() == Mask_Debug)
                    return;
                if (auto* processor = dynamic_cast<osgParticle::ParticleProcessor*>(&node))
                    mProcessors.push_back(processor);
                const std::size_t depth = mStates.size();
                if (node.getStateSet() != nullptr)
                    mStates.push_back(node.getStateSet());
                const bool updater = hasUpdater(node.getUpdateCallback()) || hasUpdater(node.getCullCallback());
                bool conditional = dynamic_cast<osg::Billboard*>(&node) != nullptr
                    || dynamic_cast<NifOsg::AutoTransform*>(&node) != nullptr
                    || dynamic_cast<osg::Switch*>(&node) != nullptr || dynamic_cast<osg::LOD*>(&node) != nullptr
                    || dynamic_cast<osg::Sequence*>(&node) != nullptr
                    || (node.getNodeMask() != ~0u && node.getNodeMask() != Mask_GpuProxy);
                for (const osg::Callback* callback = node.getCullCallback(); callback != nullptr;
                     callback = callback->getNestedCallback())
                    conditional = conditional || dynamic_cast<const SceneUtil::LightListCallback*>(callback) == nullptr;
                mUpdaterDepth += updater;
                mConditionalDepth += conditional;
                traverse(node);
                mConditionalDepth -= conditional;
                mUpdaterDepth -= updater;
                mStates.resize(depth);
            }

            void apply(osg::Drawable& drawable) override
            {
                if (drawable.getNodeMask() == Mask_Debug)
                    return;
                const std::size_t depth = mStates.size();
                if (drawable.getStateSet() != nullptr)
                    mStates.push_back(drawable.getStateSet());
                // Attach drops stateless skins' programs; flat ones draw nothing.
                if (std::none_of(mStates.begin(), mStates.end(),
                        [](const osg::StateSet* state) {
                            return state->getAttribute(osg::StateAttribute::PROGRAM) != nullptr;
                        })
                    && isFlatRig(drawable))
                {
                    mStates.resize(depth);
                    return;
                }
                const bool updater = hasUpdater(drawable.getUpdateCallback()) || hasUpdater(drawable.getCullCallback());
                auto* particles = dynamic_cast<SceneUtil::ParticleSystem*>(&drawable);
                if (particles != nullptr)
                {
                    if (particles->supportsGpu())
                        mParticles.push_back(particles);
                }
                else if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
                    mRigs.push_back(CapturedRig{ rig, mStates, mUpdaterDepth != 0 || updater });
                else if (auto* morph = dynamic_cast<SceneUtil::MorphGeometry*>(&drawable))
                    mMorphs.push_back(morph);
                else if (auto* holder = dynamic_cast<SceneUtil::RigGeometryHolder*>(&drawable))
                {
                    for (int i = 0; i < 2; ++i)
                        if (SceneUtil::OsgaRigGeometry* geometry = holder->getGeometry(i))
                            mGeometries.push_back(geometry);
                }
                else if (osg::Geometry* geometry = drawable.asGeometry())
                    mGeometries.push_back(geometry);
                if (particles == nullptr && mActor && !mUpdaterDepth && !updater && !mConditionalDepth
                    && (drawable.getNodeMask() == ~0u || drawable.getNodeMask() == Mask_GpuProxy)
                    && drawable.getDrawCallback() == nullptr && foreignCullCallback(drawable) == nullptr)
                {
                    Part part{ &drawable, nullptr, mStates, {} };
                    for (osg::Node* node : getNodePath())
                    {
                        if (auto* group = node->asGroup())
                            part.mParent = group;
                        if (auto* transform = node->asTransform())
                            part.mTransforms.emplace_back(transform);
                    }
                    mParts.push_back(std::move(part));
                }
                mStates.resize(depth);
            }

            std::vector<Part> mParts;
            std::vector<SceneUtil::ParticleSystem*> mParticles;
            std::vector<osgParticle::ParticleProcessor*> mProcessors;
            std::vector<osg::Geometry*> mGeometries;
            std::vector<CapturedRig> mRigs;
            std::vector<SceneUtil::MorphGeometry*> mMorphs;

        private:
            osg::Node* mSkip;
            bool mActor;
            std::vector<const osg::StateSet*> mStates;
            unsigned int mUpdaterDepth = 0;
            unsigned int mConditionalDepth = 0;
        };
    }

    class GpuSceneNode : public osg::Group
    {
    public:
        GpuSceneNode() = default;
        GpuSceneNode(const GpuSceneNode& copy, const osg::CopyOp& copyop = osg::CopyOp::SHALLOW_COPY)
            : osg::Group(copy, copyop)
            , mScene(copy.mScene.load(std::memory_order_relaxed))
            , mRoot(copy.mRoot)
        {
        }
        META_Node(MWRender, GpuSceneNode)

        explicit GpuSceneNode(GpuScene* scene, GpuScene::Root root = 0)
            : mScene(scene)
            , mRoot(root)
        {
            setCullingActive(false);
            setUpdateCallback(new UpdateCallback);
        }

        void setScene(GpuScene* scene) { mScene.store(scene, std::memory_order_release); }

        void traverse(osg::NodeVisitor& nv) override
        {
            GpuScene* const scene = mScene.load(std::memory_order_acquire);
            if (scene != nullptr && nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
            {
                osgUtil::CullVisitor& cv = static_cast<osgUtil::CullVisitor&>(nv);
                // A face overlay draws the moving casters alone.
                const bool movers = mRoot == 0 && cv.getCurrentCamera()->getName() == "WorldShadowCamera"
                    && SceneUtil::faceContent(*cv.getCurrentCamera()) == SceneUtil::FaceContent::Movers;
                scene->recordView(cv, mRoot, !movers);
                if (mRoot == 0)
                    scene->recordDynamicCasters(cv);
                if (movers)
                    return;
            }
            osg::Group::traverse(nv);
        }

        osg::BoundingSphere computeBound() const override
        {
            GpuScene* const scene = mScene.load(std::memory_order_acquire);
            return scene != nullptr && mRoot == 0 ? scene->getResidentBound() : osg::BoundingSphere();
        }

    private:
        struct UpdateCallback : osg::NodeCallback
        {
            void operator()(osg::Node* node, osg::NodeVisitor* nv) override
            {
                GpuSceneNode& self = static_cast<GpuSceneNode&>(*node);
                // The world's node advances the scene.
                GpuScene* const scene = self.mScene.load(std::memory_order_acquire);
                if (scene != nullptr && self.mRoot == 0)
                    scene->update(nv->getFrameStamp()->getFrameNumber());
                traverse(node, nv);
            }
        };

        std::atomic<GpuScene*> mScene{ nullptr };
        GpuScene::Root mRoot = 0;
    };

    class GpuChunkNode : public osg::Node
    {
    public:
        GpuChunkNode() = default;
        GpuChunkNode(const GpuChunkNode& copy, const osg::CopyOp& copyop = osg::CopyOp::SHALLOW_COPY)
            : osg::Node(copy, copyop)
            , mScene(nullptr)
            , mLit(copy.mLit)
            , mBound(copy.mBound)
        {
        }
        META_Node(MWRender, GpuChunkNode)

        GpuChunkNode(
            GpuScene& scene, GpuScene::Id slot, GpuScene::Id generation, bool lit, const osg::BoundingSphere& bound)
            : mScene(&scene)
            , mSlot(slot)
            , mGeneration(generation)
            , mLit(lit)
            , mBound(bound)
        {
        }

        ~GpuChunkNode() override
        {
            if (GpuScene* const scene = mScene.load(std::memory_order_acquire))
                scene->releaseChunk(*this, mSlot);
        }

        void detach() { mScene.store(nullptr, std::memory_order_release); }
        bool isOwnedBy(const GpuScene& scene) const { return mScene.load(std::memory_order_acquire) == &scene; }
        GpuScene::Id getSlot() const { return mSlot; }
        GpuScene::Id getGeneration() const { return mGeneration; }
        bool isLit() const { return mLit; }
        void setBound(const osg::BoundingSphere& bound)
        {
            mBound = bound;
            dirtyBound();
        }
        static constexpr std::size_t sNone = std::numeric_limits<std::size_t>::max();
        std::size_t mResident = sNone;

        void traverse(osg::NodeVisitor& nv) override
        {
            GpuScene* const scene = mScene.load(std::memory_order_acquire);
            if (scene == nullptr || nv.getVisitorType() != osg::NodeVisitor::CULL_VISITOR)
                return;
            osgUtil::CullVisitor& cv = static_cast<osgUtil::CullVisitor&>(nv);
            scene->markChunk(cv, mSlot, mGeneration, mLit);
            if (cv.getComputeNearFarMode() != osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR && mBound.valid())
            {
                osg::BoundingBox box;
                box.expandBy(mBound);
                cv.updateCalculatedNearFar(*cv.getModelViewMatrix(), box);
            }
        }

        osg::BoundingSphere computeBound() const override { return mBound; }

    private:
        std::atomic<GpuScene*> mScene{ nullptr };
        GpuScene::Id mSlot = 0;
        GpuScene::Id mGeneration = 0;
        bool mLit = false;
        osg::BoundingSphere mBound;
    };

    /// Placeholder that builds a refused terrain chunk during cull.
    class GpuTerrainRetry : public Terrain::PendingChunk
    {
    public:
        GpuTerrainRetry(std::shared_ptr<GpuScene::CaptureLife> life, Terrain::TerrainDrawable& drawable,
            const osg::Vec3d& worldOffset, bool lit)
            : mLife(std::move(life))
            , mDrawable(&drawable)
            , mWorldOffset(worldOffset)
            , mLit(lit)
        {
            setCullingActive(false);
        }

        bool ready(osg::NodeVisitor& nv) override
        {
            if (getNumChildren() == 0 && nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
            {
                GpuScene* scene = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mLife->mMutex);
                    scene = mLife->mScene;
                }
                if (scene != nullptr && scene->isEnabled()
                    && scene->takeTerrainRetry(nv.getFrameStamp()->getFrameNumber()))
                    if (osg::ref_ptr<osg::Node> chunk = scene->buildTerrainChunk(*mDrawable, mWorldOffset, mLit))
                        addChild(chunk);
            }
            return getNumChildren() != 0;
        }

        void traverse(osg::NodeVisitor& nv) override
        {
            ready(nv);
            osg::Group::traverse(nv);
        }

    private:
        std::shared_ptr<GpuScene::CaptureLife> mLife;
        osg::ref_ptr<Terrain::TerrainDrawable> mDrawable;
        osg::Vec3d mWorldOffset;
        bool mLit;
    };

    class DispatchDrawable : public osg::Drawable
    {
    public:
        DispatchDrawable() = default;
        DispatchDrawable(const DispatchDrawable& copy, const osg::CopyOp& copyop = osg::CopyOp::SHALLOW_COPY)
            : osg::Drawable(copy, copyop)
            , mScene(copy.mScene.load(std::memory_order_relaxed))
            , mDispatcher(copy.mDispatcher)
        {
        }
        META_Node(MWRender, DispatchDrawable)

        DispatchDrawable(GpuScene& scene, GpuScene::Id dispatcher)
            : mScene(&scene)
            , mDispatcher(dispatcher)
        {
            setCullingActive(false);
            setSupportsDisplayList(false);
            setUseVertexArrayObject(false);
            setCullCallback(new ShadowLeafCull);
        }

        osg::BoundingBox computeBoundingBox() const override { return osg::BoundingBox(); }

        GpuScene* getScene() const { return mScene.load(std::memory_order_acquire); }
        GpuScene::Id getDispatcher() const { return mDispatcher; }

        /// Shadow cameras keep one dispatcher leaf.
        class ShadowLeafCull : public osg::DrawableCullCallback
        {
        public:
            bool cull(osg::NodeVisitor* nv, osg::Drawable* drawable, osg::RenderInfo*) const override
            {
                const auto* dispatch = static_cast<const DispatchDrawable*>(drawable);
                GpuScene* const scene = dispatch->getScene();
                osgUtil::CullVisitor* const cv = nv != nullptr ? nv->asCullVisitor() : nullptr;
                if (scene == nullptr || cv == nullptr || cv->getCurrentCamera() == nullptr)
                    return false;
                return cv->getCurrentCamera()->getName() == "ShadowCamera"
                    && !scene->ownsShadowLeaf(dispatch->getDispatcher());
            }
        };

        void detach() { mScene.store(nullptr, std::memory_order_release); }

    private:
        std::atomic<GpuScene*> mScene{ nullptr };
        GpuScene::Id mDispatcher = 0;
    };

    /// One object per sampler key.
    class GpuSampler : public osg::Sampler
    {
    public:
        // osg::Sampler compares every instance equal.
        int compare(const osg::StateAttribute& sa) const override
        {
            COMPARE_StateAttribute_Types(GpuSampler, sa);
            if (this < &rhs)
                return -1;
            if (this > &rhs)
                return 1;
            return 0;
        }

    protected:
        ~GpuSampler() override = default;
    };

    struct GpuScene::Textures
    {
        using StorageKey = MWRender::StorageKey;
        using SamplerKey = MWRender::SamplerKey;

        /// Budget record; tiers appear only under pressure.
        struct Proxy
        {
            struct Tier
            {
                osg::ref_ptr<osg::Image> mImage;
                osg::ref_ptr<osg::Texture2D> mTexture;
                std::size_t mBytes = 0;
            };

            osg::ref_ptr<osg::Image> mImage;
            /// Tier zero; the scene owns it.
            osg::ref_ptr<osg::Texture2D> mSource;
            osg::ref_ptr<osg::Texture2D> mTemplate;
            osg::ref_ptr<osg::Texture2D> mTexture;
            StorageKey mKey;
            std::vector<Tier> mTiers;
            std::size_t mBytes = 0;
            std::uint32_t mUsers = 0;
            unsigned int mLastVisible = 0;
            unsigned int mCurrent = 0;
            unsigned int mDesired = 0;
            unsigned int mFloor = 0;
            bool mPrepared = false;
            bool mRetiring = false;
            std::vector<Id> mMaterials;
        };

        /// Builds proxy tiers on a worker thread.
        class TierWork : public SceneUtil::WorkItem
        {
        public:
            void doWork() override { buildTiers(*this); }

            Id mProxy = sInvalid;
            osg::ref_ptr<osg::Image> mImage;
            osg::ref_ptr<osg::Texture2D> mTemplate;
            StorageKey mKey;
            unsigned int mFloor = 0;
            std::vector<Proxy::Tier> mTiers;
        };

        /// The next frame resolves the new setting.
        void setBudget(int budget)
        {
            mBudgetSetting = budget;
            mResolved = false;
        }

        /// @param deviceBytes What the device reports free.
        void resolve(std::size_t deviceBytes, bool shared)
        {
            if (mResolved)
                return;
            mResolved = true;
            std::string_view source;
            std::size_t mib = 0;
            if (mBudgetSetting > 0)
            {
                mib = static_cast<std::size_t>(mBudgetSetting);
                source = "setting";
            }
            else if (mBudgetSetting < 0)
            {
                mib = deviceTextureMib(deviceBytes, shared);
                source = shared ? "shared device" : "device";
                if (mib == 0)
                {
                    // Unknown budgets still need eviction pressure.
                    mib = 1024;
                    source = "fallback";
                }
            }
            mBudgetBytes = mib << 20;
            if (mBudgetBytes == 0)
                Log(Debug::Info) << "GPU texture budget is unlimited.";
            else
                Log(Debug::Info) << "GPU texture budget: " << source << ", " << mib << " MiB.";
        }

        osg::ref_ptr<osg::Sampler> sampler(const osg::Texture& texture)
        {
            const SamplerKey key = samplerKey(texture);
            const auto found = mSamplers.find(key);
            if (found != mSamplers.end())
                return found->second;
            osg::ref_ptr<GpuSampler> result = new GpuSampler;
            result->setWrap(osg::Texture::WRAP_S, texture.getWrap(osg::Texture::WRAP_S));
            result->setWrap(osg::Texture::WRAP_T, texture.getWrap(osg::Texture::WRAP_T));
            result->setWrap(osg::Texture::WRAP_R, texture.getWrap(osg::Texture::WRAP_R));
            result->setFilter(osg::Texture::MIN_FILTER, texture.getFilter(osg::Texture::MIN_FILTER));
            result->setFilter(osg::Texture::MAG_FILTER, texture.getFilter(osg::Texture::MAG_FILTER));
            result->setMaxAnisotropy(texture.getMaxAnisotropy());
            result->setMinLOD(texture.getMinLOD());
            result->setMaxLOD(texture.getMaxLOD());
            result->setLODBias(texture.getLODBias());
            result->setBorderColor(texture.getBorderColor());
            result->setShadowCompareFunc(texture.getShadowCompareFunc());
            result->setShadowTextureMode(
                texture.getShadowComparison() ? texture.getShadowTextureMode() : osg::Texture::NONE);
            mSamplers.emplace(key, result);
            return result;
        }

        void makeBindless(PendingMaterial& material);
        void useProxies(PendingMaterial& material);
        void prepareTiers();
        std::shared_ptr<TierWork> pickTiers();
        void backProxy(Proxy& proxy);
        static void buildTiers(TierWork& work);
        void attachTiers(TierWork& work);
        void manage(GpuScene& scene, unsigned int frame);
        void switchTier(GpuScene& scene, Id proxy, unsigned int tier);
        /// Records budget bytes without building a proxy.
        Id track(osg::Texture& texture, osg::ref_ptr<osg::Texture>& out);
        void release(const PendingMaterial& material);
        void release(const PendingRetire& retired)
        {
            if (retired.mBytes != 0)
            {
                std::set<osg::Texture*> textures;
                for (const osg::ref_ptr<osg::Texture>& texture : retired.mMaterial.mTextures)
                    if (texture != nullptr && textures.insert(texture.get()).second)
                        releaseTexture(*texture);
                mPendingBytes -= std::min(mPendingBytes, retired.mBytes);
            }
            if (retired.mProxy < mProxies.size())
            {
                Proxy& proxy = mProxies[retired.mProxy];
                proxy.mRetiring = false;
                if (proxy.mImage == nullptr)
                    mFreeProxies.push_back(retired.mProxy);
            }
            release(retired.mMaterial);
        }

        static void releaseTexture(osg::Texture& texture)
        {
            if (texture.getImage(0) != nullptr)
                texture.releaseGLObjects(nullptr);
        }

        /// Budget left after the geometry buffers.
        std::size_t budget() const
        {
            const std::size_t reserved = mReservedBytes.load(std::memory_order_relaxed);
            return mBudgetBytes == 0 ? 0 : std::max(mBudgetBytes / 4, mBudgetBytes - std::min(reserved, mBudgetBytes));
        }
        int mBudgetSetting = -1;
        /// The device takes BC textures as decoded texels.
        bool mDecodedBlocks = false;
        std::size_t mProxyBytes = 0;
        std::size_t mPendingBytes = 0;
        std::size_t mBudgetBytes = 0;
        /// Buffer capacities the draw thread holds.
        std::atomic<std::size_t> mReservedBytes{ 0 };
        std::uint64_t mMipChanges = 0;
        bool mResolved = false;
        std::map<SamplerKey, osg::ref_ptr<osg::Sampler>> mSamplers;
        std::map<std::pair<const osg::Image*, StorageKey>, Id> mProxyIds;
        std::vector<Proxy> mProxies;
        std::vector<Id> mFreeProxies;
        SceneUtil::WorkQueue* mWorkQueue = nullptr;
        std::shared_ptr<TierWork> mTierWork;
    };

    struct GpuScene::MaterialSource
    {
        std::vector<const osg::StateSet*> mPath;
        std::shared_ptr<Terrain::CompositeMap> mComposite;
        const osg::StateSet::RefAttributePair* mMaterial = nullptr;
        std::array<const osg::StateSet::RefUniformPair*, sSlotCount> mMaps{};
        std::array<const osg::StateSet::RefAttributePair*, sSlotCount> mTextures{};
        std::array<int, sSlotCount> mUnits{};
        bool mMapsInitialized = false;
        std::uint32_t mUvMask = 0;
        const osg::StateSet::RefUniformPair* mEnvMapColor = nullptr;
        const osg::StateSet::RefUniformPair* mAlphaRef = nullptr;
        const osg::StateSet::RefUniformPair* mLumaBias = nullptr;
        const osg::StateSet::RefUniformPair* mAlpha = nullptr;
        const osg::StateSet::RefUniformPair* mActorFade = nullptr;
        const osg::StateSet::RefUniformPair* mEffectFade = nullptr;
        const osg::StateSet::RefUniformPair* mBumpMatrix = nullptr;
        const osg::StateSet::RefUniformPair* mSunAmbient = nullptr;
        std::array<const osg::StateSet::RefUniformPair*, 8> mTexMats{};
    };
}

#ifdef OPENMW_USE_VULKAN
#include "clockwork/scene/gpuscenevk.hpp"
#else
namespace MWRender
{
    struct GpuScene::Vk
    {
    };
}
#endif

#endif
