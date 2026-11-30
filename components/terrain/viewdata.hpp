#ifndef OPENMW_COMPONENTS_TERRAIN_VIEWDATA_H
#define OPENMW_COMPONENTS_TERRAIN_VIEWDATA_H

#include <deque>
#include <memory>
#include <vector>

#include <osg/Group>
#include <osg/Node>

#include "view.hpp"
#include "streaminglookahead.hpp"

namespace Terrain
{

    class QuadTreeNode;
    struct SceneryView;

    /// Chunk that draws nothing until a cull builds it.
    class PendingChunk : public osg::Group
    {
    public:
        /// Tries the build during cull; true once it has content.
        virtual bool ready(osg::NodeVisitor& nv) = 0;
    };

    struct ViewDataEntry
    {
        ViewDataEntry();

        bool set(QuadTreeNode* node);

        QuadTreeNode* mNode;

        unsigned int mLodFlags;
        osg::ref_ptr<osg::Node> mRenderingNode;
        // Incomplete legacy/preload views must not be retained as arrivals.
        bool mRenderingComplete = true;
        // Camera coverage is complete through prepared resources or the required
        // immediate draw path. This is not itself a graphics-completion receipt.
        // Exact queries and synchronous preload do not certify camera coverage.
        bool mRenderingReadyForCamera = false;
        bool mRenderingSeparateScenery = false;
        bool needsRendering(bool cameraReadiness = false, bool separateScenery = false) const
        {
            return !mRenderingNode || !mRenderingComplete || (cameraReadiness && !mRenderingReadyForCamera)
                || mRenderingSeparateScenery != separateScenery;
        }
        bool mPending;
    };

    struct DrawnChunk
    {
        const QuadTreeNode* mNode;
        osg::ref_ptr<osg::Node> mRenderingNode;
    };

    class ViewData : public View
    {
    public:
        ViewData();
        ~ViewData();

        void add(QuadTreeNode* node);

        void reset() override;

        bool suitableToUse(const osg::Vec4i& activeGrid) const;

        void clear();

        bool contains(const QuadTreeNode* node) const;

        void copyFrom(const ViewData& other);

        unsigned int getNumEntries() const { return mNumEntries; }
        ViewDataEntry& getEntry(unsigned int i) { return mEntries[i]; }

        double getLastUsageTimeStamp() const { return mLastUsageTimeStamp; }
        void setLastUsageTimeStamp(double timeStamp) { mLastUsageTimeStamp = timeStamp; }

        /// Indicates at least one mNode of mEntries has changed.
        /// @note Such changes may necessitate a revalidation of cached mRenderingNodes elsewhere depending
        /// on the parameters that affect the creation of mRenderingNode.
        bool hasChanged() const { return mChanged; }
        void resetChanged() { mChanged = false; }

        bool hasViewPoint() const { return mHasViewPoint; }

        void setViewPoint(const osg::Vec3f& viewPoint);
        const osg::Vec3f& getViewPoint() const { return mViewPoint; }

        void setActiveGrid(const osg::Vec4i& grid)
        {
            if (grid != mActiveGrid)
            {
                keepDrawn();
                mActiveGrid = grid;
                mEntries.clear();
                mNumEntries = 0;
                mNodes.clear();
            }
        }

        unsigned int getWorldUpdateRevision() const { return mWorldUpdateRevision; }
        void setWorldUpdateRevision(int updateRevision) { mWorldUpdateRevision = updateRevision; }

        void buildNodeIndex();

        void removeNodeFromIndex(const QuadTreeNode* node);

        // Prediction belongs to this camera; copyFrom does not import another
        // camera's motion or timing history.
        StreamingLookAhead mStreamingLookAhead;
        // Immutable coverage snapshot: owns selected object graphs between frames
        // and keeps a prepared arrival alive independently of the speculative cache.
        std::shared_ptr<SceneryView> mScenery;
        /// Lists nodes to draw; kept chunks cover pending areas.
        void selectDrawn(std::vector<osg::Node*>& out);

        std::size_t getNumKept() const { return mDrawnIsEntries ? 0 : mDrawn.size(); }

    private:
        void keepDrawn();

        std::vector<DrawnChunk> mDrawn;
        std::vector<DrawnChunk> mNextDrawn;
        bool mDrawnIsEntries = true;
        std::vector<ViewDataEntry> mEntries;
        std::vector<const QuadTreeNode*> mNodes;
        unsigned int mNumEntries;
        double mLastUsageTimeStamp;
        bool mChanged;
        osg::Vec3f mViewPoint;
        bool mHasViewPoint;
        osg::Vec4i mActiveGrid;
        unsigned int mWorldUpdateRevision;
    };

    class ViewDataMap
    {
    public:
        ViewDataMap()
            : mReuseDistance(
                150) // large value should be safe because the visibility of each node is still updated individually for
                     // each camera even if the base view was reused. this value also serves as a threshold for when a
                     // newly loaded LOD gets unloaded again so that if you hover around an LOD transition point the
                     // LODs won't keep loading and unloading all the time.
            , mExpiryDelay(1.f)
            , mWorldUpdateRevision(0)
        {
        }

        ViewData* getViewData(
            osg::Object* viewer, const osg::Vec3f& viewPoint, const osg::Vec4i& activeGrid, bool& needsUpdate);

        ViewData* getCompletedView(const osg::Vec4i& grid) const;
        ViewData* createOrReuseView();
        std::unique_ptr<ViewData> createIndependentView() const;

        void clearUnusedViews(double referenceTime);
        void rebuildViews();

        float getReuseDistance() const { return mReuseDistance; }

    private:
        std::list<ViewData> mViewVector;

        typedef std::map<osg::ref_ptr<osg::Object>, ViewData*> ViewerMap;
        ViewerMap mViewers;

        float mReuseDistance;
        float mExpiryDelay; // time in seconds for unused view to be removed

        unsigned int mWorldUpdateRevision;

        std::deque<ViewData*> mUsedViews;
        std::deque<ViewData*> mUnusedViews;
    };

}

#endif
