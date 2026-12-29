#ifndef GAME_RENDER_OBJECTS_H
#define GAME_RENDER_OBJECTS_H

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <components/sceneutil/cellobjectindex.hpp>
#include <osg/Object>
#include <osg/ref_ptr>

#include <components/vfs/pathutil.hpp>

#include "../mwworld/ptr.hpp"

namespace osg
{
    class Group;
    class Stats;
}

namespace Loading
{
    class Listener;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWWorld
{
    class CellStore;
    class ESMStore;
}

namespace SceneUtil
{
    class OcclusionCuller;
    class OcclusionPlaneSet;
    class UnrefQueue;
}

namespace MWRender
{

    class Animation;
    class NegativeLightTracker;
    class EarlyPlaneCollector;

    using OcclusionPlaneCache = std::map<VFS::Path::Normalized, osg::ref_ptr<SceneUtil::OcclusionPlaneSet>>;

    class Objects
    {
        using PtrAnimationMap = std::map<const MWWorld::LiveCellRefBase*, std::unique_ptr<Animation>>;

        typedef std::map<const MWWorld::CellStore*, osg::ref_ptr<osg::Group>> CellMap;
        CellMap mCellSceneNodes;
        PtrAnimationMap mObjects;
        // Non-owning index of the actor subset of mObjects, keyed by the same live reference.
        // Only scene insertion and removal write here. Animation state is always read live.
        std::unordered_map<const MWWorld::LiveCellRefBase*, Animation*> mActorAnimations;
        SceneUtil::CellObjectIndex<const MWWorld::LiveCellRefBase*, const MWWorld::CellStore*> mObjectsByCell;
        std::size_t mUnloadVisited = 0;
        std::size_t mUnloadRemoved = 0;
        osg::ref_ptr<osg::Group> mRootNode;
        Resource::ResourceSystem* mResourceSystem;
        SceneUtil::UnrefQueue& mUnrefQueue;
        std::shared_ptr<NegativeLightTracker> mNegativeLightTracker;

        void insertBegin(const MWWorld::Ptr& ptr);
        Animation* findAnimation(const MWWorld::LiveCellRefBase* ref) const;

    public:
        Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
            SceneUtil::UnrefQueue& unrefQueue, std::shared_ptr<NegativeLightTracker> negativeLightTracker = {});
        ~Objects();

        /// @param allowLight If false, no lights will be created, and particles systems will be removed.
        void insertModel(const MWWorld::Ptr& ptr, const std::string& model, bool allowLight = true);

        void insertNPC(const MWWorld::Ptr& ptr);
        void insertCreature(const MWWorld::Ptr& ptr, const std::string& model, bool weaponsShields);

        Animation* getAnimation(const MWWorld::Ptr& ptr);
        const Animation* getAnimation(const MWWorld::ConstPtr& ptr) const;

        bool removeObject(const MWWorld::Ptr& ptr);
        ///< \return found?

        void removeCell(const MWWorld::CellStore* store);

        /// Updates containing cell for object rendering data
        void updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur);

        void reportStats(unsigned int frameNumber, osg::Stats& stats) const;

        static OcclusionPlaneCache precacheOcclusionPlanes(Resource::ResourceSystem& resources,
            const MWWorld::ESMStore& store, Loading::Listener& listener, const std::atomic_bool& canceled,
            bool cacheDirectionalArea, bool cacheSupplementalMeshes, const std::filesystem::path& cacheDirectory);
        void setOcclusionPlaneCache(OcclusionPlaneCache cache);
        osg::ref_ptr<SceneUtil::OcclusionPlaneSet> findOcclusionPlanes(
            const VFS::Path::Normalized& model, const osg::Node& node) const;

        void setOcclusionCuller(SceneUtil::OcclusionCuller* culler, bool enablePlaneOccluders, bool enableEarlyPlanes);
        void collectEarlyOccluders(const osg::Node& sceneRoot, EarlyPlaneCollector& collector) const;

    private:
        SceneUtil::OcclusionCuller* mOcclusionCuller = nullptr;
        bool mEnablePlaneOccluders = false;
        bool mEnableEarlyPlanes = false;
        OcclusionPlaneCache mOcclusionPlaneCache;
        std::map<const MWWorld::CellStore*, std::vector<osg::ref_ptr<osg::Node>>> mEarlyPlaneSources;

        void registerEarlyPlaneSource(const MWWorld::Ptr& ptr);
        void unregisterEarlyPlaneSource(const MWWorld::CellStore* cell, const osg::Node* node);

        void operator=(const Objects&);
        Objects(const Objects&);
    };
}
#endif
