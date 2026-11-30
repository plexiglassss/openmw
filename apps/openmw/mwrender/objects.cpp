#include "objects.hpp"

#include <components/diagnostics/timing.hpp>
#include <components/misc/combinedperformance.hpp>
#include <algorithm>
#include <utility>

#include <osg/Camera>
#include <osg/Group>
#include <osg/Stats>
#include <osg/UserDataContainer>

#include <components/misc/resourcehelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/unrefqueue.hpp>
#include <components/sceneutil/userdata.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/class.hpp"
#include "../mwworld/ptr.hpp"

#include "animation.hpp"
#include "creatureanimation.hpp"
#include "esm4npcanimation.hpp"
#include "gpuscene.hpp"
#include "npcanimation.hpp"
#include "vismask.hpp"

namespace
{
    /// Seconds a capsule fades in over.
    constexpr float sCapsuleFade = 0.25f;

    /// Local shadow cameras also parent actor nodes.
    void detachFromCell(osg::Node& node)
    {
        for (unsigned int i = 0; i < node.getNumParents(); ++i)
            if (dynamic_cast<osg::Camera*>(node.getParent(i)) == nullptr)
            {
                node.getParent(i)->removeChild(&node);
                return;
            }
    }
}

namespace MWRender
{

    Objects::Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
        SceneUtil::UnrefQueue& unrefQueue, std::shared_ptr<NegativeLightTracker> negativeLightTracker,
        GpuScene* gpuScene)
        : mRootNode(rootNode)
        , mResourceSystem(resourceSystem)
        , mGpuScene(gpuScene)
        , mUnrefQueue(unrefQueue)
        , mNegativeLightTracker(std::move(negativeLightTracker))
    {
    }

    Objects::~Objects()
    {
        mObjects.clear();
        mObjectsByCell.clear();

        for (CellMap::iterator iter = mCellSceneNodes.begin(); iter != mCellSceneNodes.end(); ++iter)
            iter->second->getParent(0)->removeChild(iter->second);
        mCellSceneNodes.clear();
    }

    osg::Group* Objects::createCellNode(const MWWorld::CellStore* store)
    {
        osg::ref_ptr<osg::Group> cellnode = new osg::Group;
        cellnode->setName("Cell Root");
        // GPU-resident objects park under one masked child.
        osg::ref_ptr<osg::Group> proxy = new osg::Group;
        proxy->setNodeMask(Mask_GpuProxy);
        cellnode->addChild(proxy);
        mRootNode->addChild(cellnode);
        mCellSceneNodes[store] = cellnode;
        return cellnode;
    }

    void Objects::insertBegin(const MWWorld::Ptr& ptr)
    {
        assert(mObjects.find(ptr.mRef) == mObjects.end());

        osg::ref_ptr<osg::Group> cellnode;

        CellMap::iterator found = mCellSceneNodes.find(ptr.getCell());
        if (found == mCellSceneNodes.end())
            cellnode = createCellNode(ptr.getCell());
        else
            cellnode = found->second;

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> insert(new SceneUtil::PositionAttitudeTransform);
        cellnode->addChild(insert);

        SceneUtil::addUserData(*insert, ptr);

        const float* f = ptr.getRefData().getPosition().pos;

        insert->setPosition(osg::Vec3(f[0], f[1], f[2]));

        const float scale = ptr.getCellRef().getScale();
        osg::Vec3f scaleVec(scale, scale, scale);
        ptr.getClass().adjustScale(ptr, scaleVec, true);
        insert->setScale(scaleVec);

        ptr.getRefData().setBaseNode(std::move(insert));
    }

    void Objects::insertModel(const MWWorld::Ptr& ptr, const std::string& mesh, bool allowLight, unsigned int mask)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(mask);
        bool animated = ptr.getClass().useAnim();
        std::string animationMesh = mesh;
        if (animated && !mesh.empty())
        {
            animationMesh = Misc::ResourceHelpers::correctActorModelPath(
                VFS::Path::toNormalized(mesh), mResourceSystem->getVFS());
            if (animationMesh == mesh && Misc::StringUtils::ciEndsWith(animationMesh, ".nif"))
                animated = false;
        }

        auto anim = std::make_unique<ObjectAnimation>(
            ptr, animationMesh, mResourceSystem, animated, allowLight, mGpuRefreshPending);

        anim->setGpuScene(mGpuScene);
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

        anim->setGpuScene(mGpuScene);
        ActorAnimation* listener = anim.get();
        if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
        {
            listener->setNegativeLightTracker(mNegativeLightTracker);
            if (Misc::useCellObjectIndex())
                mObjectsByCell.set(ptr.mRef, ptr.getCell());
            ptr.getClass().getContainerStore(ptr).setContListener(listener);
            mActors.push_back(listener);
        }
    }

    void Objects::setGpuScene(GpuScene* scene)
    {
        mGpuScene = scene;
        for (const auto& [ref, anim] : mObjects)
            anim->setGpuScene(scene);
    }

    void Objects::addShadowCasters(SceneUtil::LocalShadowManager& shadows) const
    {
        for (Animation* animation : mActors)
            shadows.addCaster(animation->getPtr().getRefData().getBaseNode());
    }

    void Objects::addOcclusionCapsules(const osg::Vec3f& eye, float reach, std::size_t actors, float dt,
        std::vector<SceneUtil::ActorCapsule>& capsules)
    {
        thread_local std::vector<std::pair<float, Animation*>> sorted;
        sorted.clear();
        for (Animation* animation : mActors)
        {
            const SceneUtil::PositionAttitudeTransform* node = animation->getPtr().getRefData().getBaseNode();
            if (node == nullptr || node->getNodeMask() == 0)
                continue;
            const float away = (node->getPosition() - eye).length();
            if (away < reach)
                sorted.emplace_back(away, animation);
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
        const float step = dt > 0.f ? dt / sCapsuleFade : 1.f;
        std::vector<std::pair<ESM::RefNum, float>> held;
        held.reserve(actors);
        for (std::size_t index = 0; index < sorted.size() && index < actors; ++index)
        {
            const auto& [away, animation] = sorted[index];
            const SceneUtil::PositionAttitudeTransform* node = animation->getPtr().getRefData().getBaseNode();
            const ESM::RefNum ref = animation->getPtr().getCellRef().getRefNum();
            float weight = 0.f;
            for (const auto& [seen, value] : mCapsuleFade)
                if (seen == ref)
                {
                    weight = value;
                    break;
                }
            // A capsule fades in where it appears.
            weight = std::min(weight + step, 1.f);
            held.emplace_back(ref, weight);
            // The reach's far edge fades out.
            const float edge = std::clamp((reach - away) / std::max(reach * 0.2f, 1.f), 0.f, 1.f);
            weight = std::min(weight, edge * edge * (3.f - 2.f * edge));
            // A fading actor's occlusion fades with it.
            weight *= animation->getOpacity();
            if (weight <= 0.f)
                continue;
            // The collision box is the actor's size.
            const osg::Vec3f extents = MWBase::Environment::get().getWorld()->getHalfExtents(animation->getPtr());
            for (const SceneUtil::ActorCapsule& capsule :
                SceneUtil::actorCapsules(node->getPosition(), node->getAttitude(), extents, weight))
                capsules.push_back(capsule);
        }
        mCapsuleFade.swap(held);
    }

    void Objects::insertNPC(const MWWorld::Ptr& ptr)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Actor);

        if (ptr.getType() == ESM::REC_NPC_4)
        {
            auto anim = std::make_unique<ESM4NpcAnimation>(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem);
            anim->setGpuScene(mGpuScene);
            ESM4NpcAnimation* actor = anim.get();
            if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
                mActors.push_back(actor);
            mObjects.at(ptr.mRef)->setNegativeLightTracker(mNegativeLightTracker);
            if (Misc::useCellObjectIndex())
                mObjectsByCell.set(ptr.mRef, ptr.getCell());
        }
        else
        {
            auto anim = std::make_unique<NpcAnimation>(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem);
            anim->setGpuScene(mGpuScene);

            NpcAnimation* listener = anim.get();
            if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
            {
                listener->setNegativeLightTracker(mNegativeLightTracker);
                if (Misc::useCellObjectIndex())
                    mObjectsByCell.set(ptr.mRef, ptr.getCell());
                ptr.getClass().getInventoryStore(ptr).setInvListener(listener);
                ptr.getClass().getInventoryStore(ptr).setContListener(listener);
                mActors.push_back(listener);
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
            std::erase(mActors, iter->second.get());
            mUnrefQueue.push(std::move(iter->second));
            mObjectsByCell.erase(iter->first);
            mObjects.erase(iter);

            if (ptr.getClass().isActor())
            {
                if (ptr.getClass().hasInventoryStore(ptr))
                    ptr.getClass().getInventoryStore(ptr).setInvListener(nullptr);

                ptr.getClass().getContainerStore(ptr).setContListener(nullptr);
            }

            detachFromCell(*ptr.getRefData().getBaseNode());

            ptr.getRefData().setBaseNode(nullptr);
            return true;
        }
        return false;
    }

    void Objects::removeCell(const MWWorld::CellStore* store)
    {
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
            std::erase(mActors, iter->second.get());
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

    void Objects::flushGpuRefresh()
    {
        if (mGpuScene == nullptr || !mGpuRefreshPending)
            return;
        mGpuRefreshPending = false;
        for (auto& [_, animation] : mObjects)
            animation->flushGpuRefresh();
    }

    void Objects::refreshGpuInstances()
    {
        for (auto& [_, animation] : mObjects)
            animation->refreshGpuInstances();
        if (mGpuScene != nullptr)
            mGpuScene->capture(*mRootNode, GpuProducer::Object);
    }

    void Objects::updateLightFixtures()
    {
        for (const auto& [ref, animation] : mObjects)
            if (auto* object = dynamic_cast<ObjectAnimation*>(animation.get()))
                object->updateLightFixture();
    }

    void Objects::updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur)
    {
        osg::ref_ptr<osg::Node> objectNode = cur.getRefData().getBaseNode();
        if (!objectNode)
            return;

        MWWorld::CellStore* newCell = cur.getCell();

        osg::Group* cellnode;
        if (mCellSceneNodes.find(newCell) == mCellSceneNodes.end())
            cellnode = createCellNode(newCell);
        else
            cellnode = mCellSceneNodes[newCell];

        if (MWWorld::Ptr* ptr = SceneUtil::findUserData<MWWorld::Ptr>(*objectNode))
            *ptr = cur;

        detachFromCell(*objectNode);
        cellnode->addChild(objectNode);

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

    Animation* Objects::getAnimation(const MWWorld::Ptr& ptr)
    {
        PtrAnimationMap::const_iterator iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
            return iter->second.get();

        return nullptr;
    }

    const Animation* Objects::getAnimation(const MWWorld::ConstPtr& ptr) const
    {
        PtrAnimationMap::const_iterator iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
            return iter->second.get();

        return nullptr;
    }

}
