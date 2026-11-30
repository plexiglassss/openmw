#include <components/sceneutil/cullsafeboundsvisitor.hpp>

#include <gtest/gtest.h>

#include <osg/MatrixTransform>
#include <osg/PrimitiveSet>

#include <vector>

namespace
{
    osg::ref_ptr<osg::Geometry> makeGeometry()
    {
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back({ 0.f, 0.f, 0.f });
        vertices->push_back({ 1.f, 2.f, 3.f });
        vertices->push_back({ -4.f, 5.f, 6.f });
        vertices->push_back({ 9.f, 9.f, 9.f });
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(vertices);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
        return geometry;
    }

    osg::BoundingBox visitBounds(osg::Node& node, SceneUtil::GeometryBoundCache* cache)
    {
        SceneUtil::CullSafeBoundsVisitor visitor;
        visitor.mCache = cache;
        node.accept(visitor);
        return visitor.mBoundingBox;
    }

    void expectSameBox(const osg::BoundingBox& actual, const osg::BoundingBox& expected)
    {
        EXPECT_EQ(actual._min, expected._min);
        EXPECT_EQ(actual._max, expected._max);
    }

    struct CountingGeometry : osg::Geometry
    {
        osg::BoundingBox computeBoundingBox() const override
        {
            ++mCalls;
            return osg::Geometry::computeBoundingBox();
        }

        mutable int mCalls = 0;
    };

    TEST(CullSafeBoundsVisitorTest, CachedBoundsMatchComputed)
    {
        SceneUtil::GeometryBoundCache cache;
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform(osg::Matrix::translate(1.f, 2.f, 3.f));
        root->addChild(makeGeometry());
        const osg::BoundingBox expected = visitBounds(*root, nullptr);
        expectSameBox(visitBounds(*root, &cache), expected);
        expectSameBox(visitBounds(*root, &cache), expected);
        EXPECT_EQ(expected.xMin(), -3.f);
        EXPECT_EQ(expected.zMax(), 9.f);
    }

    TEST(CullSafeBoundsVisitorTest, CacheFollowsGeometryChanges)
    {
        SceneUtil::GeometryBoundCache cache;
        osg::ref_ptr<osg::Geometry> geometry = makeGeometry();
        expectSameBox(cache.getBound(*geometry), geometry->computeBoundingBox());

        auto& vertices = static_cast<osg::Vec3Array&>(*geometry->getVertexArray());
        vertices[0] = { -8.f, 0.f, 0.f };
        // Edits count once the array is dirtied
        EXPECT_EQ(cache.getBound(*geometry).xMin(), -4.f);
        vertices.dirty();
        EXPECT_EQ(cache.getBound(*geometry).xMin(), -8.f);

        static_cast<osg::DrawArrays&>(*geometry->getPrimitiveSet(0)).setFirst(1);
        EXPECT_EQ(cache.getBound(*geometry).xMax(), 9.f);

        osg::ref_ptr<osg::DrawElementsUShort> elements = new osg::DrawElementsUShort(GL_POINTS);
        elements->push_back(1);
        geometry->setPrimitiveSet(0, elements);
        expectSameBox(cache.getBound(*geometry), osg::BoundingBox(1.f, 2.f, 3.f, 1.f, 2.f, 3.f));

        osg::ref_ptr<osg::Vec3Array> moved = new osg::Vec3Array(2);
        (*moved)[1] = { 7.f, 7.f, 7.f };
        geometry->setVertexArray(moved);
        expectSameBox(cache.getBound(*geometry), osg::BoundingBox(7.f, 7.f, 7.f, 7.f, 7.f, 7.f));
    }

    TEST(CullSafeBoundsVisitorTest, SubclassesSkipTheCache)
    {
        SceneUtil::GeometryBoundCache cache;
        osg::ref_ptr<CountingGeometry> geometry = new CountingGeometry;
        geometry->setVertexArray(makeGeometry()->getVertexArray());
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
        visitBounds(*geometry, &cache);
        visitBounds(*geometry, &cache);
        EXPECT_EQ(geometry->mCalls, 2);
    }

    TEST(CullSafeBoundsVisitorTest, CacheSurvivesSweeps)
    {
        SceneUtil::GeometryBoundCache cache;
        std::vector<osg::ref_ptr<osg::Geometry>> geometries;
        for (int i = 0; i < 3000; ++i)
        {
            geometries.push_back(makeGeometry());
            cache.getBound(*geometries.back());
        }
        for (const osg::ref_ptr<osg::Geometry>& geometry : geometries)
            expectSameBox(cache.getBound(*geometry), geometry->computeBoundingBox());
    }
}
