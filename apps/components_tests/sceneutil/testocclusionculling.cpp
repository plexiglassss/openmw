#include <components/sceneutil/occlusionculling.hpp>
#include <gtest/gtest.h>
#include <osg/ref_ptr>
#include <limits>

namespace
{
    const std::vector<osg::Vec3f> square{ { -2, -2, -2 }, { -2, 2, -2 }, { 2, 2, -2 }, { 2, -2, -2 } };
    const std::vector<unsigned int> indices{ 0, 1, 2, 0, 2, 3 };
    const osg::BoundingBox back(-.3f, -.3f, -8.2f, .3f, .3f, -8.f);
    const osg::BoundingBox front(-.3f, -.3f, -1.5f, .3f, .3f, -1.3f);
    const auto view = osg::Matrixd::identity();
    const auto projection = osg::Matrixd::perspective(90., 1., 1., 100.);

    TEST(OcclusionCulling, RasterizationAndFrameReset)
    {
        if (!SceneUtil::OcclusionCuller::isSupported())
            GTEST_SKIP() << "MOC not built for this architecture";
        osg::ref_ptr<SceneUtil::OcclusionCuller> culler = new SceneUtil::OcclusionCuller(128, 64);
        culler->beginFrame(view, projection);
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->rasterizeOccluder(square, indices);
        EXPECT_FALSE(culler->testVisibleAABB(back));
        EXPECT_TRUE(culler->testVisibleAABB(front));
        culler->endFrame();
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->beginFrame(view, projection);
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->endFrame();
    }

    TEST(OcclusionCulling, InvalidProjectionWireframeAndGeometryFailOpen)
    {
        if (!SceneUtil::OcclusionCuller::isSupported())
            GTEST_SKIP();
        osg::ref_ptr<SceneUtil::OcclusionCuller> culler = new SceneUtil::OcclusionCuller(128, 64);
        culler->beginFrame(view, osg::Matrixd::ortho(-2., 2., -2., 2., 1., 100.));
        culler->rasterizeOccluder(square, indices);
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->setWireframe(true);
        culler->beginFrame(view, projection);
        culler->rasterizeOccluder(square, indices);
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->setWireframe(false);
        culler->beginFrame(view, projection);
        culler->rasterizeOccluder(square, { 0, 1, 999 });
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->rasterizeOccluder(square, indices);
        const auto inf = std::numeric_limits<float>::infinity();
        EXPECT_TRUE(culler->testVisibleAABB(osg::BoundingBox(-.3f, -.3f, -inf, .3f, .3f, -8.f)));
        culler->endFrame();
    }

    TEST(OcclusionCulling, AsyncTerrainMergesAndClearsBeforeNextFrame)
    {
        if (!SceneUtil::OcclusionCuller::isSupported())
            GTEST_SKIP();
        osg::ref_ptr<SceneUtil::OcclusionCuller> culler = new SceneUtil::OcclusionCuller(128, 64);
        ASSERT_TRUE(culler->enableAsyncTerrain());
        culler->beginFrame(view, projection);
        ASSERT_TRUE(culler->beginAsyncTerrain([](auto*& positions, auto*& triangles) {
            positions = &square;
            triangles = &indices;
            return true;
        }));
        EXPECT_FALSE(culler->testVisibleAABB(back));
        EXPECT_TRUE(culler->testVisibleAABB(front));
        culler->beginFrame(view, projection);
        EXPECT_TRUE(culler->testVisibleAABB(back));
        culler->endFrame();
    }
}
