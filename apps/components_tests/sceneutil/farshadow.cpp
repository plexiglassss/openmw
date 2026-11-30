#include <components/sceneutil/farshadow.hpp>

#include <gtest/gtest.h>

#include <osg/FrameStamp>
#include <osg/Geode>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/StateSet>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderLeaf>
#include <osgUtil/RenderStage>
#include <osgUtil/StateGraph>

#include <cmath>
#include <numbers>
#include <optional>
#include <set>

namespace
{
    using SceneUtil::FarShadowMap;

    constexpr float sReach = 81920.f;
    constexpr int sSize = 4096;
    // The heights a map without a band covers.
    const osg::Vec2d sLandHeights(FarShadowMap::sLowest, FarShadowMap::sHighest);
    constexpr unsigned int sStatic = 1u << 1;
    constexpr unsigned int sActor = 1u << 2;

    osg::Vec3d sunAt(double elevation, double azimuth)
    {
        // Sunlight travels away from the sun.
        return -osg::Vec3d(
            std::cos(elevation) * std::cos(azimuth), std::cos(elevation) * std::sin(azimuth), std::sin(elevation));
    }

    TEST(FarShadowMapTest, covers_the_region_around_its_centre)
    {
        const osg::Vec3d centre(20480., 150000., 7000.);
        for (const double elevation : { 0.05, 0.3, 1.2 })
        {
            osg::Matrixd view;
            osg::Matrixd projection;
            FarShadowMap::aim(centre, sunAt(elevation, -2.), sReach, sSize, sLandHeights, view, projection);
            for (const double x : { -sReach, sReach })
                for (const double y : { -sReach, sReach })
                    for (const double z : { -2000., 12000. })
                    {
                        const osg::Vec3d point = osg::Vec3d(centre.x() + x, centre.y() + y, z) * view * projection;
                        EXPECT_LE(std::abs(point.x()), 1.) << elevation;
                        EXPECT_LE(std::abs(point.y()), 1.) << elevation;
                        EXPECT_LE(std::abs(point.z()), 1.) << elevation;
                    }
        }
    }

    TEST(FarShadowMapTest, keeps_whole_texels_as_the_centre_moves)
    {
        const osg::Vec3d sun = sunAt(0.2, 0.7);
        osg::Matrixd view;
        osg::Matrixd first;
        osg::Matrixd second;
        FarShadowMap::aim(osg::Vec3d(1000., 2000., 0.), sun, sReach, sSize, sLandHeights, view, first);
        FarShadowMap::aim(osg::Vec3d(4321., -777., 0.), sun, sReach, sSize, sLandHeights, view, second);
        // A world point keeps its texel fraction.
        const osg::Vec3d point(3000., 500., 800.);
        const osg::Vec3d a = point * view * first;
        const osg::Vec3d b = point * view * second;
        for (const double axis : { (a.x() - b.x()) * 0.5 * sSize, (a.y() - b.y()) * 0.5 * sSize })
            EXPECT_NEAR(axis, std::round(axis), 1e-3);
    }

    osg::ref_ptr<osg::Geode> makeQuad(unsigned int mask, float side = 1000.f)
    {
        osg::ref_ptr<osg::Geode> geode = new osg::Geode;
        geode->addDrawable(osg::createTexturedQuadGeometry(
            osg::Vec3(-side / 2, -side / 2, 0), osg::Vec3(side, 0, 0), osg::Vec3(0, side, 0)));
        geode->setNodeMask(mask);
        return geode;
    }

    void collect(const osgUtil::RenderBin& bin, std::set<const osg::Drawable*>& out)
    {
        for (const osgUtil::StateGraph* graph : bin.getStateGraphList())
            for (const osgUtil::RenderLeaf* leaf : graph->_leaves)
                out.insert(leaf->getDrawable());
        for (const auto& [number, child] : bin.getRenderBinList())
            collect(*child, out);
    }

    class FarShadowMapCull : public testing::Test
    {
    protected:
        FarShadowMap mMap;
        osg::ref_ptr<osg::Group> mScene = new osg::Group;
        osg::ref_ptr<osg::StateSet> mCasting = new osg::StateSet;
        osg::ref_ptr<osg::StateSet> mBin = new osg::StateSet;
        std::set<const osg::Drawable*> mDrawn;
        unsigned int mRevision = 0;
        unsigned int mFrame = 0;
        osg::Vec3d mEye{ 0., -2000., 500. };
        /// The whole map's box the last tile carried.
        osg::Matrixd mProjection;

        FarShadowMapCull()
        {
            mMap.configure({ .mMapSize = sSize, .mReach = sReach });
            mMap.setCasterScene(mScene, sStatic);
            mMap.setChangeProbe([this] { return mRevision; });
        }

        /// The tile one frame draws, or none.
        std::optional<int> cull(const osg::Vec3d& sun, double time = 0.)
        {
            ++mFrame;
            osg::ref_ptr<osgUtil::CullVisitor> cull = new osgUtil::CullVisitor;
            cull->setTraversalNumber(mFrame);
            osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
            stamp->setReferenceTime(time);
            cull->setFrameStamp(stamp);
            cull->setStateGraph(new osgUtil::StateGraph);
            osg::ref_ptr<osgUtil::RenderStage> stage = new osgUtil::RenderStage;
            cull->setRenderStage(stage);
            cull->pushViewport(new osg::Viewport(0, 0, 64, 64));
            cull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60., 1., 1., 100000.)));
            cull->pushModelViewMatrix(
                new osg::RefMatrix(osg::Matrixd::lookAt(mEye, osg::Vec3d(0, 0, 0), osg::Vec3d(0, 0, 1))),
                osg::Transform::ABSOLUTE_RF);
            mMap.cull(*cull, sun, *mCasting, *mBin);
            // One frame culls the camera once.
            mMap.cull(*cull, sun, *mCasting, *mBin);
            if (stage->getPreRenderList().empty())
                return std::nullopt;
            EXPECT_EQ(stage->getPreRenderList().size(), 1u);
            const osgUtil::RenderStage& drawn = *stage->getPreRenderList().front().second;
            collect(drawn, mDrawn);
            int tile = -1;
            EXPECT_TRUE(drawn.getCamera()->getUserValue(SceneUtil::sFarTileTag, tile));
            EXPECT_TRUE(drawn.getCamera()->getUserValue(SceneUtil::sFarProjectionTag, mProjection));
            return tile;
        }

        /// The first frame draws the whole map.
        void settle(const osg::Vec3d& sun) { EXPECT_EQ(cull(sun), FarShadowMap::sWhole); }

        /// Frames enough to draw every tile.
        void tiles(const osg::Vec3d& sun)
        {
            for (int tile = 0; tile < FarShadowMap::sTiles * FarShadowMap::sTiles; ++tile)
                EXPECT_EQ(cull(sun), tile);
        }
    };

    TEST_F(FarShadowMapCull, refreshes_the_whole_map)
    {
        const osg::Vec3d sun = sunAt(0.3, 0.);
        settle(sun);
        const unsigned int required = mMap.refresh();
        EXPECT_GT(required, mMap.cycle());
        ASSERT_EQ(cull(sun), FarShadowMap::sWhole);
        EXPECT_EQ(mMap.cycle(), required);
        // A dropped whole map draws whole again.
        mMap.discardFrame(mFrame);
        EXPECT_EQ(cull(sun), FarShadowMap::sWhole);
        EXPECT_EQ(mMap.cycle(), required);
        EXPECT_FALSE(cull(sun));
    }

    TEST_F(FarShadowMapCull, draws_every_tile_at_once_after_a_jump)
    {
        const osg::Vec3d sun = sunAt(0.3, 0.);
        settle(sun);
        // Walking past the recentre share draws a tile a frame.
        mEye.x() += sReach / 12.;
        EXPECT_EQ(cull(sun), 0);
        mEye.x() += 2000.;
        EXPECT_EQ(cull(sun), 1);
        // A jump mid refresh starts a whole one.
        const unsigned int walked = mMap.cycle();
        mEye.y() += sReach / 2.;
        EXPECT_EQ(cull(sun), FarShadowMap::sWhole);
        EXPECT_EQ(mMap.cycle(), walked + 1);
        EXPECT_FALSE(cull(sun));
        osg::Matrixd view;
        osg::Matrixd expected;
        FarShadowMap::aim(mEye, sun, sReach, sSize, sLandHeights, view, expected);
        EXPECT_NEAR(mProjection(3, 0), expected(3, 0), 1e-6 * std::abs(expected(0, 0)));
        EXPECT_NEAR(mProjection(3, 1), expected(3, 1), 1e-6 * std::abs(expected(1, 1)));
        // A short teleport inside the jump share draws tiles.
        mEye.y() += sReach / 5.;
        tiles(sun);
    }

    TEST_F(FarShadowMapCull, keeps_small_casters_in_a_whole_map)
    {
        const osg::ref_ptr<osg::Geode> small = makeQuad(sStatic, 30.f);
        mScene->addChild(small);
        const osg::Vec3d sun = sunAt(0.3, 0.);
        settle(sun);
        EXPECT_EQ(mDrawn.count(small->getDrawable(0)), 1u);
        mDrawn.clear();
        mEye.x() += sReach / 12.;
        tiles(sun);
        EXPECT_EQ(mDrawn.count(small->getDrawable(0)), 1u);
    }

    TEST_F(FarShadowMapCull, draws_only_the_caster_mask)
    {
        const osg::ref_ptr<osg::Geode> still = makeQuad(sStatic);
        const osg::ref_ptr<osg::Geode> actor = makeQuad(sActor);
        const osg::ref_ptr<osg::Geode> both = makeQuad(sStatic | sActor);
        for (osg::Geode* geode : { still.get(), actor.get(), both.get() })
            mScene->addChild(geode);
        settle(sunAt(0.3, 0.));
        EXPECT_EQ(mDrawn.count(still->getDrawable(0)), 1u);
        EXPECT_EQ(mDrawn.count(both->getDrawable(0)), 1u);
        EXPECT_EQ(mDrawn.count(actor->getDrawable(0)), 0u);
    }

    TEST_F(FarShadowMapCull, redraws_once_the_sun_passes_the_step)
    {
        constexpr double degree = std::numbers::pi / 180.;
        settle(sunAt(0.3, 0.));
        EXPECT_EQ(cull(sunAt(0.3, 0.)), std::nullopt);
        EXPECT_EQ(cull(sunAt(0.3 + 0.015 * degree, 0.)), std::nullopt);
        // The step counts from the drawn sun.
        EXPECT_EQ(cull(sunAt(0.3 + 0.025 * degree, 0.)), 0);
    }

    TEST_F(FarShadowMapCull, waits_out_the_gap)
    {
        constexpr double degree = std::numbers::pi / 180.;
        mMap.configure({ .mMapSize = sSize, .mReach = sReach, .mGap = 2. });
        EXPECT_EQ(cull(sunAt(0.3, 0.), 1.), FarShadowMap::sWhole);
        // A sun step before the gap ends waits.
        EXPECT_EQ(cull(sunAt(0.3 + 0.03 * degree, 0.), 2.5), std::nullopt);
        EXPECT_EQ(cull(sunAt(0.3 + 0.03 * degree, 0.), 3.), 0);
    }

    TEST_F(FarShadowMapCull, counts_the_gap_from_the_last_tile)
    {
        constexpr double degree = std::numbers::pi / 180.;
        mMap.configure({ .mMapSize = sSize, .mReach = sReach, .mGap = 2. });
        settle(sunAt(0.3, 0.));
        const osg::Vec3d sun = sunAt(0.3 + 0.03 * degree, 0.);
        constexpr int last = FarShadowMap::sTiles * FarShadowMap::sTiles - 1;
        for (int tile = 0; tile <= last; ++tile)
            EXPECT_EQ(cull(sun, 3. + tile), tile);
        const osg::Vec3d next = sunAt(0.3 + 0.06 * degree, 0.);
        EXPECT_EQ(cull(next, 4. + last), std::nullopt);
        EXPECT_EQ(cull(next, 5. + last), 0);
    }

    TEST_F(FarShadowMapCull, redraws_when_the_player_moves_far)
    {
        settle(sunAt(0.3, 0.));
        mEye.x() += sReach / 32.;
        EXPECT_EQ(cull(sunAt(0.3, 0.)), std::nullopt);
        mEye.x() += sReach / 16.;
        EXPECT_EQ(cull(sunAt(0.3, 0.)), 0);
    }

    TEST_F(FarShadowMapCull, keeps_ten_cell_texels_at_longer_views)
    {
        const osg::Vec3d sun = sunAt(0.3, 0.);
        mMap.setReach(4.f * sReach);
        EXPECT_EQ(cull(sun), FarShadowMap::sWhole);
        osg::Matrixd view;
        osg::Matrixd expected;
        FarShadowMap::aim(mEye, sun, sReach, sSize, sLandHeights, view, expected);
        EXPECT_NEAR(mProjection(0, 0), expected(0, 0), 1e-6 * expected(0, 0));
        EXPECT_NEAR(mProjection(1, 1), expected(1, 1), 1e-6 * std::abs(expected(1, 1)));
    }

    TEST_F(FarShadowMapCull, lets_new_casters_upload_first)
    {
        settle(sunAt(0.3, 0.));
        ++mRevision;
        EXPECT_EQ(cull(sunAt(0.3, 0.), 10.), std::nullopt);
        EXPECT_EQ(cull(sunAt(0.3, 0.), 10.3), std::nullopt);
        EXPECT_EQ(cull(sunAt(0.3, 0.), 10.6), 0);
    }

    TEST_F(FarShadowMapCull, redraws_the_gi_map_on_its_events_alone)
    {
        constexpr double degree = std::numbers::pi / 180.;
        mMap.configure({ .mMapSize = 2048,
            .mReach = 6144.f,
            .mSunStep = 0.5 * degree,
            .mRecentre = 1. / 8.,
            .mBelow = 3072.f,
            .mAbove = 6144.f });
        settle(sunAt(0.3, 0.));
        const unsigned int drawn = mMap.cycle();
        // A smaller turn and a shorter walk keep the map.
        EXPECT_EQ(cull(sunAt(0.3 + 0.4 * degree, 0.)), std::nullopt);
        mEye.x() += 700.;
        EXPECT_EQ(cull(sunAt(0.3 + 0.4 * degree, 0.)), std::nullopt);
        EXPECT_EQ(mMap.cycle(), drawn);
        // Half a degree from the drawn sun redraws.
        EXPECT_EQ(cull(sunAt(0.3 + 0.6 * degree, 0.)), 0);
        EXPECT_EQ(mMap.cycle(), drawn + 1);
        for (int tile = 1; tile < FarShadowMap::sTiles * FarShadowMap::sTiles; ++tile)
            EXPECT_EQ(cull(sunAt(0.3 + 0.6 * degree, 0.)), tile);
        // So does an eighth of the reach from its centre.
        mEye.y() += 700.;
        EXPECT_EQ(cull(sunAt(0.3 + 0.6 * degree, 0.)), std::nullopt);
        mEye.y() += 100.;
        EXPECT_EQ(cull(sunAt(0.3 + 0.6 * degree, 0.)), 0);
        EXPECT_EQ(mMap.cycle(), drawn + 2);
        // The box spans heights round the eye.
        osg::Matrixd view;
        osg::Matrixd expected;
        FarShadowMap::aim(mEye, sunAt(0.3 + 0.6 * degree, 0.), 6144.f, 2048,
            osg::Vec2d(mEye.z() - 3072., mEye.z() + 6144.), view, expected);
        EXPECT_NEAR(mProjection(1, 1), expected(1, 1), 1e-6 * std::abs(expected(1, 1)));
    }

    TEST_F(FarShadowMapCull, draws_a_dropped_tile_again)
    {
        constexpr int last = FarShadowMap::sTiles * FarShadowMap::sTiles - 1;
        const osg::Vec3d sun = sunAt(0.3, 0.);
        settle(sun);
        mEye.x() += sReach / 12.;
        EXPECT_EQ(cull(sun), 0);
        EXPECT_EQ(cull(sun), 1);
        mMap.discardFrame(mFrame);
        for (int tile = 1; tile <= last; ++tile)
            EXPECT_EQ(cull(sun), tile);
        // The last tile's loss reopens the refresh.
        mMap.discardFrame(mFrame);
        EXPECT_EQ(cull(sun), last);
        EXPECT_EQ(cull(sun), std::nullopt);
    }
}
