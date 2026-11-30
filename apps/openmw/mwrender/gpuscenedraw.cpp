#include "gpusceneinternal.hpp"
#include "gpuscenematerial.hpp"
#include "skyutil.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <iterator>
#include <limits>
#include <osg/AutoTransform>
#include <osg/Billboard>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/PagedLOD>
#include <osg/Sequence>
#include <osg/Switch>
#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystemUpdater>
#include <span>
#include <typeinfo>
#include <unordered_map>
#include <utility>

#include <components/diagnostics/scope.hpp>
#include <components/misc/constants.hpp>
#include <components/nifosg/particle.hpp>
#include <components/sceneutil/particlesystem.hpp>
#include <components/sceneutil/visitor.hpp>
#include <components/sceneutil/worldshadows.hpp>

namespace MWRender
{
    namespace
    {
        /// A local radius under the matrix's largest scale.
        float worldRadius(double radius, const osg::Matrixd& world)
        {
            const osg::Vec3d scale = world.getScale();
            return static_cast<float>(radius * std::max({ scale.x(), scale.y(), scale.z() }));
        }

        /// What a local shadow slot camera draws.
        const SceneUtil::SlotCaster* slotCaster(osgUtil::CullVisitor& cv)
        {
            return dynamic_cast<const SceneUtil::SlotCaster*>(cv.getCurrentCamera()->getUserData());
        }

        /// An actor's root has exactly the actor or player mask.
        bool underActor(const osg::NodePath& path)
        {
            return std::any_of(path.begin(), path.end(), [](const osg::Node* node) {
                return node->getNodeMask() == Mask_Actor || node->getNodeMask() == Mask_Player;
            });
        }

        const osg::Node* receiverActor(const osg::NodePath& path, const osg::Geometry& geometry)
        {
            const osg::Node* actor = nullptr;
            osg::StateAttribute::GLModeValue blend = osg::StateAttribute::OFF;
            const auto apply = [&](const osg::StateSet* state) {
                if (state == nullptr)
                    return;
                const auto mode = state->getMode(GL_BLEND);
                if (mode != osg::StateAttribute::INHERIT
                    && (!(blend & osg::StateAttribute::OVERRIDE) || (mode & osg::StateAttribute::PROTECTED)))
                    blend = mode;
            };
            for (const osg::Node* node : path)
            {
                const auto mask = node->getNodeMask();
                if (mask == Mask_FirstPerson || mask == Mask_Effect)
                    return nullptr;
                if (mask == Mask_Actor || mask == Mask_Player)
                    actor = node;
                // Cull updaters leave the authored node states intact.
                apply(node->getStateSet());
            }
            if (path.empty() || path.back() != &geometry)
                apply(geometry.getStateSet());
            return (blend & osg::StateAttribute::ON) ? nullptr : actor;
        }

        /// Spell, blood and projectile roots have exactly the effect mask.
        bool underEffect(const osg::NodePath& path)
        {
            return std::any_of(
                path.begin(), path.end(), [](const osg::Node* node) { return node->getNodeMask() == Mask_Effect; });
        }

        /// Hashes geometry and alpha state affecting world shadows.
        class PoseHash : public osg::NodeVisitor
        {
        public:
            explicit PoseHash(std::vector<const osg::StateSet*>& states)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mStates(states)
            {
                // Moving particles and effects cast nothing.
                setTraversalMask(GpuScene::sWorldCasterMask);
            }

            void apply(osg::Node& node) override
            {
                mix(node.getNodeMask());
                if (node.getStateSet() != nullptr)
                    mStates.push_back(node.getStateSet());
                traverse(node);
                if (node.getStateSet() != nullptr)
                    mStates.pop_back();
            }

            void apply(osg::Drawable& drawable) override
            {
                mix(drawable.getNodeMask());
                if (drawable.getStateSet() != nullptr)
                    mStates.push_back(drawable.getStateSet());
                mixAlpha();
                if (drawable.getStateSet() != nullptr)
                    mStates.pop_back();
            }

            void apply(osg::Switch& node) override
            {
                for (unsigned int i = 0; i < node.getNumChildren(); ++i)
                    mix(node.getValue(i));
                apply(static_cast<osg::Node&>(node));
            }

            void apply(osg::Transform& node) override
            {
                osg::Matrix matrix;
                node.computeLocalToWorldMatrix(matrix, this);
                for (int i = 0; i < 16; ++i)
                    mix(matrix.ptr()[i]);
                apply(static_cast<osg::Node&>(node));
            }

            std::size_t mHash = 0;

        private:
            void mixAlpha()
            {
                osg::StateAttribute::GLModeValue blend = osg::StateAttribute::OFF;
                for (const osg::StateSet* state : mStates)
                {
                    const auto mode = state->getMode(GL_BLEND);
                    if (mode != osg::StateAttribute::INHERIT
                        && (!(blend & osg::StateAttribute::OVERRIDE) || (mode & osg::StateAttribute::PROTECTED)))
                        blend = mode;
                }
                const auto* alpha = resolvePair<osg::StateSet::RefAttributePair>(mStates,
                    [](const osg::StateSet& state) { return state.getAttributePair(osg::StateAttribute::ALPHAFUNC); });
                const int function = alpha == nullptr
                    ? GL_ALWAYS
                    : static_cast<const osg::AlphaFunc*>(alpha->first.get())->getFunction();
                // Opaque shadows ignore texture alpha and its coordinates.
                if (!(blend & osg::StateAttribute::ON) && function == GL_ALWAYS)
                    return;
                const auto uniform = [&](const char* name) {
                    return resolvePair<osg::StateSet::RefUniformPair>(
                        mStates, [name](const osg::StateSet& state) { return state.getUniformPair(name); });
                };
                mix(uniformValue(uniform("alpha"), 1.f));
                mix(uniformValue(uniform("actorFade"), 1.f));
                mix(uniformValue(uniform("effectFade"), 0.f));
                mix(uniformValue(uniform("alphaRef"), 0.f));
                const auto* material = resolvePair<osg::StateSet::RefAttributePair>(mStates,
                    [](const osg::StateSet& state) { return state.getAttributePair(osg::StateAttribute::MATERIAL); });
                const auto* sceneMaterial
                    = material == nullptr ? nullptr : dynamic_cast<const SceneUtil::Material*>(material->first.get());
                mix(sceneMaterial == nullptr ? 1.f : sceneMaterial->getDiffuse().a());
                const int unit = uniformValue(uniform("diffuseMap"), 0);
                if (unit >= 0 && unit < static_cast<int>(std::size(sTexMatNames)))
                {
                    const osg::Matrixf matrix = uniformValue(uniform(sTexMatNames[unit]), osg::Matrixf::identity());
                    for (int row = 0; row < 2; ++row)
                        for (int column = 0; column < 4; ++column)
                            mix(matrix(column, row));
                }
            }

            std::vector<const osg::StateSet*>& mStates;

            template <class T>
            void mix(T value)
            {
                mHash ^= std::hash<T>{}(value) + 0x9e3779b97f4a7c15ull + (mHash << 6) + (mHash >> 2);
            }
        };

        /// Collects boxes of the drawables world faces draw.
        class PartBoxes : public osg::NodeVisitor
        {
        public:
            explicit PartBoxes(std::vector<SceneUtil::WorldPart>& out)
                : osg::NodeVisitor(TRAVERSE_ACTIVE_CHILDREN)
                , mOut(out)
            {
                setTraversalMask(GpuScene::sWorldCasterMask);
            }

            void apply(osg::Transform& node) override
            {
                const osg::Matrix parent = mMatrix;
                node.computeLocalToWorldMatrix(mMatrix, this);
                traverse(node);
                mMatrix = parent;
            }

            void apply(osg::Drawable& drawable) override
            {
                const osg::BoundingBox& box = drawable.getBoundingBox();
                if (!box.valid())
                    return;
                const osg::Vec3f half = (box._max - box._min) * 0.5f;
                mOut.push_back({ box.center() * mMatrix,
                    { osg::Matrix::transform3x3(osg::Vec3f(half.x(), 0.f, 0.f), mMatrix),
                        osg::Matrix::transform3x3(osg::Vec3f(0.f, half.y(), 0.f), mMatrix),
                        osg::Matrix::transform3x3(osg::Vec3f(0.f, 0.f, half.z()), mMatrix) } });
            }

        private:
            std::vector<SceneUtil::WorldPart>& mOut;
            osg::Matrix mMatrix;
        };

        /// Finds a drawable a world face draws.
        class FindCasting : public osg::NodeVisitor
        {
        public:
            FindCasting()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
                setTraversalMask(GpuScene::sWorldCasterMask);
            }

            void apply(osg::Node& node) override
            {
                if (mFound)
                    return;
                if (node.getStateSet() != nullptr)
                    mStates.push_back(node.getStateSet());
                traverse(node);
                if (node.getStateSet() != nullptr)
                    mStates.pop_back();
            }

            void apply(osg::Drawable& drawable) override
            {
                if (mFound)
                    return;
                // A bucket folds its path the same way.
                osg::ref_ptr<osg::StateSet> merged = new osg::StateSet;
                for (const osg::StateSet* state : mStates)
                    merged->merge(*state);
                if (drawable.getStateSet() != nullptr)
                    merged->merge(*drawable.getStateSet());
                mFound = worldCasts(*merged);
            }

            std::vector<const osg::StateSet*> mStates;
            bool mFound = false;
        };

        bool castsGeometry(osg::Node& node)
        {
            FindCasting visitor;
            node.accept(visitor);
            return visitor.mFound;
        }

        std::size_t poseHash(osg::Node& node)
        {
            thread_local std::vector<const osg::StateSet*> states;
            states.clear();
            PoseHash visitor(states);
            node.accept(visitor);
            return visitor.mHash;
        }

        void partBoxes(osg::Node& node, std::vector<SceneUtil::WorldPart>& out)
        {
            out.clear();
            PartBoxes visitor(out);
            node.accept(visitor);
        }

        /// Flags moved parts; true when one starts moving.
        bool flagMoved(const std::vector<SceneUtil::WorldPart>& now, const std::vector<SceneUtil::WorldPart>& before,
            std::vector<bool>& moved)
        {
            // Another set of parts starts unmoved.
            if (now.size() != before.size())
            {
                moved.assign(now.size(), false);
                return false;
            }
            bool started = false;
            for (std::size_t i = 0; i < now.size(); ++i)
                if (!moved[i] && now[i] != before[i])
                {
                    moved[i] = true;
                    started = true;
                }
            return started;
        }

        osg::BoundingSphered parentBound(const osg::Node& node)
        {
            const osg::BoundingSphere& bound = node.getBound();
            return osg::BoundingSphered(osg::Vec3d(bound.center()), bound.radius());
        }

        void setParticleDepth(osg::Geometry& geometry, const std::vector<const osg::StateSet*>& path)
        {
            const osg::ref_ptr<osg::StateSet> state = particleDepthState(path, geometry.getStateSet());
            if (state != nullptr)
                geometry.setStateSet(state);
        }
    }

    void GpuParticleCallback::prepareTail(GpuScene::ParticleEntry& entry, unsigned int frame) const
    {
        GpuScene& scene = *mScene.load(std::memory_order_relaxed);
        osg::Geometry& geometry = source(frame);
        std::vector<const osg::StateSet*> path;
        path.reserve(entry.mStates.size() + 1);
        for (const auto& state : entry.mStates)
            path.push_back(state);
        setParticleDepth(geometry, path);
        path.push_back(geometry.getStateSet());
        const auto [mesh, surface] = resolveLocked(geometry, path, frame, true, nullptr);
        if (mesh == GpuScene::sInvalid || surface.mBucket == GpuScene::sInvalid)
        {
            entry.mDraw.mGeometry = nullptr;
            return;
        }
        auto& draw = entry.mDraw;
        draw.mGeometry = &geometry;
        draw.mKind = GpuKind::Mesh;
        draw.mProducer = mProducer;
        draw.mMesh = mesh;
        draw.mGeneration = scene.mMeshes[mesh].mGeneration;
        draw.mBucket = surface.mBucket;
        draw.mMaterial = surface.mMaterial;
        if (draw.mFade < 1.f)
            draw.mBucket = scene.getFadeBucketLocked(draw.mBucket);
        scene.markMaterialLocked(draw.mMaterial, frame);
        if (entry.mStorage == nullptr && !entry.mOutputDenied)
        {
            const char* fallback = nullptr;
            entry.mStorage = scene.reserveParticles(*entry.mSystem, &fallback);
            entry.mFeedback = {};
            scene.noteWeatherPath(entry, fallback);
        }
    }

    bool GpuScene::isCulled(const ViewRecord& view, const osg::BoundingSphered& bound)
    {
        if (!bound.valid())
            return false;
        const osg::Vec3d center = bound.center() - view.mOrigin;
        for (const osg::Vec4f& plane : view.mPlanes)
            if (center.x() * plane.x() + center.y() * plane.y() + center.z() * plane.z() + plane.w() < -bound.radius())
                return true;
        return false;
    }

    /// One record per cull traversal.
    GpuScene::ViewRecord& GpuScene::cullRecord(osgUtil::CullVisitor& cv, unsigned int frame)
    {
        ViewRecord& view = mViews[ViewKey(frame, cv.getCurrentCamera())];
        osgUtil::RenderStage* stage = cv.getCurrentRenderStage();
        if (view.mStage != stage)
        {
            view.mStage = stage;
            const osg::RefMatrix* matrix = stage->getInitialViewMatrix();
            view.mOrigin = matrix != nullptr ? osg::Matrixd::inverse(*matrix).getTrans() : osg::Vec3d();
            view.mHasParams = false;
            view.mDispatched = false;
            view.mPrepared = false;
            view.mNextOrder = 0;
            view.mChunks.clear();
            view.mOrdered.clear();
            if (frame > 0)
            {
                const auto previous = mViews.find(ViewKey(frame - 1, cv.getCurrentCamera()));
                if (previous != mViews.end())
                    view.mOrdered.reserve(previous->second.mOrdered.size());
            }
            view.mCluster = ClusterState{};
            view.mDynamic.clear();
            view.mReceivers.clear();
            view.mActorBounds.clear();
            view.mSkins.clear();
            view.mParticles.reset();
            view.mHeat.clear();
            view.mFrame.reset();
            view.mCapture.reset();
        }
        return view;
    }

    void GpuScene::discardFrame(unsigned int frame)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        std::erase_if(mViews, [frame](const auto& entry) { return entry.first.first == frame; });
        // A recull of the frame searches the paths again.
        for (auto& [system, entry] : mParticleSystems)
            if (entry.mPathFrame == frame)
                entry.mPathFrame = ~0u;
    }

    void GpuScene::advanceParticles(osgUtil::CullVisitor& cv, Root root)
    {
        std::vector<osg::ref_ptr<osg::Group>> tails;
        std::vector<osg::ref_ptr<osg::Group>> released;
        std::vector<decltype(mParticleSystems)::node_type> retired;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            osg::Node* anchor = rootLightsLocked(root);
            if (anchor == nullptr)
                anchor = root == 0 ? mNode.get() : mRoots.at(root - 1).get();
            osg::NodePath prefix;
            osg::NodePath path;
            osg::NodePath joined;
            bool hasPrefix = false;
            const unsigned int frame = cv.getFrameStamp()->getFrameNumber();
            for (auto current = mParticleSystems.begin(); current != mParticleSystems.end();)
            {
                auto& [system, entry] = *current++;
                if (entry.mRoot != root || !cv.validNodeMask(*system))
                    continue;
                applyParticleBounds(entry);
                auto& schedule = *entry.mSchedule;
                schedule.mAnchor = anchor;
                // Later views of the frame find the same path.
                if (entry.mPathFrame == frame && entry.mEpoch == mParticleEpoch)
                    continue;
                // Registered paths stay attached; their records refresh them.
                if (entry.mParked && entry.mTail == nullptr && schedule.mAttached)
                {
                    entry.mEpoch = mParticleEpoch;
                    entry.mPathFrame = frame;
                    continue;
                }
                if (SceneUtil::findParentalPath(*system, anchor, path))
                {
                    if (entry.mTail != nullptr)
                    {
                        released.emplace_back();
                        released.back().swap(entry.mTail);
                        if (entry.mAnimation != nullptr)
                        {
                            released.emplace_back();
                            released.back().swap(entry.mAnimation);
                        }
                        entry.mAnimationSource = nullptr;
                    }
                    if (!schedule.mAttached)
                        for (auto& record : schedule.mNodes)
                            setWeatherTail(*record.mNode, nullptr, record.mWeatherOperators);
                    schedule.mAttached = true;
                    entry.mEpoch = mParticleEpoch;
                    if (!hasPrefix)
                    {
                        const auto parents = anchor->getParentalNodePaths();
                        prefix.assign(parents.front().begin(), std::prev(parents.front().end()));
                        hasPrefix = true;
                    }
                    joined.assign(prefix.begin(), prefix.end());
                    joined.insert(joined.end(), path.begin(), path.end());
                    if (entry.mDrawFrame != frame)
                        GpuParticleCallback::capturePath(entry, joined);
                    entry.mPathFrame = frame;
                    continue;
                }
                schedule.mAttached = false;
                const bool detached = entry.mTail == nullptr;
                if (detached && schedule.mOrder.empty() && schedule.mNodes.size() == 1
                    && typeid(*system) == typeid(SceneUtil::ParticleSystem) && system->getEmissionCapacity() != 0)
                {
                    schedule.mNodes.front().mWorld = entry.mWorld;
                    schedule.mOrder.push_back(0);
                }
                // Stepless tails, other worlds and sky-off weather retire at once.
                const bool lost = (detached && schedule.mOrder.empty()) || entry.mEpoch != mParticleEpoch
                    || (entry.mWeather && !mSkyEnabled.load(std::memory_order_relaxed));
                bool exhausted = false;
                if (lost)
                {
                    exhausted = entry.mStorage == nullptr || retireParticles(entry, true);
                    if (!exhausted)
                    {
                        // A busy reader delays the release.
                        entry.mDraw.mGeometry = nullptr;
                        continue;
                    }
                }
                else if (entry.mStorage == nullptr)
                {
                    SceneUtil::ParticleSystem::ScopedReadLock particleLock(*system->getReadWriteMutex());
                    exhausted = system->areAllParticlesDead();
                }
                else if (entry.mTail != nullptr && entry.mFeedback.mValid && entry.mFeedback.mAlive == 0)
                {
                    if (retired.capacity() == 0)
                        retired.reserve(mParticleSystems.size());
                    exhausted = retireParticles(entry);
                }
                if (exhausted)
                {
                    if (retired.capacity() == 0)
                        retired.reserve(mParticleSystems.size());
                    retired.push_back(mParticleSystems.extract(system));
                    continue;
                }
                if (detached)
                {
                    osg::ref_ptr<osg::Group> tail = new osg::Group;
                    tail->setCullingActive(false);
                    for (const std::size_t index : schedule.mOrder)
                    {
                        auto& node = schedule.mNodes[index];
                        setWeatherTail(*node.mNode, &entry.mWorld, node.mWeatherOperators);
                        osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform(node.mWorld);
                        transform->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
                        transform->addChild(node.mNode);
                        tail->addChild(transform);
                    }
                    entry.mTail = std::move(tail);
                }
                const bool animated = entry.mAnimation != nullptr && entry.mAnimationFrame != frame;
                if (animated)
                {
                    if (detached)
                        entry.mAnimation->setStateSet(
                            new osg::StateSet(*entry.mStates[entry.mAnimationState], osg::CopyOp::SHALLOW_COPY));
                    osg::NodeVisitor update(osg::NodeVisitor::UPDATE_VISITOR);
                    update.setFrameStamp(const_cast<osg::FrameStamp*>(cv.getFrameStamp()));
                    update.setTraversalNumber(cv.getTraversalNumber());
                    entry.mAnimation->getUpdateCallback()->run(entry.mAnimation, &update);
                    entry.mStates[entry.mAnimationState] = entry.mAnimation->getStateSet();
                }
                if (detached || animated || entry.mDraw.mGeometry == nullptr)
                    if (auto* callback = dynamic_cast<GpuParticleCallback*>(system->getCullCallback());
                        callback != nullptr && callback->belongsTo(*this))
                        callback->prepareTail(entry, frame);
                if (animated)
                    entry.mAnimationFrame = frame;
                tails.push_back(entry.mTail);
            }
        }
        released.clear();
        retired.clear();
        for (const auto& tail : tails)
            tail->accept(cv);
    }

    void GpuScene::recordView(osgUtil::CullVisitor& cv, Root root, bool residents)
    {
        if (!isEnabled())
            return;
        advanceParticles(cv, root);
        // Runs beside dynamic refreshes.
        refreshLiveMaterials(cv);
        const osg::CullingSet& cullingSet = cv.getCurrentCullingSet();
        const osg::Polytope& frustum = cullingSet.getFrustum();
        const osg::Polytope::ClippingMask mask = frustum.getCurrentMask();
        const unsigned int frame = cv.getFrameStamp()->getFrameNumber();

        std::unique_lock<std::mutex> lock(mMutex);
        mDispatchingViews[{ cv.getCurrentCamera(), &cv }]
            = Dispatching{ frame, root, cv.getCurrentStateGraph()->getStateSet() };
        if (cv.getCurrentCamera() == mPrepassCamera)
        {
            // Capped, so a stall cannot finish a crossfade.
            const double now = cv.getFrameStamp()->getReferenceTime();
            mFadeTime += std::clamp(now - mFadeStamp, 0.0, static_cast<double>(sMaxFadeStep));
            mFadeStamp = now;
        }
        ViewRecord& view = cullRecord(cv, frame);
        view.mRoot = root;
        view.mLocationProfileActive.reset();
        if (const auto* lights = rootLightsLocked(root))
            if (const auto* state = lights->getStateSet())
                if (const auto* uniform = state->getUniform("locationRenderingProfileActive"))
                {
                    bool active = false;
                    if (uniform->get(active))
                        view.mLocationProfileActive = active;
                }
        const osg::Matrixd& modelView = *cv.getModelViewMatrix();
        view.mOrigin = osg::Matrixd::inverse(modelView).getTrans();
        view.mRelativeView = osg::Matrixd::translate(view.mOrigin) * modelView;
        view.mShadow = cv.getCurrentCamera()->getName() == "ShadowCamera";
        const bool worldFace = cv.getCurrentCamera()->getName() == "WorldShadowCamera";
        view.mWorldFace = worldFace;
        if (view.mShadow)
            cv.getCurrentCamera()->getUserValue("clockworkShadowMap", view.mCascade);
        view.mPlanes.clear();
        const auto keep = [&](const osg::Plane& plane) {
            if (view.mPlanes.size() < sMaxPlanes)
                view.mPlanes.emplace_back(static_cast<float>(plane[0]), static_cast<float>(plane[1]),
                    static_cast<float>(plane[2]), static_cast<float>(plane.distance(view.mOrigin)));
        };
        const osg::Polytope::PlaneList& planes = frustum.getPlaneList();
        for (unsigned int i = 0; i < planes.size(); ++i)
            if (mask & (1u << i))
                keep(planes[i]);
        // Cull callback planes reach the culling set below a transform.
        const osg::Polytope::PlaneList& added = cv.getProjectionCullingStack().back().getFrustum().getPlaneList();
        for (std::size_t i = planes.size(); i < added.size(); ++i)
        {
            osg::Plane plane = added[i];
            plane.transformProvidingInverse(modelView);
            keep(plane);
        }
        view.mPixelSizeVector = cullingSet.getPixelSizeVector();
        if (cv.getViewport() != nullptr)
            view.mCluster.mScreenRes = osg::Vec2f(
                static_cast<float>(cv.getViewport()->width()), static_cast<float>(cv.getViewport()->height()));
        if (cv.getViewport() != nullptr)
            view.mPixelSizeVector = osg::CullingSet::computePixelSizeVector(
                *cv.getViewport(), *cv.getProjectionMatrix(), view.mRelativeView);
        view.mSmallFeaturePixelSize = (cullingSet.getCullingMask() & osg::CullingSet::SMALL_FEATURE_CULLING)
            ? cullingSet.getSmallFeatureCullingPixelSize()
            : 0.f;
        if (cv.getProjectionMatrix() != nullptr)
            view.mProjection = *cv.getProjectionMatrix();
        view.mViewPoint = osg::Vec3d(cv.getReferenceViewPoint()) * osg::Matrixd::inverse(view.mRelativeView);
        view.mLodScale = cv.getLODScale();
        view.mOcclusion = cv.getCurrentCamera() == mPrepassCamera && cv.getProjectionMatrix() != nullptr
            && cv.getModelViewMatrix() != nullptr;
        if (view.mOcclusion)
        {
            // Reversed depth folds in double, as the draws do.
            osg::Matrixd reversed;
            reversed(2, 2) = -0.5;
            reversed(3, 2) = 0.5;
            view.mViewProj = osg::Matrixf(view.mRelativeView * *cv.getProjectionMatrix() * reversed);
        }
        view.mHasParams = true;
        const bool nearFar = cv.getComputeNearFarMode() != osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR;
        mViewRecords.fetch_add(1, std::memory_order_relaxed);
        // Residents belong to the world root.
        if (residents && root == 0
            && (cv.getTraversalMask() & (Mask_Static | Mask_Object | Mask_Terrain | Mask_Groundcover)))
        {
            mResidentScans.fetch_add(mResidents.size(), std::memory_order_relaxed);
            for (const Resident& resident : mResidents)
            {
                if (resident.mSlot >= mChunks.size() || mChunks[resident.mSlot].mGeneration != resident.mGeneration)
                    continue;
                const Chunk& chunk = mChunks[resident.mSlot];
                // Other views reach paged chunks through the scene graph.
                if (chunk.mProducer == GpuProducer::Paged && !worldFace)
                    continue;
                if (!(chunk.mMask & cv.getTraversalMask()) || (chunk.mFixture && worldFace))
                    continue;
                if (isCulled(view, chunk.mBounds))
                    continue;
                addChunk(view, resident.mSlot, resident.mGeneration, frame);
                if (nearFar && chunk.mBounds.valid())
                {
                    osg::BoundingBox box;
                    box.expandBy(osg::BoundingSphere(
                        chunk.mBounds.center() - view.mOrigin, static_cast<float>(chunk.mBounds.radius())));
                    cv.updateCalculatedNearFar(view.mRelativeView, box);
                }
            }
        }
        recordRegisteredRigs(cv, view, nearFar, modelView);
        lock.unlock();
        if (root == 0 && (cv.getTraversalMask() & Mask_ParticleSystem))
            recordParked(cv, view, modelView, nearFar);
    }

    void GpuScene::recordRegisteredRigs(
        osgUtil::CullVisitor& cv, ViewRecord& view, bool nearFar, const osg::Matrix& modelView)
    {
        if (!isEnabled() || !mSkinSupported.load(std::memory_order_relaxed))
            return;
        if (!(cv.getTraversalMask() & (Mask_Actor | Mask_Player)))
            return;
        const unsigned int frame = cv.getFrameStamp()->getFrameNumber();
        const SceneUtil::SlotCaster* const slot = view.mShadow ? slotCaster(cv) : nullptr;
        const osg::Node* const limb = slot != nullptr ? slot->mLimb : nullptr;
        std::size_t first = 0;
        while (first < mRigRegistry.size())
        {
            SceneUtil::PositionAttitudeTransform& actor = *mRigRegistry[first].mActor;
            std::size_t last = first + 1;
            while (last < mRigRegistry.size() && mRigRegistry[last].mActor == &actor)
                ++last;
            if (mRigRegistry[first].mRoot != view.mRoot || (slot != nullptr && slot->mCaster != &actor)
                || !(actor.getNodeMask() & cv.getTraversalMask()) || cv.isCulled(actor.getBound()))
            {
                first = last;
                continue;
            }

            osg::Matrix matrix;
            actor.computeLocalToWorldMatrix(matrix, nullptr);
            osg::BoundingSphere localBound;
            for (unsigned int child = 0; child < actor.getNumChildren(); ++child)
                localBound.expandBy(actor.getChild(child)->getBound());
            const float scale = std::max(
                { std::abs(actor.getScale().x()), std::abs(actor.getScale().y()), std::abs(actor.getScale().z()) });
            const osg::BoundingSphered actorBound(
                osg::Vec3d(localBound.center()) * matrix, localBound.radius() * scale);
            if (isCulled(view, actorBound))
            {
                first = last;
                continue;
            }
            const osg::Matrixf world(relativeMatrix(matrix, view.mOrigin));
            const float fade = actorFadeLocked(actor);
            const auto batches = mActorBatches.find(&actor);
            if (batches != mActorBatches.end())
            {
                // Batch bounds hold the rest pose; this holds the pose.
                if (view.mShadow)
                    view.mActorBounds.emplace_back(
                        osg::Vec3f(actorBound.center() - view.mOrigin), static_cast<float>(actorBound.radius()));
                for (const auto& batch : batches->second)
                    recordActorBatch(cv, view, batch, world, &actor, fade, limb);
                if (nearFar)
                {
                    osg::BoundingBox bound;
                    bound.expandBy(osg::BoundingSphere(
                        osg::Vec3f(actorBound.center() - view.mOrigin), static_cast<float>(actorBound.radius())));
                    cv.updateCalculatedNearFar(view.mRelativeView, bound);
                }
            }
            for (std::size_t i = first; i < last; ++i)
            {
                const RigEntry& entry = mRigRegistry[i];
                if (entry.mBatched)
                    continue;
                SceneUtil::RigGeometry& rig = *entry.mRig;
                if (rig.getNodeMask() != Mask_GpuProxy || (limb != nullptr && SceneUtil::withinLimb(rig, *limb)))
                    continue;
                unsigned int captureFrame = 0;
                osg::BoundingBox local;
                if (!rig.getLatestBound(captureFrame, local))
                    continue;
                const osg::BoundingBoxd bound = worldBound(local, matrix);
                if (isCulled(view, osg::BoundingSphered(bound)))
                    continue;

                SkinUpdate skin;
                if (!getSkinPose(frame, rig, entry.mMesh, skin.mPose))
                    continue;

                DynamicInstance instance;
                instance.mKind = GpuKind::Skinned;
                instance.mProducer = GpuProducer::Actor;
                instance.mWorld = world;
                instance.mCenter = osg::Vec3f(bound.center() - view.mOrigin);
                instance.mRadius = static_cast<float>(bound.radius());
                instance.mOrder = view.mNextOrder++;
                instance.mMesh = entry.mMesh;
                instance.mGeneration = mMeshes[entry.mMesh].mGeneration;
                instance.mBucket = entry.mSurface.mBucket;
                instance.mMaterial = entry.mSurface.mMaterial;
                if (!(mBuckets[entry.mSurface.mBucket].mStateSet->getMode(GL_BLEND) & osg::StateAttribute::ON))
                    instance.mReceiver = receiverLocked(view, actor);
                fadeLocked(view, instance, &actor, fade);
                view.mDynamic.push_back(std::move(instance));
                osg::Geometry* const geometry = rig.getGpuGeometry();
                if (geometry != nullptr)
                    retainCapture(view, entry.mMesh, *geometry);
                markMaterialLocked(entry.mSurface.mMaterial, frame);
                skin.mMesh = entry.mMesh;
                skin.mGeneration = mMeshes[entry.mMesh].mGeneration;
                view.mSkins.push_back(skin);
                if (nearFar && bound.valid())
                    cv.updateCalculatedNearFar(view.mRelativeView, relativeBound(bound, view.mOrigin));
            }
            first = last;
        }
    }

    void GpuScene::recordActorBatch(osgUtil::CullVisitor& cv, ViewRecord& view,
        const std::shared_ptr<ActorBatch>& batch, const osg::Matrixf& world, const osg::Node* actor, float fade,
        const osg::Node* limb)
    {
        const unsigned int frame = cv.getFrameStamp()->getFrameNumber();
        SkinPose pose;
        if (!getBatchPose(frame, *batch, pose))
            return;
        if (limb != nullptr)
            foldLimbPose(frame, *batch, *limb, world, pose);
        for (const ActorPart& part : batch->mParts)
            markMaterialLocked(part.mMaterial, frame);
        DynamicInstance instance;
        instance.mKind = GpuKind::Skinned;
        instance.mProducer = GpuProducer::Actor;
        instance.mPose = pose;
        instance.mBatch = batch;
        instance.mWorld = world;
        instance.mCenter = osg::Vec3f(batch->mGeometry->getBound().center()) * world;
        instance.mRadius = worldRadius(batch->mGeometry->getBound().radius(), world);
        instance.mOrder = view.mNextOrder++;
        instance.mMesh = batch->mMesh;
        instance.mGeneration = mMeshes[batch->mMesh].mGeneration;
        instance.mBucket = batch->mBucket;
        if (!(mBuckets[batch->mBucket].mStateSet->getMode(GL_BLEND) & osg::StateAttribute::ON))
            instance.mReceiver = receiverLocked(view, *actor);
        fadeLocked(view, instance, actor, fade);
        view.mDynamic.push_back(std::move(instance));
    }

    bool GpuScene::skipsCarried(osgUtil::CullVisitor& cv)
    {
        const SceneUtil::SlotCaster* const slot = slotCaster(cv);
        if (slot == nullptr || slot->mLimb == nullptr)
            return false;
        const osg::NodePath& path = cv.getNodePath();
        return std::find(path.begin(), path.end(), slot->mLimb) != path.end();
    }

    float GpuScene::actorFadeLocked(const osg::Node& node) const
    {
        for (const auto& [actor, fade] : mActorFades)
            if (actor == &node)
                return fade;
        return 1.f;
    }

    std::pair<const osg::Node*, float> GpuScene::pathFadeLocked(const osg::NodePath& path) const
    {
        if (mActorFades.empty())
            return { nullptr, 1.f };
        for (auto node = path.rbegin(); node != path.rend(); ++node)
        {
            const float fade = actorFadeLocked(**node);
            if (fade < 1.f)
                return { *node, fade };
        }
        return { nullptr, 1.f };
    }

    void GpuScene::fadeLocked(ViewRecord& view, DynamicInstance& instance, const osg::Node* actor, float fade)
    {
        if (fade >= 1.f)
            return;
        instance.mFade = fade;
        // Shadow filtering smooths a dithered caster.
        if (view.mShadow)
        {
            instance.mBucket = getDitherBucketLocked(instance.mBucket);
            return;
        }
        instance.mBucket = getFadeBucketLocked(instance.mBucket);
        const auto group = std::find_if(
            mActorFades.begin(), mActorFades.end(), [&](const auto& entry) { return entry.first == actor; });
        instance.mFadeGroup = static_cast<std::uint32_t>(group - mActorFades.begin()) + 1;
        // Every part sorts at the actor's centre.
        instance.mCenter = osg::Vec3f(osg::Vec3d(actor->getBound().center()) - view.mOrigin);
        instance.mRadius = static_cast<float>(actor->getBound().radius());
    }

    std::uint32_t GpuScene::receiverLocked(ViewRecord& view, const osg::Node& actor)
    {
        if (view.mShadow)
            return 0;
        const auto found = std::find(view.mReceivers.begin(), view.mReceivers.end(), &actor);
        if (found != view.mReceivers.end())
            return static_cast<std::uint32_t>(found - view.mReceivers.begin()) + 1;
        view.mReceivers.emplace_back(&actor);
        return static_cast<std::uint32_t>(view.mReceivers.size());
    }

    /// What a world shadow face draws.
    bool GpuScene::worldCaster(const Chunk& chunk)
    {
        return chunk.mBounds.valid() && !chunk.mFixture && (chunk.mMask & (Mask_Static | Mask_Object | Mask_Terrain));
    }

    void GpuScene::noteCasterChange(const Chunk& chunk, const osg::BoundingSphered& bounds, float motion)
    {
        if (worldCaster(chunk))
            pushCasterChange(bounds, motion);
    }

    void GpuScene::pushCasterChange(const osg::BoundingSphered& bounds, float motion)
    {
        // Entries the oldest cache still holds.
        constexpr std::size_t sChanges = 256;
        if (!bounds.valid())
            return;
        ++mCasterRevision;
        mCasterChanges.push_back(CasterChange{ mCasterRevision, bounds, motion });
        while (mCasterChanges.size() > sChanges)
            mCasterChanges.pop_front();
    }

    void GpuScene::setDynamicCaster(osg::Node& node, bool caster)
    {
        // Glows and particles alone cast nothing; skip their polls.
        caster = caster && castsGeometry(node);
        std::lock_guard<std::mutex> lock(mMutex);
        const auto found = std::find_if(mDynamicCasters.begin(), mDynamicCasters.end(),
            [&](const DynamicCaster& entry) { return entry.mNode == &node; });
        if (caster == (found != mDynamicCasters.end()))
            return;
        if (caster)
        {
            DynamicCaster& entry = mDynamicCasters.emplace_back();
            entry.mNode = &node;
            entry.mBounds = parentBound(node);
            entry.mPose = poseHash(node);
            partBoxes(node, entry.mParts);
            entry.mMoved.assign(entry.mParts.size(), false);
            entry.mCasting = true;
            pushCasterChange(entry.mBounds);
            return;
        }
        // A mover may sit in its own light's bake.
        if (found->mCasting || found->mMoving)
            pushCasterChange(found->mBounds);
        mDynamicCasters.erase(found);
    }

    void GpuScene::pollDynamicCasters()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        pollDynamicCastersLocked();
    }

    void GpuScene::pollDynamicCastersLocked()
    {
        // Each frame polls a share; each one every sCasterPeriod frames.
        const std::size_t count = (mDynamicCasters.size() + sCasterPeriod - 1) / sCasterPeriod;
        for (std::size_t i = 0; i < count; ++i)
        {
            if (mCasterCursor >= mDynamicCasters.size())
                mCasterCursor = 0;
            pollDynamicCasterLocked(mDynamicCasters[mCasterCursor++]);
        }
        std::erase_if(
            mDynamicCasters, [](const DynamicCaster& entry) { return !entry.mCasting && !entry.mNode.valid(); });
    }

    void GpuScene::pollDynamicCasterLocked(DynamicCaster& entry)
    {
        osg::ref_ptr<osg::Node> node;
        if (!entry.mNode.lock(node))
        {
            if (entry.mCasting || entry.mMoving)
                pushCasterChange(entry.mBounds);
            entry.mCasting = false;
            entry.mMoving = false;
            return;
        }
        const std::size_t pose = poseHash(*node);
        if (pose != entry.mPose)
        {
            thread_local std::vector<SceneUtil::WorldPart> parts;
            partBoxes(*node, parts);
            const bool started = flagMoved(parts, entry.mParts, entry.mMoved);
            entry.mParts.swap(parts);
            // A light inside a moving part holds it still.
            entry.mHousing.clear();
            for (std::size_t i = 0; i < entry.mParts.size(); ++i)
                if (entry.mMoved[i])
                    entry.mHousing.push_back(entry.mParts[i]);
            // Its still draws change, a held light's included.
            if (entry.mCasting || started)
                pushCasterChange(entry.mBounds);
            entry.mPose = pose;
            entry.mHeld = 0;
            entry.mCasting = false;
            entry.mMoving = true;
            return;
        }
        if (!entry.mCasting && ++entry.mHeld >= sCasterHold)
        {
            entry.mBounds = parentBound(*node);
            entry.mCasting = true;
            entry.mMoving = false;
            pushCasterChange(entry.mBounds);
        }
    }

    void GpuScene::recordDynamicCasters(osgUtil::CullVisitor& cv)
    {
        if (!isEnabled())
            return;
        const osg::Camera* const camera = cv.getCurrentCamera();
        int pass = 0;
        const bool blocker
            = camera->getName() == "ShadowCamera" && camera->getUserValue("clockworkShadowPass", pass) && pass == 1;
        if (!blocker && camera->getName() != "WorldShadowCamera")
            return;
        // Blockers and plain faces take the still casters.
        const SceneUtil::FaceContent content
            = blocker ? SceneUtil::FaceContent::Static : SceneUtil::faceContent(*camera);
        const bool still = content != SceneUtil::FaceContent::Movers;
        const bool moving = content != SceneUtil::FaceContent::Static;
        const osg::Vec3f origin(camera->getInverseViewMatrix().getTrans());
        // A face sees out to its light's reach.
        double left = 0., right = 0., bottom = 0., top = 0., zNear = 0., zFar = 0.;
        if (!blocker)
            camera->getProjectionMatrixAsFrustum(left, right, bottom, top, zNear, zFar);
        const float reach = static_cast<float>(zFar);
        thread_local std::vector<osg::ref_ptr<osg::Node>> nodes;
        nodes.clear();
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const DynamicCaster& entry : mDynamicCasters)
            {
                osg::ref_ptr<osg::Node> node;
                // The face's own light draws its housing as still.
                const bool held = entry.mMoving && !blocker && SceneUtil::worldHousing(entry.mHousing, origin, reach);
                const bool wanted = (entry.mCasting || held) ? still : entry.mMoving && moving;
                if (wanted && entry.mNode.lock(node))
                    nodes.push_back(std::move(node));
            }
        }
        // Their parents hold no transform.
        for (const osg::ref_ptr<osg::Node>& node : nodes)
            node->accept(cv);
        nodes.clear();
    }

    void GpuScene::moverBounds(
        std::vector<SceneUtil::MovingCaster>& out, std::vector<SceneUtil::WorldPart>& parts) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const DynamicCaster& entry : mDynamicCasters)
        {
            osg::ref_ptr<osg::Node> node;
            if (!entry.mMoving || entry.mCasting || !entry.mNode.lock(node))
                continue;
            out.push_back({ node->getBound(), static_cast<std::uint32_t>(parts.size()),
                static_cast<std::uint32_t>(entry.mHousing.size()) });
            parts.insert(parts.end(), entry.mHousing.begin(), entry.mHousing.end());
        }
    }

    void GpuScene::casterBounds(const osg::BoundingSphere& sphere, std::vector<osg::BoundingSphere>& out) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const Resident& resident : mResidents)
        {
            if (resident.mSlot >= mChunks.size() || mChunks[resident.mSlot].mGeneration != resident.mGeneration)
                continue;
            const Chunk& chunk = mChunks[resident.mSlot];
            if (!worldCaster(chunk))
                continue;
            const osg::Vec3d away = chunk.mBounds.center() - osg::Vec3d(sphere.center());
            const double reach = chunk.mBounds.radius() + sphere.radius();
            if (away.length2() > reach * reach)
                continue;
            out.emplace_back(osg::Vec3f(chunk.mBounds.center()), static_cast<float>(chunk.mBounds.radius()));
        }
        for (const DynamicCaster& entry : mDynamicCasters)
        {
            // A light inside a moving part draws it still.
            const bool still = entry.mCasting
                || (entry.mMoving && SceneUtil::worldHousing(entry.mHousing, sphere.center(), sphere.radius()));
            const osg::Vec3d away = entry.mBounds.center() - osg::Vec3d(sphere.center());
            const double reach = entry.mBounds.radius() + sphere.radius();
            if (still && entry.mBounds.valid() && away.length2() <= reach * reach)
                out.emplace_back(osg::Vec3f(entry.mBounds.center()), static_cast<float>(entry.mBounds.radius()));
        }
    }

    unsigned int GpuScene::casterChanges(unsigned int since, std::vector<SceneUtil::CasterChange>& out) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (since == mCasterRevision)
            return mCasterRevision;
        if (since != 0 && !mCasterChanges.empty() && mCasterChanges.front().mRevision > since + 1)
        {
            // A dropped entry invalidates every face.
            out.push_back({ osg::BoundingSphere(osg::Vec3f(), std::numeric_limits<float>::max()) });
            return mCasterRevision;
        }
        for (const CasterChange& change : mCasterChanges)
            if (change.mRevision > since)
                out.push_back({ osg::BoundingSphere(
                                    osg::Vec3f(change.mBounds.center()), static_cast<float>(change.mBounds.radius())),
                    change.mMotion });
        return mCasterRevision;
    }

    void GpuScene::addResident(osg::Node& node)
    {
        auto* chunk = dynamic_cast<GpuChunkNode*>(&node);
        if (chunk == nullptr || !chunk->isOwnedBy(*this))
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        chunk->mResident = mResidents.size();
        mResidents.push_back(Resident{ chunk->getSlot(), chunk->getGeneration(), chunk->isLit() });
        mResidentNodes.push_back(chunk);
        if (chunk->getSlot() < mChunks.size())
            noteCasterChange(mChunks[chunk->getSlot()], mChunks[chunk->getSlot()].mBounds);
    }

    void GpuScene::removeResident(osg::Node& node)
    {
        auto* chunk = dynamic_cast<GpuChunkNode*>(&node);
        if (chunk == nullptr || !chunk->isOwnedBy(*this))
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        removeResidentLocked(*chunk);
    }

    void GpuScene::removeResidentLocked(GpuChunkNode& chunk)
    {
        if (chunk.mResident == GpuChunkNode::sNone)
            return;
        const std::size_t index = chunk.mResident;
        if (chunk.getSlot() < mChunks.size())
            noteCasterChange(mChunks[chunk.getSlot()], mChunks[chunk.getSlot()].mBounds);
        mResidents[index] = mResidents.back();
        mResidentNodes[index] = mResidentNodes.back();
        mResidentNodes[index]->mResident = index;
        mResidents.pop_back();
        mResidentNodes.pop_back();
        chunk.mResident = GpuChunkNode::sNone;
    }

    namespace
    {
        /// The emitter's system inverse while registered paths hold.
        bool fixedSystemInverse(osg::Node& system, osg::Matrixd& inverse)
        {
            osg::NodePath path;
            if (!SceneUtil::findParentalPath(system, nullptr, path))
                return false;
            // Shared nodes, LODs and animated transforms change the answer.
            for (const osg::Node* node : path)
                if (node->getNumParents() > 1 || dynamic_cast<const osg::LOD*>(node) != nullptr
                    || (node->asTransform() != nullptr && node->getUpdateCallback() != nullptr))
                    return false;
            inverse = osg::Matrixd::inverse(osg::computeLocalToWorld(path));
            return true;
        }
    }

    bool GpuScene::addParkedParticles(osg::Node& insert)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        removeParkedLocked(insert);
        osg::NodePath path;
        if (!isEnabled() || mLightManager == nullptr || !mLightManager->getClusteredLighting()
            || !SceneUtil::findParentalPath(insert, mLightManager, path) || path.size() < 3)
            return false;
        path.pop_back();
        // Only the parking group may hide the object.
        if (std::any_of(std::next(path.begin()), std::prev(path.end()),
                [](const osg::Node* node) { return node->getNodeMask() != ~0u; }))
            return false;
        ParkedObject object;
        object.mInsert = &insert;
        bool supported = true;
        bool drawn = false;
        // Depth first, in the order the cull traversal visits.
        bool underLod = false;
        const auto visit = [&](const auto& self, osg::Node& node, std::uint32_t up, std::uint32_t child,
                               const osg::Matrixd& parent) {
            const osg::Node::NodeMask mask = node.getNodeMask();
            if (mask == Mask_GpuProxy || mask == Mask_UpdateVisitor || !supported)
                return;
            const std::size_t first = object.mSteps.size();
            path.push_back(&node);
            ParkedStep step;
            step.mNode = &node;
            step.mParent = parent;
            step.mUp = up;
            step.mLodChild = child;
            const osg::Callback* cull = node.getCullCallback();
            if (auto* particles = dynamic_cast<SceneUtil::ParticleSystem*>(&node))
            {
                // The capture that follows parking adds the callback.
                const auto* callback = dynamic_cast<const GpuParticleCallback*>(cull);
                supported = (cull == nullptr
                                || (callback != nullptr && callback->belongsTo(*this)
                                    && callback->getPrevious() == nullptr && callback->getNestedCallback() == nullptr))
                    && particles->getDrawCallback() == nullptr;
                step.mPath = path;
                object.mSteps.push_back(std::move(step));
                drawn = true;
            }
            else if (dynamic_cast<osgParticle::ParticleProcessor*>(&node) != nullptr
                || dynamic_cast<osgParticle::ParticleSystemUpdater*>(&node) != nullptr)
            {
                supported = cull == nullptr
                    || (dynamic_cast<const GpuParticleRecorder*>(cull) != nullptr
                        && cull->getNestedCallback() == nullptr);
                step.mHolder = new osg::MatrixTransform(parent);
                step.mHolder->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
                step.mPath = path;
                std::copy_if(std::next(path.begin()), std::prev(path.end()), std::back_inserter(step.mLods),
                    [](const osg::Node* ancestor) { return dynamic_cast<const osg::LOD*>(ancestor) != nullptr; });
                if (typeid(node) == typeid(NifOsg::Emitter))
                {
                    auto& emitter = static_cast<NifOsg::Emitter&>(node);
                    if (emitter.getParticleSystem() != nullptr
                        && fixedSystemInverse(*emitter.getParticleSystem(), step.mSystemInverse))
                        step.mEmitter = &emitter;
                }
                step.mUnderLod = underLod;
                object.mSteps.push_back(std::move(step));
            }
            else
            {
                osg::Group* group = node.asGroup();
                const osg::Callback* update = node.getUpdateCallback();
                osg::Transform* transform = node.asTransform();
                const auto* lod = dynamic_cast<const osg::LOD*>(&node);
                // Lights cluster, so light lists push no state.
                supported = group != nullptr && node.asSwitch() == nullptr && node.asCamera() == nullptr
                    && (lod == nullptr
                        || (lod->getRangeMode() == osg::LOD::DISTANCE_FROM_EYE_POINT
                            && dynamic_cast<const osg::PagedLOD*>(lod) == nullptr))
                    && dynamic_cast<osg::Sequence*>(&node) == nullptr && dynamic_cast<osg::Billboard*>(&node) == nullptr
                    && dynamic_cast<osg::AutoTransform*>(&node) == nullptr
                    && (cull == nullptr
                        || (typeid(*cull) == typeid(SceneUtil::LightListCallback)
                            && cull->getNestedCallback() == nullptr))
                    && (transform == nullptr || update == nullptr
                        || (typeid(*update) == typeid(NifOsg::InverseWorldMatrix)
                            && update->getNestedCallback() == nullptr));
                if (!supported)
                    return;
                osg::Matrixd world = parent;
                if (transform != nullptr && update != nullptr)
                {
                    // The update traversal sets this inverse each frame.
                    osg::Matrixd inverse;
                    inverse.orthoNormalize(parent);
                    inverse.invert(inverse);
                    world = inverse * parent;
                }
                else if (transform != nullptr)
                    transform->computeLocalToWorldMatrix(world, nullptr);
                const auto index = static_cast<std::uint32_t>(first);
                object.mSteps.push_back(std::move(step));
                const bool outerLod = std::exchange(underLod, underLod || lod != nullptr);
                for (unsigned int i = 0; i < group->getNumChildren(); ++i)
                    self(self, *group->getChild(i), index, lod != nullptr ? i : ~0u, world);
                underLod = outerLod;
                // Branches without processors or particles drop out.
                if (object.mSteps.size() == first + 1)
                    object.mSteps.pop_back();
            }
            path.pop_back();
        };
        visit(visit, insert, ~0u, ~0u, osg::computeLocalToWorld(path));
        if (!supported || !drawn)
            return false;
        for (const ParkedStep& step : object.mSteps)
            if (step.mHolder == nullptr && !step.mPath.empty())
                if (const auto found = mParticleSystems.find(static_cast<SceneUtil::ParticleSystem*>(step.mNode.get()));
                    found != mParticleSystems.end())
                    found->second.mParked = true;
        mParkedObjects.push_back(std::move(object));
        return true;
    }

    void GpuScene::removeParkedParticles(const osg::Node& insert)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        removeParkedLocked(insert);
    }

    void GpuScene::removeParkedLocked(const osg::Node& insert)
    {
        const auto found = std::find_if(mParkedObjects.begin(), mParkedObjects.end(),
            [&](const ParkedObject& object) { return object.mInsert == &insert; });
        if (found == mParkedObjects.end())
            return;
        for (const ParkedStep& step : found->mSteps)
            if (step.mHolder == nullptr && !step.mPath.empty())
                if (const auto entry = mParticleSystems.find(static_cast<SceneUtil::ParticleSystem*>(step.mNode.get()));
                    entry != mParticleSystems.end())
                    entry->second.mParked = false;
        *found = std::move(mParkedObjects.back());
        mParkedObjects.pop_back();
    }

    namespace
    {
        /// The cull traversal's sphere test, in view space.
        bool culledStep(const osg::Node& node, const osg::Matrixd& parent, const osg::Vec3d& origin,
            std::span<const osg::Vec4f> planes, const osg::Vec4f& pixelSize, float smallFeature)
        {
            if (!node.isCullingActive())
                return false;
            const osg::BoundingSphere& bound = node.getBound();
            const osg::Vec3d center = osg::Vec3d(bound.center()) * parent - origin;
            const double radius = worldRadius(bound.radius(), parent);
            for (const osg::Vec4f& plane : planes)
                if (center.x() * plane.x() + center.y() * plane.y() + center.z() * plane.z() + plane.w() < -radius)
                    return true;
            const double pixels
                = center.x() * pixelSize.x() + center.y() * pixelSize.y() + center.z() * pixelSize.z() + pixelSize.w();
            return pixels * smallFeature > radius;
        }

        /// The cull traversal's box test for CPU particles.
        bool culledBox(const osg::BoundingBox& box, const osg::Matrixd& world, const osg::Vec3d& origin,
            std::span<const osg::Vec4f> planes)
        {
            for (const osg::Vec4f& plane : planes)
            {
                bool outside = true;
                for (unsigned int corner = 0; corner < 8 && outside; ++corner)
                {
                    const osg::Vec3d point = osg::Vec3d(box.corner(corner)) * world - origin;
                    outside = point.x() * plane.x() + point.y() * plane.y() + point.z() * plane.z() + plane.w() < 0.0;
                }
                if (outside)
                    return true;
            }
            return false;
        }
    }

    namespace
    {
        /// The LOD child the cull traversal visits.
        bool lodVisits(
            const osg::LOD& lod, unsigned int child, const osg::Matrixd& world, const osg::Vec3d& eye, float scale)
        {
            if (child >= lod.getNumRanges())
                return false;
            const osg::Vec3f local(eye * osg::Matrixd::inverse(world));
            const float distance = (lod.getCenter() - local).length() * scale;
            return lod.getMinRange(child) <= distance && distance < lod.getMaxRange(child);
        }
    }

    void GpuScene::recordParked(
        osgUtil::CullVisitor& cv, const ViewRecord& view, const osg::Matrixd& modelView, bool nearFar)
    {
        thread_local std::vector<std::uint8_t> visible;
        // Processors read only LOD nodes and the holder from paths.
        const osg::NodePath& base = cv.getNodePath();
        const bool direct = (typeid(cv) == typeid(osgUtil::CullVisitor) || typeid(cv) == typeid(GpuCullVisitor))
            && std::none_of(base.begin(), base.end(),
                [](const osg::Node* node) { return dynamic_cast<const osg::LOD*>(node) != nullptr; });
        for (const ParkedObject& object : mParkedObjects)
        {
            visible.assign(object.mSteps.size(), 0);
            for (std::size_t i = 0; i < object.mSteps.size(); ++i)
            {
                const ParkedStep& step = object.mSteps[i];
                if ((step.mUp != ~0u && visible[step.mUp] == 0) || !cv.validNodeMask(*step.mNode)
                    || (step.mLodChild != ~0u
                        && !lodVisits(static_cast<const osg::LOD&>(*object.mSteps[step.mUp].mNode), step.mLodChild,
                            step.mParent, osg::Vec3d(view.mViewPoint) + view.mOrigin, view.mLodScale))
                    || culledStep(*step.mNode, step.mParent, view.mOrigin, view.mPlanes, view.mPixelSizeVector,
                        view.mSmallFeaturePixelSize))
                    continue;
                visible[i] = 1;
                if (step.mHolder != nullptr)
                    runParkedProcessor(cv, step, modelView, direct);
                else if (!step.mPath.empty())
                    recordParkedDraw(cv, view, step, modelView, nearFar);
            }
        }
    }

    void GpuScene::runParkedProcessor(
        osgUtil::CullVisitor& cv, const ParkedStep& step, const osg::Matrixd& modelView, bool direct)
    {
        osg::Node& node = *step.mNode;
        osg::Callback* const callback = node.getCullCallback();
        auto* const recorder = callback != nullptr && typeid(*callback) == typeid(GpuParticleRecorder)
            ? static_cast<GpuParticleRecorder*>(callback->asNodeCallback())
            : nullptr;
        // Matches CullVisitor::apply for a stateless unculled node.
        direct = direct && node.getStateSet() == nullptr && !node.getCullingActive() && node.getNodeMask() != Mask_Debug
            && (callback == nullptr || (recorder != nullptr && recorder->getNestedCallback() == nullptr));
        // Ancestors keep LOD checks; the holder sets the matrix.
        const std::size_t ancestors = direct ? step.mLods.size() : step.mPath.size() - 2;
        for (std::size_t i = 0; i < ancestors; ++i)
            cv.pushOntoNodePath(direct ? step.mLods[i] : step.mPath[i + 1]);
        cv.pushOntoNodePath(step.mHolder.get());
        // LOD freezes read the eye in the processor's frame.
        if (step.mUnderLod)
            cv.pushModelViewMatrix(new osg::RefMatrix(step.mParent * modelView), osg::Transform::RELATIVE_RF);
        if (direct)
        {
            cv.pushOntoNodePath(&node);
            cv.getCurrentCullingSet().resetCullingMask();
            if (recorder != nullptr)
            {
                const osg::NodePath& path = cv.getNodePath();
                recorder->note(
                    &node, cv,
                    [&](const osg::Node* anchor) {
                        return std::find(path.begin(), path.end(), anchor) != path.end()
                            || std::find(step.mPath.begin() + 1, step.mPath.end() - 1, anchor) != step.mPath.end() - 1;
                    },
                    [&] { return step.mHolder->getMatrix(); });
            }
            struct SystemHint
            {
                NifOsg::Emitter* mEmitter;
                ~SystemHint()
                {
                    if (mEmitter != nullptr)
                        mEmitter->setSystemInverse(nullptr);
                }
            } hint{ step.mEmitter };
            if (hint.mEmitter != nullptr)
                hint.mEmitter->setSystemInverse(&step.mSystemInverse);
            cv.traverse(node);
            cv.popFromNodePath();
        }
        else
            node.accept(cv);
        if (step.mUnderLod)
            cv.popModelViewMatrix();
        for (std::size_t i = 0; i <= ancestors; ++i)
            cv.popFromNodePath();
    }

    void GpuScene::recordParkedDraw(osgUtil::CullVisitor& cv, const ViewRecord& view, const ParkedStep& step,
        const osg::Matrixd& modelView, bool nearFar)
    {
        auto& particles = static_cast<SceneUtil::ParticleSystem&>(*step.mNode);
        const auto* callback = dynamic_cast<const GpuParticleCallback*>(particles.getCullCallback());
        if (callback == nullptr || !callback->belongsTo(*this) || !callback->serves(0) || !particles.supportsGpu())
            return;
        if (particles.getSimulation() == nullptr && particles.isCullingActive() && particles.getBoundingBox().valid()
            && culledBox(particles.getBoundingBox(), step.mParent, view.mOrigin, view.mPlanes))
            return;
        osg::Geometry& geometry = callback->source(cv.getFrameStamp()->getFrameNumber());
        const bool liveMaterial = callback->hasLiveMaterial(step.mPath);
        thread_local std::vector<const osg::StateSet*> statePath;
        statePath.clear();
        for (auto node = std::next(step.mPath.begin()); node != step.mPath.end(); ++node)
            if (const osg::StateSet* state = (*node)->getStateSet())
                statePath.push_back(state);
        const osg::Matrixd drawModelView = step.mParent * modelView;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!recordLocked(cv, geometry, true, *callback, false, nullptr, &particles, step.mPath, statePath,
                    step.mParent, drawModelView, liveMaterial))
                return;
        }
        if (nearFar && particles.getBoundingBox().valid())
        {
            // The billboard form picks the corners a pushed matrix would.
            if (cv.getComputeNearFarMode() == osg::CullSettings::COMPUTE_NEAR_FAR_USING_BOUNDING_VOLUMES)
                cv.updateCalculatedNearFar(drawModelView, particles, true);
            else
            {
                cv.pushModelViewMatrix(new osg::RefMatrix(drawModelView), osg::Transform::RELATIVE_RF);
                cv.updateCalculatedNearFar(drawModelView, particles);
                cv.popModelViewMatrix();
            }
        }
    }

    bool GpuScene::recordRig(
        osgUtil::CullVisitor& cv, SceneUtil::RigGeometry& rig, const GpuCaptureCallback& callback, bool billboard)
    {
        if (!mSkinSupported.load(std::memory_order_relaxed))
            return false;
        osg::Geometry* geometry = rig.getGpuGeometry();
        if (geometry == nullptr)
            return false;
        return record(cv, *geometry, false, callback, billboard, &rig);
    }

    bool GpuScene::record(osgUtil::CullVisitor& cv, osg::Geometry& geometry, bool updateMesh,
        const GpuCaptureCallback& callback, bool billboard, SceneUtil::RigGeometry* rig,
        SceneUtil::ParticleSystem* particles)
    {
        const bool liveMaterial = callback.hasLiveMaterial(cv.getNodePath());
        std::lock_guard<std::mutex> lock(mMutex);
        const auto dispatching = mDispatchingViews.find({ cv.getCurrentCamera(), &cv });
        if (dispatching == mDispatchingViews.end() || !callback.serves(dispatching->second.mRoot))
            return false;
        const SceneUtil::LightManager* lights = rootLightsLocked(dispatching->second.mRoot);
        const osg::StateSet* base = dispatching->second.mBaseState.get();
        const osg::StateSet* sceneState = lights != nullptr ? lights->getStateSet() : nullptr;
        thread_local std::vector<const osg::StateSet*> statePath;
        statePath.clear();
        for (osgUtil::StateGraph* graph = cv.getCurrentStateGraph();
             graph != nullptr && graph->getStateSet() != base && graph->getStateSet() != sceneState;
             graph = graph->_parent)
            if (const osg::StateSet* stateSet = graph->getStateSet())
                statePath.push_back(stateSet);
        std::reverse(statePath.begin(), statePath.end());
        if (particles != nullptr && particles->getStateSet() != nullptr)
            statePath.push_back(particles->getStateSet());
        const osg::RefMatrix* viewMatrix = cv.getCurrentRenderStage()->getInitialViewMatrix();
        osg::Matrixd world(*cv.getModelViewMatrix());
        if (viewMatrix != nullptr)
            world *= osg::Matrixd::inverse(*viewMatrix);
        return recordLocked(cv, geometry, updateMesh, callback, billboard, rig, particles, cv.getNodePath(), statePath,
            world, *cv.getModelViewMatrix(), liveMaterial);
    }

    bool GpuScene::recordLocked(osgUtil::CullVisitor& cv, osg::Geometry& geometry, bool updateMesh,
        const GpuCaptureCallback& callback, bool billboard, SceneUtil::RigGeometry* rig,
        SceneUtil::ParticleSystem* particles, const osg::NodePath& path, std::vector<const osg::StateSet*>& statePath,
        const osg::Matrixd& world, const osg::Matrixd& modelView, bool liveMaterial)
    {
        const unsigned int frame = cv.getFrameStamp()->getFrameNumber();
        if (particles != nullptr)
            setParticleDepth(geometry, statePath);
        if (geometry.getStateSet() != nullptr)
            statePath.push_back(geometry.getStateSet());
        DynamicInstance instance;
        if (updateMesh)
            instance.mGeometry = &geometry;
        instance.mProducer = callback.mProducer;
        // Shared geometry keeps its first producer; effects are not parts.
        if (callback.mProducer != GpuProducer::Actor && callback.mProducer != GpuProducer::Effect && underActor(path))
            instance.mProducer = GpuProducer::Actor;
        instance.mEffect = underEffect(path);
        if (updateMesh)
            instance.mKind = GpuKind::Mesh;
        else if (rig != nullptr)
            instance.mKind = GpuKind::Skinned;

        const auto [mesh, surface] = callback.resolveLocked(geometry, statePath, frame, liveMaterial, rig);
        if (mesh == sInvalid || surface.mBucket == sInvalid)
            return false;
        SkinUpdate skin;
        if (rig != nullptr && !getSkinPose(frame, *rig, mesh, skin.mPose))
            return false;
        instance.mMesh = mesh;
        instance.mGeneration = mMeshes[mesh].mGeneration;
        instance.mBucket = surface.mBucket;
        instance.mMaterial = surface.mMaterial;
        markMaterialLocked(surface.mMaterial, frame);
        ViewRecord& view = cullRecord(cv, frame);
        if (!view.mShadow && instance.mProducer == GpuProducer::Actor && !instance.mEffect && particles == nullptr)
            if (const osg::Node* actor = receiverActor(path, geometry))
                instance.mReceiver = receiverLocked(view, *actor);
        instance.mWorld = relativeMatrix(world, view.mOrigin);
        if (particles != nullptr)
            instance.mCenter = osg::Vec3f(osg::Vec3d(particles->getBoundingBox().center()) * world - view.mOrigin);
        else if (billboard)
            instance.mCenter = osg::Vec3f(world.getTrans() - view.mOrigin);
        else
            instance.mCenter = boundCenter(geometry, world, view.mOrigin);
        instance.mRadius = worldRadius(
            particles != nullptr ? particles->getBoundingBox().radius() : geometry.getBound().radius(), world);
        // Parts off the batch path share the actor's fade.
        if (instance.mProducer == GpuProducer::Actor || instance.mProducer == GpuProducer::Animation)
        {
            const auto [actor, fade] = pathFadeLocked(path);
            fadeLocked(view, instance, actor, fade);
        }
        instance.mOrder = view.mNextOrder++;
        if (particles != nullptr)
        {
            const auto found = mParticleSystems.find(particles);
            if (found != mParticleSystems.end())
            {
                ParticleEntry& entry = found->second;
                if (entry.mAnimation != nullptr)
                {
                    const auto state = std::find(
                        statePath.begin(), std::prev(statePath.end()), entry.mStates[entry.mAnimationState].get());
                    if (state == std::prev(statePath.end()))
                    {
                        entry.mAnimation = nullptr;
                        entry.mAnimationSource = nullptr;
                    }
                    else
                        entry.mAnimationState = static_cast<std::size_t>(state - statePath.begin());
                }
                if (!std::equal(entry.mStates.begin(), entry.mStates.end(), statePath.begin(),
                        std::prev(statePath.end()),
                        [](const osg::ref_ptr<const osg::StateSet>& kept, const osg::StateSet* state) {
                            return kept.get() == state;
                        }))
                    entry.mStates.assign(statePath.begin(), std::prev(statePath.end()));
                if (entry.mStorage == nullptr && !entry.mOutputDenied)
                {
                    const char* fallback = nullptr;
                    entry.mStorage = reserveParticles(*particles, &fallback);
                    entry.mFeedback = {};
                    noteWeatherPath(entry, fallback);
                }
                entry.mDraw = instance;
                entry.mDrawFrame = frame;
                entry.mWorld = world;
                if (!entry.mLit.has_value())
                    entry.mLit = SceneUtil::carriesLight(path);
            }
        }
        // The byte test keeps cold objects cheap.
        if (mVk != nullptr && cv.getCurrentCamera() == mPrepassCamera && surface.mMaterial < mMaterialGlow.size()
            && mMaterialGlow[surface.mMaterial] != 0)
            addHeatLocked(view, instance, geometry, world, particles);
        view.mDynamic.push_back(std::move(instance));
        if (particles != nullptr)
            retainParticle(view, mesh, geometry, *particles, osg::Matrixf(modelView));
        else
            retainCapture(view, mesh, geometry);
        if (rig != nullptr)
        {
            skin.mMesh = mesh;
            skin.mGeneration = mMeshes[mesh].mGeneration;
            view.mSkins.push_back(skin);
        }
        return true;
    }

    GpuScene::CaptureBatch& GpuScene::captureBatch(ViewRecord& view)
    {
        if (view.mCapture == nullptr)
        {
            view.mCapture = std::make_shared<CaptureBatch>();
            mCaptureBatches.push_back(view.mCapture);
        }
        return *view.mCapture;
    }

    void GpuScene::addChunk(ViewRecord& view, Id slot, Id generation, unsigned int frame)
    {
        ViewRecord::ChunkRef reference;
        reference.mOrder = view.mNextOrder++;
        reference.mSlot = slot;
        reference.mGeneration = generation;
        if (slot < mChunks.size() && mChunks[slot].mGeneration == generation)
        {
            Chunk& chunk = mChunks[slot];
            reference.mOffset = osg::Vec3f(chunk.mAnchor - view.mOrigin);
            reference.mRadius = static_cast<float>(chunk.mBounds.radius());
            reference.mOrderedCount = static_cast<std::uint32_t>(chunk.mOrdered.size());
            view.mOrdered.insert(view.mOrdered.end(), chunk.mOrdered.begin(), chunk.mOrdered.end());
            CaptureBatch& batch = captureBatch(view);
            if (batch.mChunks.capacity() < view.mChunks.capacity())
                batch.mChunks.reserve(view.mChunks.capacity());
            batch.mChunks.push_back({ slot, generation });
            ++chunk.mCaptures;
            for (const Id material : chunk.mMaterials)
                markMaterialLocked(material, frame);
        }
        view.mChunks.push_back(reference);
    }

    void GpuScene::retainCapture(ViewRecord& view, Id mesh, const osg::Geometry& geometry)
    {
        CaptureBatch& batch = captureBatch(view);
        if (view.mCapture->mEntries.capacity() < view.mDynamic.capacity())
            batch.mEntries.reserve(view.mDynamic.capacity());
        batch.mEntries.push_back({ mesh, &geometry });
        ++mMeshes[mesh].mUsers;
    }

    void GpuScene::retainParticle(ViewRecord& view, Id mesh, osg::Geometry& geometry,
        SceneUtil::ParticleSystem& particles, const osg::Matrixf& modelView)
    {
        retainCapture(view, mesh, geometry);
        if (view.mParticles == nullptr)
            view.mParticles = std::make_unique<std::vector<ParticleCapture>>();
        const auto found = mParticleSystems.find(&particles);
        view.mParticles->push_back(
            { &particles, &geometry, modelView, found != mParticleSystems.end() ? found->second.mStorage : nullptr });
    }

    GpuState::Particles GpuScene::countParticlesLocked(const ViewRecord& view) const
    {
        GpuState::Particles counted;
        if (view.mParticles == nullptr)
            return counted;
        for (const ParticleCapture& capture : *view.mParticles)
        {
            ++counted.mDrawn;
            const auto found = mParticleSystems.find(static_cast<SceneUtil::ParticleSystem*>(capture.mSystem.get()));
            if (found == mParticleSystems.end())
                continue;
            counted.mWeather += found->second.mWeather ? 1 : 0;
            counted.mTails += found->second.mTail != nullptr ? 1 : 0;
        }
        return counted;
    }

    GpuScene::SealedFrame::~SealedFrame()
    {
        if (mPool == nullptr || mVertices.capacity() == 0)
            return;
        const std::lock_guard<std::mutex> lock(mPool->mMutex);
        // Frames in flight bound the pool.
        constexpr std::size_t kept = 4;
        if (mPool->mFree.size() < kept)
            mPool->mFree.push_back({ std::move(mVertices), std::move(mIndices), std::move(mPacks) });
    }

    void GpuScene::sealFrame(unsigned int frame)
    {
        CLOCKWORK_SCOPE("clockwork.seal");
        thread_local std::vector<osg::ref_ptr<const osg::Geometry>> sources;
        thread_local std::vector<ParticleCapture> particles;
        struct ReleaseCaptures
        {
            std::vector<osg::ref_ptr<const osg::Geometry>>& mSources;
            std::vector<ParticleCapture>& mParticles;
            ~ReleaseCaptures()
            {
                mSources.clear();
                mParticles.clear();
            }
        } release{ sources, particles };
        bool hasViews = false;
        std::uint32_t instanceExtent = 0;
        std::size_t particleLimit = 0;
        std::vector<std::pair<const osg::Geometry*, osg::BoundingBox>> restoredBounds;
        auto sealed = std::make_shared<SealedFrame>();
        {
            std::lock_guard<std::mutex> lock(mMutex);
            // A camera unseen for a while may be freed.
            constexpr unsigned int cameraGrace = 8;
            std::erase_if(
                mDispatchingViews, [&](const auto& entry) { return frame > entry.second.mFrame + cameraGrace; });
            // The cull callback fills after the traverse.
            for (auto& [key, view] : mViews)
            {
                // A root's view lights from its own manager.
                SceneUtil::LightManager* const lights = key.first == frame ? rootLightsLocked(view.mRoot) : nullptr;
                SceneUtil::LightManager::ClusterView cluster = lights == nullptr
                    ? SceneUtil::LightManager::ClusterView{}
                    : lights->clusterView(key.second, frame);
                if (cluster.mLights == nullptr)
                    continue;
                view.mCluster.mLights = *cluster.mLights;
                view.mCluster.mMasks = std::move(cluster.mMasks);
                view.mCluster.mLightIds = std::move(cluster.mIds);
                view.mCluster.mMaskReason = cluster.mMaskReason;
                view.mCluster.mMaskFrame = frame;
                view.mCluster.mProjection = cluster.mProjection;
                view.mCluster.mViewInverse = cluster.mViewInverse;
                view.mCluster.mFar = cluster.mClusterFar;
                // The cap starts where clusters end without distant lights.
                const float fadeEnd = lights->getPointLightFadeEnd();
                view.mCluster.mCapDepth = fadeEnd != 0.f ? fadeEnd : Constants::CellSizeInUnits;
                view.mCluster.mGrid = cluster.mGridSize;
                view.mCluster.mWorkGroup = static_cast<std::uint32_t>(cluster.mWorkGroupSize);
                view.mCluster.mPerCluster = static_cast<std::uint32_t>(cluster.mMaxLightsPerCluster);
            }
            // Cull can request textures after the update budget check.
            if (mTextures->mBudgetBytes != 0 && mTextures->mProxyBytes > mTextures->budget())
                mTextures->manage(*this, frame);
            if (!mPendingInstances.empty() || !mPendingMaterials.empty() || !mPendingRetired.empty())
                mFrameUpdates.push_back(FrameUpdates{
                    frame, std::move(mPendingInstances), std::move(mPendingMaterials), std::move(mPendingRetired) });
            instanceExtent = mInstances.mExtent;
            particleLimit = mParticleBufferLimit;
            if (const std::size_t budget = mTextures->mBudgetBytes / 8; budget != 0)
                particleLimit = particleLimit == 0 ? budget : std::min(particleLimit, budget);
            for (auto& [system, entry] : mParticleSystems)
            {
                if (entry.mStorage != nullptr)
                    sealed->mSimulation.push_back({ entry.mStorage, system->sealSimulation(), system });
                if (entry.mTail == nullptr || entry.mDraw.mGeometry == nullptr)
                    continue;
                for (auto& [key, view] : mViews)
                {
                    if (key.first != frame || view.mRoot != entry.mRoot || view.mShadow || view.mWorldFace)
                        continue;
                    auto* callback = dynamic_cast<GpuParticleCallback*>(system->getCullCallback());
                    if (callback == nullptr)
                        continue;
                    osg::Geometry& geometry = callback->source(frame);
                    DynamicInstance instance = entry.mDraw;
                    instance.mGeometry = &geometry;
                    instance.mWorld = relativeMatrix(entry.mWorld, view.mOrigin);
                    instance.mCenter
                        = osg::Vec3f(osg::Vec3d(system->getBoundingBox().center()) * entry.mWorld - view.mOrigin);
                    instance.mRadius = worldRadius(system->getBoundingBox().radius(), entry.mWorld);
                    instance.mOrder = view.mNextOrder++;
                    view.mDynamic.push_back(instance);
                    retainParticle(
                        view, instance.mMesh, geometry, *system, osg::Matrixf(instance.mWorld * view.mRelativeView));
                }
            }
            for (auto& [key, view] : mViews)
            {
                if (key.first != frame)
                    continue;
                hasViews = true;
                for (const DynamicInstance& instance : view.mDynamic)
                    if (instance.mKind == GpuKind::Mesh && instance.mGeometry != nullptr)
                        sources.push_back(instance.mGeometry);
                if (key.second == mPrepassCamera)
                    mMainParticles = countParticlesLocked(view);
                if (view.mParticles != nullptr)
                    particles.insert(particles.end(), view.mParticles->begin(), view.mParticles->end());
                view.mParticles.reset();
            }
        }
        if (!hasViews)
            return;
        std::sort(sources.begin(), sources.end(), [](const auto& left, const auto& right) {
            return std::less<const osg::Geometry*>{}(left.get(), right.get());
        });
        sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
        const bool compact = mParticleSupported.load(std::memory_order_relaxed);
        if (compact)
            std::sort(
                particles.begin(), particles.end(), [](const ParticleCapture& left, const ParticleCapture& right) {
                    return std::less<const osg::Geometry*>{}(left.mGeometry.get(), right.mGeometry.get());
                });
        else
            for (const ParticleCapture& particle : particles)
            {
                static_cast<SceneUtil::ParticleSystem*>(particle.mSystem.get())
                    ->buildGeometry(*particle.mGeometry, particle.mModelView, frame);
                // Every captured geometry comes from GpuParticleCallback::source.
                static_cast<GpuParticleSource&>(*particle.mGeometry).mBuilt = true;
            }

        sealed->mInstanceExtent = instanceExtent;
        sealed->mPool = mSealedBuffers;
        thread_local std::vector<SealedPack> held;
        held.clear();
        {
            const std::lock_guard<std::mutex> lock(mSealedBuffers->mMutex);
            if (!mSealedBuffers->mFree.empty())
            {
                SealedBuffers::Free& free = mSealedBuffers->mFree.back();
                sealed->mVertices = std::move(free.mVertices);
                sealed->mIndices = std::move(free.mIndices);
                held.swap(free.mPacks);
                mSealedBuffers->mFree.pop_back();
            }
        }
        // Held bytes stay valid while each pack matches in order.
        bool aligned = true;
        std::size_t vertexEnd = 0;
        std::size_t indexEnd = 0;
        const auto place = [&](const SealedPack& entry, const std::vector<std::uint8_t>& packedVertices,
                               const std::vector<std::uint32_t>& packedIndices) {
            const std::size_t at = sealed->mPacks.size();
            const bool slot = aligned && entry.mPack != nullptr && at < held.size() && held[at].mPack == entry.mPack
                && held[at].mVertexBytes == entry.mVertexBytes && held[at].mIndexCount == entry.mIndexCount;
            if (slot && held[at].mVersion != entry.mVersion)
            {
                std::copy(packedVertices.begin(), packedVertices.end(),
                    sealed->mVertices.begin() + static_cast<std::ptrdiff_t>(vertexEnd));
                std::copy(packedIndices.begin(), packedIndices.end(),
                    sealed->mIndices.begin() + static_cast<std::ptrdiff_t>(indexEnd));
            }
            else if (!slot)
            {
                if (aligned)
                {
                    aligned = false;
                    sealed->mVertices.resize(vertexEnd);
                    sealed->mIndices.resize(indexEnd);
                }
                sealed->mVertices.insert(sealed->mVertices.end(), packedVertices.begin(), packedVertices.end());
                sealed->mIndices.insert(sealed->mIndices.end(), packedIndices.begin(), packedIndices.end());
            }
            vertexEnd += entry.mVertexBytes;
            indexEnd += entry.mIndexCount;
            sealed->mPacks.push_back(entry);
        };
        sealed->mPacks.reserve(sources.size());
        thread_local std::vector<std::uint8_t> vertices;
        thread_local std::vector<std::uint32_t> indices;
        thread_local std::vector<std::pair<const osg::Geometry*, Id>> lookup;
        lookup.clear();
        lookup.reserve(sources.size());
        auto particle = particles.begin();
        for (const osg::ref_ptr<const osg::Geometry>& source : sources)
        {
            if (compact && particle != particles.end() && particle->mGeometry.get() == source.get())
            {
                lookup.emplace_back(source.get(), sInvalid);
                ++particle;
                continue;
            }
            vertices.clear();
            indices.clear();
            Id snapshot = sInvalid;
            SceneUtil::GeometryFacets* facets = nullptr;
            SceneUtil::PackedGeometry* pack = nullptr;
            if (const auto* callback = dynamic_cast<const GpuCaptureCallback*>(source->getCullCallback()))
            {
                if (callback->mFacets == nullptr)
                    callback->mFacets = std::make_unique<SceneUtil::GeometryFacets>();
                facets = callback->mFacets.get();
                pack = &callback->packFor(*source);
            }
            const bool packed
                = pack != nullptr ? pack->pack(*source, facets) : packGeometry(*source, vertices, indices, facets);
            const std::vector<std::uint8_t>& packedVertices = pack != nullptr ? pack->getVertices() : vertices;
            const std::vector<std::uint32_t>& packedIndices = pack != nullptr ? pack->getIndices() : indices;
            if (packed)
            {
                const std::size_t firstVertex = vertexEnd / sizeof(GpuVertex);
                const std::size_t vertexCount = packedVertices.size() / sizeof(GpuVertex);
                const std::size_t firstIndex = indexEnd;
                constexpr std::size_t vertexLimit = std::numeric_limits<std::int32_t>::max();
                constexpr std::size_t indexLimit = std::numeric_limits<std::uint32_t>::max();
                const std::size_t indexBound = pack != nullptr
                    ? pack->getIndexEnd()
                    : *std::max_element(packedIndices.begin(), packedIndices.end()) + std::size_t{ 1 };
                const bool fits = firstVertex <= vertexLimit && vertexCount <= vertexLimit - firstVertex
                    && firstIndex <= indexLimit && packedIndices.size() <= indexLimit - firstIndex
                    && sealed->mRanges.size() < sInvalid && indexBound <= vertexCount;
                if (fits)
                {
                    snapshot = static_cast<Id>(sealed->mRanges.size());
                    sealed->mRanges.push_back(
                        SnapshotRange{ static_cast<std::uint32_t>(firstVertex), static_cast<std::uint32_t>(vertexCount),
                            static_cast<std::uint32_t>(firstIndex), static_cast<std::uint32_t>(packedIndices.size()) });
                    place(SealedPack{ pack, pack != nullptr ? pack->getVersion() : 0, packedVertices.size(),
                              packedIndices.size() },
                        packedVertices, packedIndices);
                }
            }
            lookup.emplace_back(source.get(), snapshot);
        }
        if (aligned)
        {
            sealed->mVertices.resize(vertexEnd);
            sealed->mIndices.resize(indexEnd);
        }

        if (compact)
        {
            const std::size_t vertexBase = sealed->mVertices.size() / sizeof(GpuVertex);
            const std::size_t indexBase = sealed->mIndices.size();
            const std::size_t rangeBase = sealed->mRanges.size();
            const auto buildParticles = [&] {
                sealed->mParticles.clear();
                sealed->mParticleViews.clear();
                sealed->mParticleCount = 0;
                sealed->mRanges.resize(rangeBase);
                std::stable_partition(particles.begin(), particles.end(),
                    [](const ParticleCapture& capture) { return capture.mStorage == nullptr; });
                for (const ParticleCapture& capture : particles)
                {
                    auto& system = *static_cast<SceneUtil::ParticleSystem*>(capture.mSystem.get());
                    const auto found = std::lower_bound(lookup.begin(), lookup.end(), capture.mGeometry.get(),
                        [](const auto& entry, const osg::Geometry* source) {
                            return std::less<const osg::Geometry*>{}(entry.first, source);
                        });
                    found->second = sInvalid;
                    const std::size_t first = sealed->mParticleCount;
                    std::size_t count = 0;
                    if (const auto simulation = system.getSimulation())
                    {
                        assert(capture.mStorage != nullptr);
                        SceneUtil::ParticleView view = system.particleView(capture.mModelView, frame);
                        count = (simulation->getCapacity() + view.mDetail - 1) / view.mDetail;
                        sealed->mParticleViews.push_back({ capture.mStorage, view, static_cast<std::uint32_t>(first) });
                    }
                    else
                    {
                        system.appendQuads(sealed->mParticles, capture.mModelView, frame);
                        count = sealed->mParticles.size() - first;
                    }
                    if (count == 0)
                        continue;
                    const bool fits = first + count <= (std::numeric_limits<std::int32_t>::max() - vertexBase) / 4
                        && first + count <= (std::numeric_limits<std::uint32_t>::max() - indexBase) / 6
                        && sealed->mRanges.size() < sInvalid;
                    if (!fits)
                    {
                        if (capture.mStorage != nullptr)
                            sealed->mParticleViews.pop_back();
                        else
                            sealed->mParticles.resize(first);
                        continue;
                    }
                    sealed->mParticleCount += static_cast<std::uint32_t>(count);
                    found->second = static_cast<Id>(sealed->mRanges.size());
                    // Particle indices address the shared vertex buffer.
                    sealed->mRanges.push_back(SnapshotRange{ 0, static_cast<std::uint32_t>(count * 4),
                        static_cast<std::uint32_t>(indexBase + first * 6), static_cast<std::uint32_t>(count * 6) });
                }
            };
            buildParticles();
            // Budgets count vertices at the budget size.
            const std::size_t snapshotBytes
                = sealed->mVertices.size() / sizeof(GpuVertex) * SceneUtil::sBudgetVertexBytes;
            const auto outputFits = [&] {
                return particleLimit == 0
                    || (snapshotBytes <= particleLimit
                        && sealed->mParticleCount
                            <= (particleLimit - snapshotBytes) / (4 * SceneUtil::sBudgetVertexBytes)
                        && sealed->mIndices.size() <= particleLimit / sizeof(std::uint32_t)
                        && sealed->mParticleCount
                            <= (particleLimit / sizeof(std::uint32_t) - sealed->mIndices.size()) / 6);
            };
            if (!outputFits() && !sealed->mParticleViews.empty())
            {
                struct ReaderRestore
                {
                    GpuScene& mScene;
                    bool mReopen = false;
                    ~ReaderRestore()
                    {
                        if (!mReopen)
                            return;
                        std::lock_guard<std::mutex> lock(mScene.mParticleLife->mMutex);
                        if (!mScene.mDisconnected && mScene.isEnabled())
                            mScene.mParticleLife->mScene = &mScene;
                    }
                } reader{ *this };
                {
                    std::lock_guard<std::mutex> lock(mParticleLife->mMutex);
                    reader.mReopen = mParticleLife->mScene == this;
                }
                closeParticleReader();
                while (!outputFits() && !sealed->mParticleViews.empty())
                {
                    std::shared_ptr<ParticleStorage> selected;
                    std::size_t largest = 0;
                    for (const ParticleRender& candidate : sealed->mParticleViews)
                    {
                        std::size_t count = 0;
                        for (std::size_t i = 0; i < sealed->mParticleViews.size(); ++i)
                        {
                            const ParticleRender& render = sealed->mParticleViews[i];
                            if (render.mStorage != candidate.mStorage)
                                continue;
                            const std::size_t end = i + 1 == sealed->mParticleViews.size()
                                ? sealed->mParticleCount
                                : sealed->mParticleViews[i + 1].mFirst;
                            count += end - render.mFirst;
                        }
                        if (count > largest)
                        {
                            largest = count;
                            selected = candidate.mStorage;
                        }
                    }
                    const auto captured = std::find_if(particles.begin(), particles.end(),
                        [&](const ParticleCapture& capture) { return capture.mStorage == selected; });
                    assert(captured != particles.end());
                    auto& system = *static_cast<SceneUtil::ParticleSystem*>(captured->mSystem.get());
                    restoreParticles(selected);
                    assert(system.getSimulation() == nullptr);
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        ParticleEntry& entry = mParticleSystems.at(&system);
                        entry.mOutputDenied = true;
                        entry.mFeedback = {};
                        noteWeatherPath(entry, "frame particle output is full");
                    }
                    const osg::BoundingBox bounds = system.getBoundingBox();
                    for (ParticleCapture& capture : particles)
                        if (capture.mStorage == selected)
                        {
                            restoredBounds.emplace_back(capture.mGeometry.get(), bounds);
                            capture.mStorage.reset();
                        }
                    std::erase_if(sealed->mSimulation,
                        [&](const ParticleCommands& command) { return command.mStorage == selected; });
                    buildParticles();
                }
            }
        }

        SkinPoseFrame& poses = mSkinPoseFrames[frame % mSkinPoseFrames.size()];
        {
            std::lock_guard<std::mutex> lock(poses.mMutex);
            if (poses.mValid && poses.mFrame == frame)
                sealed->mPoses = poses.mSource;
        }
        // Rays form their palettes here, on the bones' thread.
        std::vector<RayRequest> failed;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (std::exchange(mRayInvalidate, false))
                failed.swap(mPendingRays);
            else if (!mPendingRays.empty())
                sealed->mRays = makeRayBatchLocked(std::exchange(mPendingRays, {}), sealed->mPoses);
        }
        if (!failed.empty())
        {
            RayBatch batch;
            batch.mRequests = std::move(failed);
            finishRay(mRayState, batch, nullptr, false);
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto& [key, view] : mViews)
            {
                if (key.first != frame)
                    continue;
                view.mFrame = sealed;
                for (DynamicInstance& instance : view.mDynamic)
                {
                    if (instance.mKind != GpuKind::Mesh)
                        continue;
                    const osg::Geometry* const source = instance.mGeometry.get();
                    if (!restoredBounds.empty())
                    {
                        const auto restored = std::find_if(restoredBounds.begin(), restoredBounds.end(),
                            [&](const auto& entry) { return entry.first == source; });
                        if (restored != restoredBounds.end())
                        {
                            instance.mCenter = osg::Vec3f(osg::Vec3d(restored->second.center()) * instance.mWorld);
                            instance.mRadius = worldRadius(restored->second.radius(), instance.mWorld);
                        }
                    }
                    const auto range = std::lower_bound(
                        lookup.begin(), lookup.end(), source, [](const auto& entry, const osg::Geometry* value) {
                            return std::less<const osg::Geometry*>{}(entry.first, value);
                        });
                    if (range != lookup.end() && range->first == source)
                        instance.mSnapshot = range->second;
                    instance.mGeometry = nullptr;
                }
            }
        }
    }

    void GpuScene::fadeChunksLocked(ViewRecord& main, std::span<ViewRecord* const> inheriting, unsigned int frame)
    {
        // A teleport or cell change starts the fades afresh.
        if (!mFadePlanes.empty() && (main.mOrigin - mFadeOrigin).length() > Constants::CellSizeInUnits)
            mChunkFades.reset();
        thread_local std::vector<ChunkFades::Key> drawn;
        drawn.clear();
        for (const ViewRecord::ChunkRef& reference : main.mChunks)
            if (reference.mSlot < mChunks.size() && mChunks[reference.mSlot].mGeneration == reference.mGeneration
                && mChunks[reference.mSlot].mProducer == GpuProducer::Paged)
                drawn.emplace_back(reference.mSlot, reference.mGeneration);
        std::sort(drawn.begin(), drawn.end());
        drawn.erase(std::unique(drawn.begin(), drawn.end()), drawn.end());
        const auto inside
            = [&](const ChunkFades::Key& key, const std::vector<osg::Vec4f>& planes, const osg::Vec3d& origin) {
                  if (key.first >= mChunks.size() || mChunks[key.first].mGeneration != key.second || planes.empty())
                      return false;
                  const osg::BoundingSphered& bound = mChunks[key.first].mBounds;
                  const osg::Vec3d center = bound.center() - origin;
                  for (const osg::Vec4f& plane : planes)
                      if (center.x() * plane.x() + center.y() * plane.y() + center.z() * plane.z() + plane.w()
                          < -bound.radius())
                          return false;
                  return true;
              };
        mChunkFades.advance(
            mFadeTime, drawn, [&](const ChunkFades::Key& key) { return inside(key, main.mPlanes, main.mOrigin); },
            [&](const ChunkFades::Key& key) { return inside(key, mFadePlanes, mFadeOrigin); });
        mFadePlanes = main.mPlanes;
        mFadeOrigin = main.mOrigin;
        // The outgoing chunk draws until its fade ends.
        main.mCrossfades = true;
        for (ViewRecord* const view : inheriting)
            view->mCrossfades = true;
        for (const auto& [key, since] : mChunkFades.retiring())
        {
            if (key.first >= mChunks.size() || mChunks[key.first].mGeneration != key.second)
                continue;
            const osg::BoundingSphered& bound = mChunks[key.first].mBounds;
            if (!isCulled(main, bound))
                addChunk(main, key.first, key.second, frame);
            for (ViewRecord* const view : inheriting)
                if (!isCulled(*view, bound))
                    addChunk(*view, key.first, key.second, frame);
        }
    }

    void GpuScene::markChunk(osgUtil::CullVisitor& cv, Id slot, Id generation, bool lit)
    {
        // Nothing drains records while the scene is disabled.
        if (!isEnabled())
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        const unsigned int frame = cv.getFrameStamp()->getFrameNumber();
        ViewRecord& view = cullRecord(cv, frame);
        addChunk(view, slot, generation, frame);
    }

    osg::Vec3f GpuScene::boundCenter(const osg::Geometry& geometry, const osg::Matrixd& world, const osg::Vec3d& origin)
    {
        return osg::Vec3f(osg::Vec3d(geometry.getBound().center()) * world - origin);
    }

    void GpuScene::rebuildBatches(PendingWork& work)
    {
        std::vector<GpuBatch>& table = work.mBatches;
        table.assign(mBatches.size(), GpuBatch{ 0, 0, 0, 0, sInvalid, 0, 0, { 0, 0 } });
        std::uint32_t slot = 0;
        std::uint32_t command = 0;
        for (std::uint32_t bucketId = 0; bucketId < mBuckets.size(); ++bucketId)
        {
            Bucket& bucket = mBuckets[bucketId];
            bucket.mCommandOffset = command;
            for (const Id batchId : bucket.mBatches)
            {
                Batch& batch = mBatches[batchId];
                batch.mCommand = sInvalid;
                const Mesh& mesh = mMeshes[batch.mMesh];
                if (batch.mResident == 0 || mesh.mFailed)
                    continue;
                batch.mCommand = command;
                // gpuscene_slabs.comp sorts the depth-ordered batches.
                const BinOrder order = mBuckets[batch.mBucket].mOrder;
                table[batchId] = GpuBatch{ mesh.mFirstIndex, mesh.mIndexCount, mesh.mBaseVertex, slot, command,
                    order == BinOrder::Depth           ? 2u
                        : order == BinOrder::Traversal ? 1u
                                                       : 0u,
                    std::bit_cast<std::uint32_t>(mBuckets[batch.mBucket].mBorn), { 0, 0 },
                    mBuckets[batch.mBucket].mSplitsFades ? batch.mResident : 0 };
                slot += batch.mResident;
                ++command;
            }
            bucket.mCommandCount = command - bucket.mCommandOffset;
            for (const Id batchId : bucket.mBatches)
                if (mBatches[batchId].mCommand != sInvalid)
                {
                    table[batchId].mGate[0] = bucketId;
                    table[batchId].mGate[1] = bucket.mCommandCount;
                }
        }
        work.mSlotCount = slot;
        work.mCommandCount = command;
        work.mBucketSpans.clear();
        for (const Bucket& bucket : mBuckets)
            work.mBucketSpans.push_back({ bucket.mCommandOffset, bucket.mCommandCount });
        // Reflection slabs sort and pack only depth-sorted buckets.
        work.mDepthSpans.clear();
        work.mDepthBatches.clear();
        std::uint32_t depthCommands = 0;
        for (Bucket& bucket : mBuckets)
        {
            bucket.mDepthIndex = sInvalid;
            if (bucket.mOrder != BinOrder::Depth || bucket.mCommandCount == 0)
                continue;
            bucket.mDepthIndex = static_cast<Id>(work.mDepthSpans.size());
            bucket.mDepthOffset = depthCommands;
            work.mDepthSpans.push_back({ depthCommands, bucket.mCommandCount });
            for (const Id batchId : bucket.mBatches)
                if (mBatches[batchId].mCommand != sInvalid)
                    work.mDepthBatches.push_back({ batchId, bucket.mDepthIndex,
                        depthCommands + mBatches[batchId].mCommand - bucket.mCommandOffset, 0 });
            depthCommands += bucket.mCommandCount;
        }
        work.mDepthCommandCount = depthCommands;
        work.mBatchesRebuilt = true;
        mBatchesDirty = false;
    }

    void GpuScene::takePendingWork(PendingWork& work, unsigned int frame)
    {
        const auto take = [](auto& from, auto& to) {
            to.assign(std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
            from.clear();
        };
        const auto append = [](auto& from, auto& to) {
            if (to.empty())
                to = std::move(from);
            else
                to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
        };
        take(mPendingMeshes, work.mMeshes);
        take(mPendingSkins, work.mSkins);
        take(mPendingRigs, work.mRigs);
        take(mPendingTopologies, work.mTopologies);
        while (!mFrameUpdates.empty() && mFrameUpdates.front().mFrame <= frame)
        {
            FrameUpdates& batch = mFrameUpdates.front();
            append(batch.mInstances, work.mInstances);
            append(batch.mMaterials, work.mMaterials);
            append(batch.mRetired, work.mRetired);
            mFrameUpdates.pop_front();
        }
        if (!work.mInstances.empty())
        {
            constexpr std::size_t missing = std::numeric_limits<std::size_t>::max();
            thread_local std::vector<std::size_t> latest;
            latest.assign(mChunks.size(), missing);
            const auto live = [&](const PendingInstances& pending) {
                return pending.mChunk < mChunks.size() && mChunks[pending.mChunk].mGeneration == pending.mGeneration;
            };
            for (std::size_t i = 0; i < work.mInstances.size(); ++i)
                if (live(work.mInstances[i]) && !work.mInstances[i].mPatch)
                    latest[work.mInstances[i].mChunk] = i;
            std::size_t out = 0;
            for (std::size_t i = 0; i < work.mInstances.size(); ++i)
            {
                const PendingInstances& pending = work.mInstances[i];
                if (!live(pending))
                    continue;
                // A full write already holds earlier patches.
                const std::size_t full = latest[pending.mChunk];
                if (pending.mPatch ? full != missing && i < full : full != i)
                    continue;
                if (out != i)
                    work.mInstances[out] = std::move(work.mInstances[i]);
                ++out;
            }
            work.mInstances.resize(out);
        }
        if (mBatchesDirty)
            rebuildBatches(work);
    }
}
