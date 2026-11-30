#ifndef GAME_RENDER_OBJECTS_H
#define GAME_RENDER_OBJECTS_H

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <components/sceneutil/cellobjectindex.hpp>
#include <osg/Object>
#include <osg/Vec3f>
#include <osg/ref_ptr>

#include "../mwworld/ptr.hpp"

#include "vismask.hpp"

namespace osg
{
    class Group;
    class Stats;
    class Node;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWWorld
{
    class CellStore;
}

namespace SceneUtil
{
    class UnrefQueue;
    class LocalShadowManager;
    struct ActorCapsule;
}

namespace MWRender
{
    class GpuScene;

    class Animation;
    class NegativeLightTracker;

    class Objects
    {
        using PtrAnimationMap = std::map<const MWWorld::LiveCellRefBase*, std::unique_ptr<Animation>>;

        typedef std::map<const MWWorld::CellStore*, osg::ref_ptr<osg::Group>> CellMap;
        CellMap mCellSceneNodes;
        PtrAnimationMap mObjects;
        SceneUtil::CellObjectIndex<const MWWorld::LiveCellRefBase*, const MWWorld::CellStore*> mObjectsByCell;
        std::size_t mUnloadVisited = 0;
        std::size_t mUnloadRemoved = 0;
        /// Actors, for per-frame caster walks.
        std::vector<Animation*> mActors;
        /// Fade weight of each occluding actor, by ref.
        std::vector<std::pair<ESM::RefNum, float>> mCapsuleFade;
        bool mGpuRefreshPending = false;

    public:
        void setGpuScene(GpuScene* scene);

    private:
        osg::ref_ptr<osg::Group> mRootNode;
        Resource::ResourceSystem* mResourceSystem;
        GpuScene* mGpuScene;
        SceneUtil::UnrefQueue& mUnrefQueue;
        std::shared_ptr<NegativeLightTracker> mNegativeLightTracker;

        osg::Group* createCellNode(const MWWorld::CellStore* store);
        void insertBegin(const MWWorld::Ptr& ptr);

    public:
        Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
            SceneUtil::UnrefQueue& unrefQueue, std::shared_ptr<NegativeLightTracker> negativeLightTracker = {},
            GpuScene* gpuScene = nullptr);
        ~Objects();

        /// @param allowLight If false, no lights will be created, and particles systems will be removed.
        /// @param mask Capture reads it immediately.
        void insertModel(
            const MWWorld::Ptr& ptr, const std::string& model, bool allowLight = true, unsigned int mask = Mask_Object);

        void insertNPC(const MWWorld::Ptr& ptr);
        void insertCreature(const MWWorld::Ptr& ptr, const std::string& model, bool weaponsShields);

        Animation* getAnimation(const MWWorld::Ptr& ptr);
        const Animation* getAnimation(const MWWorld::ConstPtr& ptr) const;

        void refreshGpuInstances();
        void updateLightFixtures();
        void flushGpuRefresh();
        void addShadowCasters(SceneUtil::LocalShadowManager& shadows) const;
        /// Nearest actors first, inside the reach.
        void addOcclusionCapsules(const osg::Vec3f& eye, float reach, std::size_t actors, float dt,
            std::vector<SceneUtil::ActorCapsule>& capsules);

        bool removeObject(const MWWorld::Ptr& ptr);
        ///< \return found?

        void removeCell(const MWWorld::CellStore* store);

        /// Updates containing cell for object rendering data
        void updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur);

        void reportStats(unsigned int frameNumber, osg::Stats& stats) const;

    private:
        void operator=(const Objects&);
        Objects(const Objects&);
    };
}
#endif
