#ifndef OPENMW_COMPONENTS_SCENEUTIL_CULLSAFEBOUNDSVISITOR_H
#define OPENMW_COMPONENTS_SCENEUTIL_CULLSAFEBOUNDSVISITOR_H

#include <algorithm>
#include <mutex>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include <osg/BoundingBox>
#include <osg/Matrix>
#include <osg/NodeVisitor>
#include <osg/observer_ptr>

#include <osg/Drawable>
#include <osg/Geometry>
#include <osg/Transform>

namespace SceneUtil
{
    // Geometry boxes, kept until vertices or primitives change
    class GeometryBoundCache
    {
    public:
        osg::BoundingBox getBound(osg::Geometry& geometry)
        {
            if (!canCache(geometry))
                return geometry.computeBoundingBox();

            std::lock_guard<std::mutex> lock(mMutex);
            Entry& entry = mEntries[&geometry];
            if (!entry.matches(geometry))
                entry.store(geometry);
            entry.mEpoch = mEpoch;
            const osg::BoundingBox box = entry.mBox;
            if (mEntries.size() > mSweepSize)
            {
                std::erase_if(mEntries, [this](const auto& item) { return item.second.mEpoch != mEpoch; });
                ++mEpoch;
                mSweepSize = std::max<std::size_t>(1024, 2 * mEntries.size());
            }
            return box;
        }

    private:
        // DrawArrays moves its range without bumping the count
        static GLint firstVertex(const osg::PrimitiveSet& set)
        {
            if (set.getType() == osg::PrimitiveSet::DrawArraysPrimitiveType)
                return static_cast<const osg::DrawArrays&>(set).getFirst();
            return 0;
        }

        static bool canCache(const osg::Geometry& geometry)
        {
            if (geometry.getVertexArray() == nullptr || geometry.containsDeprecatedData())
                return false;
            for (const osg::ref_ptr<osg::PrimitiveSet>& set : geometry.getPrimitiveSetList())
            {
                if (set == nullptr)
                    return false;
                switch (set->getType())
                {
                    case osg::PrimitiveSet::DrawArraysPrimitiveType:
                    case osg::PrimitiveSet::DrawElementsUBytePrimitiveType:
                    case osg::PrimitiveSet::DrawElementsUShortPrimitiveType:
                    case osg::PrimitiveSet::DrawElementsUIntPrimitiveType:
                        break;
                    default:
                        return false;
                }
            }
            return true;
        }

        struct Primitives
        {
            osg::observer_ptr<osg::PrimitiveSet> mSet;
            unsigned int mModified = 0;
            unsigned int mCount = 0;
            GLint mFirst = 0;
        };

        struct Entry
        {
            osg::observer_ptr<osg::Geometry> mGeometry;
            osg::observer_ptr<osg::Array> mVertices;
            unsigned int mModified = 0;
            std::vector<Primitives> mPrimitives;
            osg::BoundingBox mBox;
            unsigned int mEpoch = 0;

            bool matches(osg::Geometry& geometry) const
            {
                osg::ref_ptr<osg::Geometry> owner;
                osg::ref_ptr<osg::Array> vertices;
                if (!mGeometry.lock(owner) || owner != &geometry || !mVertices.lock(vertices)
                    || vertices != geometry.getVertexArray() || vertices->getModifiedCount() != mModified)
                    return false;
                const osg::Geometry::PrimitiveSetList& sets = geometry.getPrimitiveSetList();
                if (sets.size() != mPrimitives.size())
                    return false;
                for (std::size_t i = 0; i < sets.size(); ++i)
                {
                    const Primitives& cached = mPrimitives[i];
                    osg::ref_ptr<osg::PrimitiveSet> set;
                    if (!cached.mSet.lock(set) || set != sets[i] || set->getModifiedCount() != cached.mModified
                        || set->getNumIndices() != cached.mCount || firstVertex(*set) != cached.mFirst)
                        return false;
                }
                return true;
            }

            void store(osg::Geometry& geometry)
            {
                mGeometry = &geometry;
                mVertices = geometry.getVertexArray();
                mModified = geometry.getVertexArray()->getModifiedCount();
                mPrimitives.clear();
                for (const osg::ref_ptr<osg::PrimitiveSet>& set : geometry.getPrimitiveSetList())
                    mPrimitives.push_back(
                        { set.get(), set->getModifiedCount(), set->getNumIndices(), firstVertex(*set) });
                mBox = geometry.computeBoundingBox();
            }
        };

        std::mutex mMutex;
        std::unordered_map<const osg::Geometry*, Entry> mEntries;
        std::size_t mSweepSize = 1024;
        unsigned int mEpoch = 0;
    };

    // Computes bounding box of a node without dirtying it or any of its children
    struct CullSafeBoundsVisitor : osg::NodeVisitor
    {
        CullSafeBoundsVisitor(osg::NodeVisitor::TraversalMode traversalMode = TRAVERSE_ALL_CHILDREN)
            : osg::NodeVisitor(traversalMode)
        {
        }

        void reset() override
        {
            mMatrixStack.clear();
            mBoundingBox.init();
        }

        void apply(osg::Drawable& drawable) override
        {
            osg::BoundingBox bbox = drawable.getInitialBound();
            if (mCache != nullptr && typeid(drawable) == typeid(osg::Geometry))
                bbox.expandBy(mCache->getBound(static_cast<osg::Geometry&>(drawable)));
            else
                bbox.expandBy(drawable.computeBoundingBox());
            applyBoundingBox(bbox);
        }

        void apply(osg::Transform& transform) override
        {
            osg::Matrix matrix;
            if (!mMatrixStack.empty())
                matrix = mMatrixStack.back();

            transform.computeLocalToWorldMatrix(matrix, this);

            mMatrixStack.push_back(matrix);
            traverse(transform);
            mMatrixStack.pop_back();
        }

        void applyBoundingBox(const osg::BoundingBox& bbox)
        {
            if (mMatrixStack.empty())
            {
                mBoundingBox.expandBy(bbox);
            }
            else if (bbox.valid())
            {
                for (int i = 0; i < 8; ++i)
                    mBoundingBox.expandBy(bbox.corner(i) * mMatrixStack.back());
            }
        }

        osg::BoundingBox mBoundingBox;
        std::vector<osg::Matrix> mMatrixStack;
        GeometryBoundCache* mCache = nullptr;
    };
}
#endif // OPENMW_COMPONENTS_SCENEUTIL_CULLSAFEBOUNDSVISITOR_H
