#include "objects.hpp"

#include <components/diagnostics/timing.hpp>
#include <components/misc/combinedperformance.hpp>
#include <osg/Group>
#include <osg/Stats>
#include <osg/UserDataContainer>
#include <chrono>
#include <exception>
#include <istream>
#include <mutex>
#include <set>
#include <thread>

#include <osg/Billboard>
#include <osg/Group>
#include <osg/NodeVisitor>
#include <osgAnimation/RigGeometry>
#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystem>

#include <components/debug/debuglog.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/esm4/loaddoor.hpp>
#include <components/esm4/loadstat.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/nifosg/autotransform.hpp>
#include <components/resource/niffilemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/occlusiondiskcache.hpp>
#include <components/sceneutil/occlusionplanes.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometryosgaextension.hpp>
#include <components/sceneutil/unrefqueue.hpp>
#include <components/sceneutil/userdata.hpp>
#include <components/vfs/manager.hpp>

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/ptr.hpp"

#include "animation.hpp"
#include "creatureanimation.hpp"
#include "esm4npcanimation.hpp"
#include "npcanimation.hpp"
#include "occlusionculling.hpp"
#include "vismask.hpp"

namespace MWRender
{
    namespace
    {
        /// Finds nodes whose bounds may not cover what they draw, so an object containing one must not be hidden by
        /// its bounds: particles (simulated during cull, so a hidden effect may never grow its bounds), billboards
        /// (turned during cull without updating their bounds) and osgAnimation rigs (bounds of the source pose).
        class UnreliableBoundsVisitor : public osg::NodeVisitor
        {
        public:
            UnreliableBoundsVisitor()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
                setNodeMaskOverride(~0u);
            }

            void apply(osg::Node& node) override
            {
                if (dynamic_cast<const osgParticle::ParticleProcessor*>(&node)
                    || dynamic_cast<const osg::Billboard*>(&node) || dynamic_cast<const NifOsg::AutoTransform*>(&node))
                    mFound = true;
                if (!mFound)
                    traverse(node);
            }

            void apply(osg::Drawable& drawable) override
            {
                if (dynamic_cast<const osgParticle::ParticleSystem*>(&drawable)
                    || dynamic_cast<const SceneUtil::RigGeometryHolder*>(&drawable)
                    || dynamic_cast<const osgAnimation::RigGeometry*>(&drawable))
                    mFound = true;
            }

            bool mFound = false;
        };
    }

    Objects::Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
        SceneUtil::UnrefQueue& unrefQueue, std::shared_ptr<NegativeLightTracker> negativeLightTracker)
        : mRootNode(rootNode)
        , mResourceSystem(resourceSystem)
        , mUnrefQueue(unrefQueue)
        , mNegativeLightTracker(std::move(negativeLightTracker))
    {
    }

    Objects::~Objects()
    {
        mActorAnimations.clear();
        mObjects.clear();
        mObjectsByCell.clear();

        for (CellMap::iterator iter = mCellSceneNodes.begin(); iter != mCellSceneNodes.end(); ++iter)
            iter->second->getParent(0)->removeChild(iter->second);
        mCellSceneNodes.clear();
    }

    void Objects::insertBegin(const MWWorld::Ptr& ptr)
    {
        assert(mObjects.find(ptr.mRef) == mObjects.end());

        osg::ref_ptr<osg::Group> cellnode;

        CellMap::iterator found = mCellSceneNodes.find(ptr.getCell());
        if (found == mCellSceneNodes.end())
        {
            cellnode = new osg::Group;
            cellnode->setName("Cell Root");
            if (mOcclusionCuller)
                cellnode->addCullCallback(new CellOcclusionCallback(mOcclusionCuller));
            mRootNode->addChild(cellnode);
            mCellSceneNodes[ptr.getCell()] = cellnode;
        }
        else
            cellnode = found->second;

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> insert(new SceneUtil::PositionAttitudeTransform);
        cellnode->addChild(insert);

        SceneUtil::addUserData(*insert, ptr);

        if (mOcclusionCuller && (ptr.getType() == ESM::REC_DOOR || ptr.getType() == ESM::REC_DOOR4))
            insert->setUserValue("skipOcclusion", true);

        const float* f = ptr.getRefData().getPosition().pos;

        insert->setPosition(osg::Vec3(f[0], f[1], f[2]));

        const float scale = ptr.getCellRef().getScale();
        osg::Vec3f scaleVec(scale, scale, scale);
        ptr.getClass().adjustScale(ptr, scaleVec, true);
        insert->setScale(scaleVec);

        ptr.getRefData().setBaseNode(std::move(insert));
    }

    void Objects::insertModel(const MWWorld::Ptr& ptr, const std::string& mesh, bool allowLight)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Object);
        bool animated = ptr.getClass().useAnim();
        std::string animationMesh = mesh;
        if (animated && !mesh.empty())
        {
            animationMesh = Misc::ResourceHelpers::correctActorModelPath(
                VFS::Path::toNormalized(mesh), mResourceSystem->getVFS());
            if (animationMesh == mesh && Misc::StringUtils::ciEndsWith(animationMesh, ".nif"))
                animated = false;
        }

        auto anim = std::make_unique<ObjectAnimation>(ptr, animationMesh, mResourceSystem, animated, allowLight);

        if (mEnablePlaneOccluders && !animated && ptr.getType() == ESM::REC_STAT)
        {
            osg::Group* root = anim->getObjectRoot();
            if (root)
            {
                if (const auto planes = findOcclusionPlanes(VFS::Path::toNormalized(mesh), *root))
                {
                    root->getOrCreateUserDataContainer()->addUserObject(planes);
                    if (mEnableEarlyPlanes)
                        registerEarlyPlaneSource(ptr);
                }
            }
        }

        if (mOcclusionCuller)
        {
            UnreliableBoundsVisitor visitor;
            osg::Group* const base = ptr.getRefData().getBaseNode();
            base->accept(visitor);
            if (visitor.mFound)
                base->setUserValue("skipOcclusion", true);
        }

        mObjects.emplace(ptr.mRef, std::move(anim));
        mObjects.at(ptr.mRef)->setNegativeLightTracker(mNegativeLightTracker);
        if (Misc::useCellObjectIndex())
            mObjectsByCell.set(ptr.mRef, ptr.getCell());
    }

    void Objects::insertCreature(const MWWorld::Ptr& ptr, const std::string& mesh, bool weaponsShields)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Actor);

        bool animated = true;
        std::string animationMesh
            = Misc::ResourceHelpers::correctActorModelPath(VFS::Path::toNormalized(mesh), mResourceSystem->getVFS());
        if (animationMesh == mesh && Misc::StringUtils::ciEndsWith(animationMesh, ".nif"))
            animated = false;

        // CreatureAnimation
        std::unique_ptr<ActorAnimation> anim;

        if (weaponsShields)
            anim = std::make_unique<CreatureWeaponAnimation>(ptr, animationMesh, mResourceSystem, animated);
        else
            anim = std::make_unique<CreatureAnimation>(ptr, animationMesh, mResourceSystem, animated);

        ActorAnimation* listener = anim.get();
        if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
        {
            if (Misc::useAnimationQueries())
                mActorAnimations.emplace(ptr.mRef, listener);
            listener->setNegativeLightTracker(mNegativeLightTracker);
            if (Misc::useCellObjectIndex())
                mObjectsByCell.set(ptr.mRef, ptr.getCell());
            ptr.getClass().getContainerStore(ptr).setContListener(listener);
        }
    }

    void Objects::insertNPC(const MWWorld::Ptr& ptr)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Actor);

        if (ptr.getType() == ESM::REC_NPC_4)
        {
            mObjects.emplace(ptr.mRef,
                std::make_unique<ESM4NpcAnimation>(
                    ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem));
            if (Misc::useAnimationQueries())
                mActorAnimations.emplace(ptr.mRef, mObjects.at(ptr.mRef).get());
            mObjects.at(ptr.mRef)->setNegativeLightTracker(mNegativeLightTracker);
            if (Misc::useCellObjectIndex())
                mObjectsByCell.set(ptr.mRef, ptr.getCell());
        }
        else
        {
            auto anim = std::make_unique<NpcAnimation>(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem);

            NpcAnimation* listener = anim.get();
            if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
            {
                if (Misc::useAnimationQueries())
                    mActorAnimations.emplace(ptr.mRef, listener);
                listener->setNegativeLightTracker(mNegativeLightTracker);
                if (Misc::useCellObjectIndex())
                    mObjectsByCell.set(ptr.mRef, ptr.getCell());
                ptr.getClass().getInventoryStore(ptr).setInvListener(listener);
                ptr.getClass().getInventoryStore(ptr).setContListener(listener);
            }
        }
    }

    bool Objects::removeObject(const MWWorld::Ptr& ptr)
    {
        if (!ptr.getRefData().getBaseNode())
            return true;

        const auto iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
        {
            iter->second->removeFromScene();
            if (Misc::useAnimationQueries())
                mActorAnimations.erase(iter->first);
            mUnrefQueue.push(std::move(iter->second));
            mObjectsByCell.erase(iter->first);
            mObjects.erase(iter);

            if (ptr.getClass().isActor())
            {
                if (ptr.getClass().hasInventoryStore(ptr))
                    ptr.getClass().getInventoryStore(ptr).setInvListener(nullptr);

                ptr.getClass().getContainerStore(ptr).setContListener(nullptr);
            }

            ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());

            if (mEnableEarlyPlanes)
                unregisterEarlyPlaneSource(ptr.getCell(), ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
            return true;
        }
        return false;
    }

    void Objects::removeCell(const MWWorld::CellStore* store)
    {
        mEarlyPlaneSources.erase(store);
        Diagnostics::Scope measured("scene-unload", "renderer", "removeCell");
        const auto remove = [&](PtrAnimationMap::iterator iter) {
            MWWorld::Ptr ptr = iter->second->getPtr();
            if (ptr.getClass().isActor() && ptr.getRefData().getCustomData())
            {
                if (ptr.getClass().hasInventoryStore(ptr))
                    ptr.getClass().getInventoryStore(ptr).setInvListener(nullptr);
                ptr.getClass().getContainerStore(ptr).setContListener(nullptr);
            }

            iter->second->removeFromScene();
            if (Misc::useAnimationQueries())
                mActorAnimations.erase(iter->first);
            mUnrefQueue.push(std::move(iter->second));
            ++mUnloadRemoved;
            return mObjects.erase(iter);
        };
        if (Misc::useCellObjectIndex())
        {
            for (const auto key : mObjectsByCell.take(store))
            {
                ++mUnloadVisited;
                const auto iter = mObjects.find(key);
                assert(iter != mObjects.end() && iter->second->getPtr().getCell() == store);
                if (iter != mObjects.end())
                    remove(iter);
            }
        }
        else
            for (auto iter = mObjects.begin(); iter != mObjects.end();)
            {
                ++mUnloadVisited;
                if (iter->second->getPtr().getCell() == store)
                    iter = remove(iter);
                else
                    ++iter;
            }

        CellMap::iterator cell = mCellSceneNodes.find(store);
        if (cell != mCellSceneNodes.end())
        {
            cell->second->getParent(0)->removeChild(cell->second);
            mCellSceneNodes.erase(cell);
        }
    }

    void Objects::updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur)
    {
        osg::ref_ptr<osg::Node> objectNode = cur.getRefData().getBaseNode();
        if (!objectNode)
            return;

        MWWorld::CellStore* newCell = cur.getCell();

        osg::Group* cellnode;
        if (mCellSceneNodes.find(newCell) == mCellSceneNodes.end())
        {
            cellnode = new osg::Group;
            if (mOcclusionCuller)
                cellnode->addCullCallback(new CellOcclusionCallback(mOcclusionCuller));
            mRootNode->addChild(cellnode);
            mCellSceneNodes[newCell] = cellnode;
        }
        else
        {
            cellnode = mCellSceneNodes[newCell];
        }

        if (MWWorld::Ptr* ptr = SceneUtil::findUserData<MWWorld::Ptr>(*objectNode))
            *ptr = cur;

        if (objectNode->getNumParents())
            objectNode->getParent(0)->removeChild(objectNode);
        cellnode->addChild(objectNode);
        if (mEnableEarlyPlanes && cur.getType() == ESM::REC_STAT)
        {
            unregisterEarlyPlaneSource(old.getCell(), objectNode);
            registerEarlyPlaneSource(cur);
        }

        PtrAnimationMap::iterator iter = mObjects.find(old.mRef);
        if (iter != mObjects.end())
        {
            iter->second->updatePtr(cur);
            if (Misc::useCellObjectIndex())
                mObjectsByCell.set(iter->first, newCell);
        }
    }

    void Objects::reportStats(unsigned int frameNumber, osg::Stats& stats) const
    {
        stats.setAttribute(frameNumber, "Cell Unload Objects Visited", static_cast<double>(mUnloadVisited));
        stats.setAttribute(frameNumber, "Cell Unload Objects Removed", static_cast<double>(mUnloadRemoved));
    }

    Animation* Objects::findAnimation(const MWWorld::LiveCellRefBase* ref) const
    {
        if (Misc::useAnimationQueries())
        {
            const auto actor = mActorAnimations.find(ref);
            if (actor != mActorAnimations.end())
                return actor->second;
        }
        const auto iter = mObjects.find(ref);
        return iter == mObjects.end() ? nullptr : iter->second.get();
    }

    Animation* Objects::getAnimation(const MWWorld::Ptr& ptr)
    {
        return findAnimation(ptr.mRef);
    }

    const Animation* Objects::getAnimation(const MWWorld::ConstPtr& ptr) const
    {
        return findAnimation(ptr.mRef);
    }

    void Objects::setOcclusionCuller(
        SceneUtil::OcclusionCuller* culler, bool enablePlaneOccluders, bool enableEarlyPlanes)
    {
        mOcclusionCuller = culler;
        mEnablePlaneOccluders = enablePlaneOccluders;
        mEnableEarlyPlanes = enableEarlyPlanes;
    }

    namespace
    {
        const SceneUtil::OcclusionPlaneSet* attachedPlanes(const SceneUtil::PositionAttitudeTransform& source)
        {
            if (source.getNumChildren() != 1)
                return nullptr;
            return dynamic_cast<const SceneUtil::OcclusionPlaneSet*>(
                osg::getUserObject(source.getChild(0), SceneUtil::OcclusionPlaneSet::Name));
        }
    }

    void Objects::registerEarlyPlaneSource(const MWWorld::Ptr& ptr)
    {
        const auto* cell = ptr.getCell();
        if (!cell || !cell->getCell()->isExterior()
            || cell->getCell()->getWorldSpace() != ESM::Cell::sDefaultWorldspaceId)
            return;
        auto* source = ptr.getRefData().getBaseNode();
        if (const auto* transform = dynamic_cast<const SceneUtil::PositionAttitudeTransform*>(source);
            transform && attachedPlanes(*transform))
            mEarlyPlaneSources[cell].emplace_back(source);
    }

    void Objects::unregisterEarlyPlaneSource(const MWWorld::CellStore* cell, const osg::Node* node)
    {
        const auto entry = mEarlyPlaneSources.find(cell);
        if (entry == mEarlyPlaneSources.end())
            return;
        auto& sources = entry->second;
        std::erase_if(sources, [&](const auto& source) { return source.get() == node; });
        if (sources.empty())
            mEarlyPlaneSources.erase(entry);
    }

    void Objects::collectEarlyOccluders(const osg::Node& sceneRoot, EarlyPlaneCollector& collector) const
    {
        if (mRootNode.get() != &sceneRoot)
            return;
        for (const auto& [cell, sources] : mEarlyPlaneSources)
        {
            const auto groupIt = mCellSceneNodes.find(cell);
            if (groupIt == mCellSceneNodes.end())
                continue;
            const osg::Group& group = *groupIt->second;
            if (group.getNumParents() != 1 || group.getParent(0) != &sceneRoot || !collector.inView(group))
                continue;
            for (const auto& node : sources)
            {
                const auto& transform = static_cast<const SceneUtil::PositionAttitudeTransform&>(*node);
                bool exempt = false;
                transform.getUserValue("skipOcclusion", exempt);
                if (exempt || (transform.getNodeMask() & Mask_Static) == 0)
                    continue;
                const auto* planes = attachedPlanes(transform);
                if (!planes)
                    continue;
                const osg::Node& model = *transform.getChild(0);
                const auto* callback = model.getCullCallback();
                if (callback
                    && (!dynamic_cast<const SceneUtil::LightListCallback*>(callback) || callback->getNestedCallback()))
                    continue;
                if (!collector.validMask(model))
                    continue;
                collector.add(group, transform, *planes);
            }
        }
    }

    OcclusionPlaneCache Objects::precacheOcclusionPlanes(Resource::ResourceSystem& resources,
        const MWWorld::ESMStore& store, Loading::Listener& listener, const std::atomic_bool& canceled,
        bool cacheDirectionalArea, bool cacheSupplementalMeshes, const std::filesystem::path& cacheDirectory)
    {
        if (canceled.load(std::memory_order_relaxed))
            return {};
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        std::set<VFS::Path::Normalized> uniqueMeshes;
        for (const ESM::Static& record : store.get<ESM::Static>())
        {
            if (record.mModel.empty() || Misc::ResourceHelpers::isHiddenMarker(record.mId))
                continue;
            auto path = Misc::ResourceHelpers::correctMeshPath(record.mModel.getNormalized());
            if (Misc::StringUtils::ciEndsWith(path.value(), ".nif"))
                uniqueMeshes.insert(std::move(path));
        }
        const std::vector<VFS::Path::Normalized> meshes(uniqueMeshes.begin(), uniqueMeshes.end());

        // Each mesh is read, parsed and extracted independently, so the work is shared by worker threads.
        // Use at most half of the hardware threads to leave the rest of the machine responsive.
        const std::size_t workerCount = std::min<std::size_t>(
            std::max(1u, std::thread::hardware_concurrency() / 2), std::max<std::size_t>(1, meshes.size()));
        Log(Debug::Info) << "OcclusionPlanes: precaching " << meshes.size() << " static NIF paths on " << workerCount
                         << " threads";
        listener.setLabel(cacheSupplementalMeshes ? "Preparing static occlusion planes and meshes"
                                                  : "Preparing static occlusion planes");
        listener.setProgressRange(meshes.size());

        const auto cachePath = cacheDirectory / "static-occlusion.bin";
        const auto previous = [&]() -> SceneUtil::OcclusionDiskCache {
            if (!cacheDirectory.empty())
            {
                try
                {
                    return SceneUtil::readOcclusionCache(cachePath, cacheDirectionalArea, cacheSupplementalMeshes);
                }
                catch (const std::exception& e)
                {
                    Log(Debug::Warning) << "OcclusionPlanes: rebuilding disk cache: " << e.what();
                }
            }
            return {};
        }();
        if (!previous.empty())
            listener.setLabel("Checking cached static occlusion geometry");

        enum class Outcome : std::uint8_t
        {
            Pending,
            Missing,
            Failed,
            NoPlanes,
            Cached,
        };
        struct MeshResult
        {
            osg::ref_ptr<SceneUtil::OcclusionPlaneSet> mEntry;
            Outcome mOutcome = Outcome::Pending;
            std::string mHash;
            bool mHit = false;
        };
        std::vector<MeshResult> results(meshes.size());

        const auto* nifManager = resources.getNifFileManager();
        const auto* vfs = resources.getVFS();
        std::atomic_size_t next{ 0 };
        std::atomic_size_t completed{ 0 };
        std::atomic_bool stop{ false };
        // Summed over workers, so each can exceed the wall-clock time.
        std::atomic<Clock::rep> readTicks{ 0 }, extractTicks{ 0 };
        std::mutex errorMutex;
        std::exception_ptr error;

        const auto work = [&] {
            Clock::duration readTime{}, extractTime{};
            try
            {
                for (std::size_t i = next++; i < meshes.size(); i = next++)
                {
                    if (stop.load(std::memory_order_relaxed) || canceled.load(std::memory_order_relaxed))
                        break;
                    const auto& mesh = meshes[i];
                    MeshResult& result = results[i];
                    const auto readStart = Clock::now();
                    if (!vfs->exists(mesh))
                        result.mOutcome = Outcome::Missing;
                    else
                    {
                        Nif::NIFFilePtr file;
                        try
                        {
                            // Hash the winning VFS stream. Timestamps alone cannot distinguish mod overrides,
                            // replaced archives or loose meshes restored with the same modification date.
                            Files::IStreamPtr input;
                            if (!previous.empty())
                            {
                                input = vfs->get(mesh);
                                auto hash = SceneUtil::occlusionFileHash(mesh.value(), *input);
                                const auto found = previous.find(hash);
                                if (found != previous.end())
                                {
                                    result.mEntry = found->second;
                                    result.mHash = std::move(hash);
                                    result.mOutcome = result.mEntry ? Outcome::Cached : Outcome::NoPlanes;
                                    result.mHit = true;
                                    readTime += Clock::now() - readStart;
                                }
                            }
                            if (!result.mHit)
                                file = nifManager->loadUncached(mesh, std::move(input));
                        }
                        catch (const std::exception&)
                        {
                            // The ordinary renderer handles unsupported or unreadable models independently.
                            result.mOutcome = Outcome::Failed;
                        }
                        if (file)
                        {
                            const auto extractStart = Clock::now();
                            readTime += extractStart - readStart;
                            std::vector<SceneUtil::OcclusionMeshTriangle> supplement;
                            auto planes = SceneUtil::extractOcclusionPlanes(
                                *file, cacheSupplementalMeshes ? &supplement : nullptr);
                            result.mHash = file->mHash;
                            if (planes.empty() || file->mHash.empty())
                                result.mOutcome = Outcome::NoPlanes;
                            else
                            {
                                osg::ref_ptr<SceneUtil::OcclusionPlaneSet> entry = new SceneUtil::OcclusionPlaneSet;
                                entry->mFileHash = file->mHash;
                                entry->mPlanes = std::move(planes);
                                entry->mSupplementalTriangles = std::move(supplement);
                                if (cacheDirectionalArea)
                                    entry->computeDirectionalArea();
                                result.mEntry = std::move(entry);
                                result.mOutcome = Outcome::Cached;
                            }
                            extractTime += Clock::now() - extractStart;
                        }
                    }
                    completed.fetch_add(1, std::memory_order_release);
                }
            }
            catch (...)
            {
                const std::lock_guard lock(errorMutex);
                if (!error)
                    error = std::current_exception();
                stop.store(true, std::memory_order_relaxed);
            }
            readTicks += readTime.count();
            extractTicks += extractTime.count();
        };

        {
            std::vector<std::jthread> workers;
            // Destroyed before the workers, so leaving early (cancel, or an exception while starting them)
            // stops them before they are joined.
            struct StopOnExit
            {
                std::atomic_bool& mStop;
                ~StopOnExit() { mStop.store(true, std::memory_order_relaxed); }
            } stopOnExit{ stop };
            workers.reserve(workerCount);
            for (std::size_t i = 0; i < workerCount; ++i)
                workers.emplace_back(work);

            // The listener belongs to this thread; workers only advance the counter.
            using namespace std::chrono_literals;
            std::size_t reported = 0;
            while (reported < meshes.size() && !stop.load(std::memory_order_relaxed))
            {
                if (canceled.load(std::memory_order_relaxed))
                    break;
                const std::size_t done = completed.load(std::memory_order_acquire);
                if (done != reported)
                {
                    reported = done;
                    listener.setProgress(reported);
                }
                else
                    std::this_thread::sleep_for(10ms);
            }
        }
        if (error)
            std::rethrow_exception(error);
        if (canceled.load(std::memory_order_relaxed))
            return {};

        // Only publish after all workers finished. Keep one record per distinct content hash,
        // prune unused entries and avoid rewriting a large snapshot on unchanged launches.
        std::size_t hits = 0;
        std::size_t rebuilt = 0;
        for (const auto& result : results)
        {
            if (result.mHit)
                ++hits;
            else if (!result.mHash.empty())
                ++rebuilt;
        }
        bool saved = false;
        if (!cacheDirectory.empty())
        {
            try
            {
                SceneUtil::OcclusionDiskCache current;
                current.reserve(hits + rebuilt);
                for (const auto& result : results)
                    if (!result.mHash.empty())
                        current.emplace(result.mHash, result.mEntry);
                if (!current.empty() && (rebuilt != 0 || current.size() != previous.size())
                    && !canceled.load(std::memory_order_relaxed))
                {
                    SceneUtil::writeOcclusionCache(cachePath, current, cacheSupplementalMeshes);
                    saved = true;
                }
            }
            catch (const std::exception& e)
            {
                Log(Debug::Warning) << "OcclusionPlanes: could not save disk cache: " << e.what();
            }
        }
        Log(Debug::Info) << "OcclusionPlanes: disk cache hits=" << hits << " rebuilt=" << rebuilt
                         << " saved=" << (saved ? "yes" : "no");
        std::size_t count = 0, missing = 0, failed = 0;
        std::size_t supplementalMeshes = 0, supplementalTriangles = 0;
        OcclusionPlaneCache cache;
        for (std::size_t i = 0; i < meshes.size(); ++i)
        {
            MeshResult& result = results[i];
            if (result.mOutcome == Outcome::Missing)
                ++missing;
            else if (result.mOutcome == Outcome::Failed)
                ++failed;
            if (result.mOutcome != Outcome::Cached)
                continue;
            count += result.mEntry->mPlanes.size();
            if (!result.mEntry->mSupplementalTriangles.empty())
            {
                ++supplementalMeshes;
                supplementalTriangles += result.mEntry->mSupplementalTriangles.size();
            }
            cache.emplace(meshes[i], std::move(result.mEntry));
        }
        const auto toMilliseconds = [](Clock::rep ticks) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration(ticks)).count();
        };
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
        if (cacheSupplementalMeshes)
            Log(Debug::Info) << "OcclusionPlanes: supplemental mesh cache meshes=" << supplementalMeshes
                             << " triangles=" << supplementalTriangles;
        Log(Debug::Info) << "OcclusionPlanes: precache complete meshes=" << cache.size() << " patches=" << count
                         << " missing=" << missing << " failed=" << failed << " elapsed-ms=" << elapsed.count()
                         << " threads=" << workerCount << " read-parse-thread-ms=" << toMilliseconds(readTicks)
                         << " extract-thread-ms=" << toMilliseconds(extractTicks);
        return cache;
    }

    void Objects::setOcclusionPlaneCache(OcclusionPlaneCache cache)
    {
        mOcclusionPlaneCache = std::move(cache);
    }

    osg::ref_ptr<SceneUtil::OcclusionPlaneSet> Objects::findOcclusionPlanes(
        const VFS::Path::Normalized& model, const osg::Node& node) const
    {
        if (!mEnablePlaneOccluders || mOcclusionPlaneCache.empty())
            return nullptr;
        const auto it = mOcclusionPlaneCache.find(model);
        if (it == mOcclusionPlaneCache.end() || !it->second->matches(node))
            return nullptr;
        return it->second;
    }
}
