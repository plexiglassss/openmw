#include "viewdata.hpp"

#include "quadtreenode.hpp"

#include <algorithm>
#include <cmath>

namespace Terrain
{

    ViewData::ViewData()
        : mNumEntries(0)
        , mLastUsageTimeStamp(0.0)
        , mChanged(false)
        , mHasViewPoint(false)
        , mWorldUpdateRevision(0)
    {
    }

    ViewData::~ViewData() {}

    void ViewData::copyFrom(const ViewData& other)
    {
        keepDrawn();
        mNumEntries = other.mNumEntries;
        mEntries = other.mEntries;
        mChanged = other.mChanged;
        mHasViewPoint = other.mHasViewPoint;
        mViewPoint = other.mViewPoint;
        mActiveGrid = other.mActiveGrid;
        mWorldUpdateRevision = other.mWorldUpdateRevision;
        mNodes = other.mNodes;
        mScenery = other.mScenery;
    }

    void ViewData::add(QuadTreeNode* node)
    {
        unsigned int index = mNumEntries++;

        if (index + 1 > mEntries.size())
            mEntries.resize(index + 1);

        ViewDataEntry& entry = mEntries[index];
        if (entry.set(node))
        {
            mChanged = true;
            mNodes.clear();
        }
    }

    void ViewData::setViewPoint(const osg::Vec3f& viewPoint)
    {
        mViewPoint = viewPoint;
        mHasViewPoint = true;
    }

    // NOTE: As a performance optimisation, we cache mRenderingNodes from previous frames here.
    // If this cache becomes invalid (e.g. through mWorldUpdateRevision), we need to use clear() instead of reset().
    void ViewData::reset()
    {
        keepDrawn();
        // clear any unused entries
        for (unsigned int i = mNumEntries; i < mEntries.size(); ++i)
            mEntries[i].set(nullptr);

        // reset index for next frame
        mNumEntries = 0;
        mChanged = false;
        mNodes.clear();
    }

    void ViewData::clear()
    {
        for (unsigned int i = 0; i < mEntries.size(); ++i)
            mEntries[i].set(nullptr);
        mNumEntries = 0;
        mLastUsageTimeStamp = 0;
        mChanged = false;
        mHasViewPoint = false;
        mNodes.clear();
        mStreamingLookAhead = {};
        mScenery.reset();
        mDrawn.clear();
        mDrawnIsEntries = true;
    }

    bool ViewData::suitableToUse(const osg::Vec4i& activeGrid) const
    {
        return hasViewPoint() && activeGrid == mActiveGrid && getNumEntries();
    }

    bool ViewData::contains(const QuadTreeNode* node) const
    {
        return std::binary_search(mNodes.begin(), mNodes.end(), node);
    }

    void ViewData::buildNodeIndex()
    {
        if (!mNodes.empty())
            return;

        mNodes.reserve(mNumEntries);
        for (std::size_t i = 0; i < mNumEntries; ++i)
            if (const QuadTreeNode* node = mEntries[i].mNode)
                mNodes.push_back(node);

        std::sort(mNodes.begin(), mNodes.end());
    }

    void ViewData::removeNodeFromIndex(const QuadTreeNode* node)
    {
        const auto it = std::lower_bound(mNodes.begin(), mNodes.end(), node);
        if (it == mNodes.end() || *it != node)
            return;
        mNodes.erase(it);
    }

    void ViewData::keepDrawn()
    {
        if (!mDrawnIsEntries)
            return;
        mDrawn.clear();
        for (unsigned int i = 0; i < mNumEntries; ++i)
            if (mEntries[i].mRenderingNode != nullptr && !mEntries[i].mPending)
                mDrawn.push_back({ mEntries[i].mNode, mEntries[i].mRenderingNode });
        mDrawnIsEntries = false;
    }

    namespace
    {
        bool overlaps(const QuadTreeNode& a, const QuadTreeNode& b)
        {
            const float reach = a.getSize() + b.getSize();
            const osg::Vec2f d = a.getCenter() - b.getCenter();
            return std::abs(d.x()) * 2 < reach && std::abs(d.y()) * 2 < reach;
        }
    }

    void ViewData::selectDrawn(std::vector<osg::Node*>& out)
    {
        bool pending = false;
        for (unsigned int i = 0; i < mNumEntries && !pending; ++i)
            pending = mEntries[i].mPending;
        if (!pending)
        {
            // The replacement draws, so kept chunks are released.
            mDrawn.clear();
            mDrawnIsEntries = true;
            for (unsigned int i = 0; i < mNumEntries; ++i)
                out.push_back(mEntries[i].mRenderingNode);
            return;
        }

        // Quadtree nodes either nest or are disjoint.
        mNextDrawn.clear();
        if (!mDrawnIsEntries)
            for (DrawnChunk& old : mDrawn)
                for (unsigned int i = 0; i < mNumEntries; ++i)
                    if (mEntries[i].mPending && old.mNode != nullptr && overlaps(*old.mNode, *mEntries[i].mNode))
                    {
                        mNextDrawn.push_back(old);
                        break;
                    }
        for (const DrawnChunk& old : mNextDrawn)
            out.push_back(old.mRenderingNode);
        const std::size_t kept = mNextDrawn.size();
        for (unsigned int i = 0; i < mNumEntries; ++i)
        {
            const ViewDataEntry& entry = mEntries[i];
            if (entry.mPending)
                continue;
            bool covered = false;
            for (std::size_t j = 0; j < kept && !covered; ++j)
                covered = overlaps(*mNextDrawn[j].mNode, *entry.mNode);
            if (covered)
                continue;
            out.push_back(entry.mRenderingNode);
            mNextDrawn.push_back({ entry.mNode, entry.mRenderingNode });
        }
        mDrawn.swap(mNextDrawn);
        mNextDrawn.clear();
        mDrawnIsEntries = false;
    }

    ViewDataEntry::ViewDataEntry()
        : mNode(nullptr)
        , mLodFlags(0)
        , mPending(false)
    {
    }

    bool ViewDataEntry::set(QuadTreeNode* node)
    {
        if (node == mNode)
            return false;
        else
        {
            mNode = node;
            // clear cached data
            mRenderingNode = nullptr;
            mRenderingComplete = true;
            mRenderingReadyForCamera = false;
            mRenderingSeparateScenery = false;
            mPending = false;
            return true;
        }
    }

    ViewData* ViewDataMap::getViewData(
        osg::Object* viewer, const osg::Vec3f& viewPoint, const osg::Vec4i& activeGrid, bool& needsUpdate)
    {
        ViewerMap::const_iterator found = mViewers.find(viewer);
        ViewData* vd = nullptr;
        if (found == mViewers.end())
        {
            vd = createOrReuseView();
            mViewers[viewer] = vd;
        }
        else
            vd = found->second;
        needsUpdate = false;

        if (!(vd->suitableToUse(activeGrid)
                && (vd->getViewPoint() - viewPoint).length2() < mReuseDistance * mReuseDistance
                && vd->getWorldUpdateRevision() >= mWorldUpdateRevision))
        {
            float shortestDist = viewer ? mReuseDistance * mReuseDistance : std::numeric_limits<float>::max();
            const ViewData* mostSuitableView = nullptr;
            for (const ViewData* other : mUsedViews)
            {
                if (other->suitableToUse(activeGrid) && other->getWorldUpdateRevision() >= mWorldUpdateRevision)
                {
                    float dist = (viewPoint - other->getViewPoint()).length2();
                    if (dist < shortestDist)
                    {
                        shortestDist = dist;
                        mostSuitableView = other;
                    }
                }
            }
            if (mostSuitableView && mostSuitableView != vd)
            {
                vd->copyFrom(*mostSuitableView);
                return vd;
            }
            else if (!mostSuitableView)
            {
                if (vd->getWorldUpdateRevision() != mWorldUpdateRevision)
                {
                    vd->setWorldUpdateRevision(mWorldUpdateRevision);
                    vd->clear();
                }
                vd->setViewPoint(viewPoint);
                vd->setActiveGrid(activeGrid);
                needsUpdate = true;
            }
        }
        return vd;
    }

    ViewData* ViewDataMap::getCompletedView(const osg::Vec4i& grid) const
    {
        ViewData* latest = nullptr;
        for (const auto& [camera, view] : mViewers)
            if (camera && view->suitableToUse(grid) && view->getWorldUpdateRevision() == mWorldUpdateRevision
                && (!latest || view->getLastUsageTimeStamp() > latest->getLastUsageTimeStamp()))
                latest = view;
        return latest;
    }

    ViewData* ViewDataMap::createOrReuseView()
    {
        ViewData* vd = nullptr;
        if (mUnusedViews.size())
        {
            vd = mUnusedViews.front();
            mUnusedViews.pop_front();
        }
        else
        {
            mViewVector.emplace_back();
            vd = &mViewVector.back();
        }
        mUsedViews.push_back(vd);
        vd->setWorldUpdateRevision(mWorldUpdateRevision);
        return vd;
    }

    std::unique_ptr<ViewData> ViewDataMap::createIndependentView() const
    {
        auto vd = std::make_unique<ViewData>();
        vd->setWorldUpdateRevision(mWorldUpdateRevision);
        return vd;
    }

    void ViewDataMap::clearUnusedViews(double referenceTime)
    {
        for (ViewerMap::iterator it = mViewers.begin(); it != mViewers.end();)
        {
            if (it->second->getLastUsageTimeStamp() + mExpiryDelay < referenceTime)
                mViewers.erase(it++);
            else
                ++it;
        }
        for (std::deque<ViewData*>::iterator it = mUsedViews.begin(); it != mUsedViews.end();)
        {
            if ((*it)->getLastUsageTimeStamp() + mExpiryDelay < referenceTime)
            {
                (*it)->clear();
                mUnusedViews.push_back(*it);
                it = mUsedViews.erase(it);
            }
            else
                ++it;
        }
    }

    void ViewDataMap::rebuildViews()
    {
        ++mWorldUpdateRevision;
    }

}
