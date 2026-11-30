#include <components/esm3/loadligh.hpp>
#include <components/sceneutil/lightcommon.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>

#include <gtest/gtest.h>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/MatrixTransform>
#include <osg/PositionAttitudeTransform>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace
{
    /// A light at its fixture's origin.
    struct Fixture
    {
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<SceneUtil::LightSource> mLight = new SceneUtil::LightSource;

        Fixture() { mRoot->addChild(mLight); }

        /// A flat ring around the z axis.
        void addRing(float inner, float outer, float z)
        {
            osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
            constexpr int sides = 24;
            for (int side = 0; side < sides; ++side)
            {
                const float from = osg::PIf * 2.f * side / sides;
                const float to = osg::PIf * 2.f * (side + 1) / sides;
                const osg::Vec3f a(std::cos(from), std::sin(from), 0.f);
                const osg::Vec3f b(std::cos(to), std::sin(to), 0.f);
                const osg::Vec3f level(0.f, 0.f, z);
                for (const osg::Vec3f& corner : { a * inner, a * outer, b * outer, a * inner, b * outer, b * inner })
                    vertices->push_back(corner + level);
            }
            osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
            geometry->setVertexArray(vertices);
            geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices->size())));
            mRoot->addChild(geometry);
        }

        /// A closed box, glass when blended.
        osg::Geometry* addBox(const osg::Vec3f& low, const osg::Vec3f& high, bool blend)
        {
            osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
            for (int axis = 0; axis < 3; ++axis)
                for (const float side : { low[axis], high[axis] })
                {
                    const int u = (axis + 1) % 3;
                    const int v = (axis + 2) % 3;
                    std::array<osg::Vec3f, 4> corners;
                    for (int corner = 0; corner < 4; ++corner)
                    {
                        corners[corner][axis] = side;
                        corners[corner][u] = (corner == 1 || corner == 2) ? high[u] : low[u];
                        corners[corner][v] = corner >= 2 ? high[v] : low[v];
                    }
                    for (const int corner : { 0, 1, 2, 0, 2, 3 })
                        vertices->push_back(corners[corner]);
                }
            osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
            geometry->setVertexArray(vertices);
            geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices->size())));
            if (blend)
                geometry->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
            mRoot->addChild(geometry);
            return geometry.get();
        }

        /// A log under the light, turned about the z axis.
        void addLog(float turn, float top)
        {
            const osg::ref_ptr<osg::Geometry> log = addBox({ -30.f, -1.5f, top - 3.f }, { 30.f, 1.5f, top }, false);
            mRoot->removeChild(log);
            osg::ref_ptr<osg::MatrixTransform> turned
                = new osg::MatrixTransform(osg::Matrix::rotate(turn, osg::Vec3f(0.f, 0.f, 1.f)));
            turned->addChild(log);
            mRoot->addChild(turned);
        }

        std::vector<const osg::Drawable*> reach() { return SceneUtil::findFixtureReach(*mRoot, *mLight); }
    };

    TEST(SceneUtilLightMesh, MatchesAddLightOnEmptiness)
    {
        Fixture withGeometry;
        withGeometry.addRing(0.f, 20.f, -10.f);
        osg::ref_ptr<osg::Group> nodesOnly = new osg::Group;
        nodesOnly->addChild(new osg::Group);
        for (osg::Group* mesh : { withGeometry.mRoot.get(), nodesOnly.get() })
        {
            const bool empty = SceneUtil::isEmptyLightMesh(*mesh);
            const osg::ref_ptr<SceneUtil::LightSource> light
                = SceneUtil::addLight(mesh, SceneUtil::LightCommon(ESM::Light()), 1, false);
            EXPECT_EQ(empty, light->getEmpty());
        }
        EXPECT_FALSE(SceneUtil::isEmptyLightMesh(*withGeometry.mRoot));
        EXPECT_TRUE(SceneUtil::isEmptyLightMesh(*nodesOnly));
    }

    TEST(SceneUtilFixtureCone, ABowlHidesTheLightBelowItsRim)
    {
        Fixture fixture;
        fixture.addRing(0.f, 20.f, -10.f);
        const SceneUtil::FixtureCone cone = SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight);
        EXPECT_NEAR(cone.mAxis.z(), -1.f, 1e-3f);
        // Ten-degree rings end below the 63-degree rim.
        EXPECT_NEAR(cone.mCosine, std::cos(osg::DegreesToRadians(60.f)), 1e-3f);
        EXPECT_GT(cone.mRange, 40.f);
    }

    TEST(SceneUtilFixtureCone, TheHidingStartsPastTheBowl)
    {
        Fixture fixture;
        fixture.addRing(0.f, 20.f, -10.f);
        fixture.addRing(0.f, 20.f, -50.f);
        const SceneUtil::FixtureCone cone = SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight);
        // The last solid ring meets the bowl.
        EXPECT_NEAR(cone.mInner, 10.f / std::cos(osg::DegreesToRadians(55.f)), 1e-2f);
        // The stand is the farthest hit.
        EXPECT_NEAR(cone.mRange, 4.f * 50.f / std::cos(osg::DegreesToRadians(15.f)), 1e-1f);
    }

    TEST(SceneUtilFixtureCone, ARingLetsTheLightThrough)
    {
        Fixture fixture;
        fixture.addRing(15.f, 25.f, -10.f);
        EXPECT_GT(SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight).mCosine, 1.f);
    }

    TEST(SceneUtilFixtureCone, AHandleHidesTooLittle)
    {
        Fixture fixture;
        fixture.addRing(0.f, 1.f, -5.f);
        EXPECT_GT(SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight).mCosine, 1.f);
    }

    TEST(SceneUtilFixtureCone, AnEnclosedLightStaysOpen)
    {
        Fixture fixture;
        fixture.addRing(0.f, 20.f, -10.f);
        fixture.addRing(0.f, 20.f, 4.f);
        EXPECT_GT(SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight).mCosine, 1.f);
    }

    TEST(SceneUtilFixtureCone, GlassHidesNothing)
    {
        Fixture fixture;
        fixture.addRing(0.f, 20.f, -10.f);
        fixture.mRoot->getChild(1)->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
        EXPECT_GT(SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight).mCosine, 1.f);
    }

    TEST(SceneUtilFixtureCone, TheConeTurnsWithTheMesh)
    {
        Fixture fixture;
        fixture.addRing(0.f, 20.f, -10.f);
        osg::ref_ptr<osg::MatrixTransform> turned
            = new osg::MatrixTransform(osg::Matrix::rotate(osg::PI_2, osg::Vec3f(0.f, 1.f, 0.f)));
        turned->addChild(fixture.mRoot->getChild(1));
        fixture.mRoot->removeChild(1, 1);
        fixture.mRoot->addChild(turned);
        const SceneUtil::FixtureCone cone = SceneUtil::findFixtureCone(*fixture.mRoot, *fixture.mLight);
        EXPECT_NEAR(cone.mAxis.x(), -1.f, 1e-3f);
    }

    TEST(SceneUtilFixtureCone, CrossedLogsLeaveTheFireOpen)
    {
        Fixture campfire;
        // Each log blocks only a strip below the flame.
        for (int log = 0; log < 4; ++log)
            campfire.addLog(osg::PIf * log / 4.f, -8.f - 4.f * log);
        EXPECT_GT(SceneUtil::findFixtureCone(*campfire.mRoot, *campfire.mLight).mCosine, 1.f);
    }

    TEST(SceneUtilFixtureCone, CoalsKeepTheBowlShade)
    {
        Fixture brazier;
        // A bowl open in the middle, coals filling it.
        brazier.addRing(4.f, 20.f, -10.f);
        brazier.addRing(0.f, 4.f, -9.f);
        EXPECT_NEAR(SceneUtil::findFixtureCone(*brazier.mRoot, *brazier.mLight).mCosine,
            std::cos(osg::DegreesToRadians(60.f)), 1e-3f);
    }

    /// A cup under the flame, an arm, a wall plate.
    struct Sconce : Fixture
    {
        Sconce()
        {
            addBox({ -4.f, -4.f, -6.f }, { 4.f, 4.f, -3.f }, false);
            addBox({ 3.f, -1.f, -9.f }, { 16.f, 1.f, -7.f }, false);
            addBox({ 16.f, -5.f, -20.f }, { 17.f, 5.f, 4.f }, false);
        }
    };

    TEST(SceneUtilFixtureCone, ASconceCupHidesTheWallBelow)
    {
        Sconce sconce;
        EXPECT_NEAR(SceneUtil::findFixtureCone(*sconce.mRoot, *sconce.mLight).mCosine,
            std::cos(osg::DegreesToRadians(50.f)), 1e-3f);
    }

    TEST(SceneUtilFixtureCone, LightMarkersHideNothing)
    {
        Sconce plain;
        Sconce marked;
        // The model's light marker, a hair below the flame.
        marked.addRing(0.f, 0.01f, -1e-6f);
        const SceneUtil::FixtureCone expected = SceneUtil::findFixtureCone(*plain.mRoot, *plain.mLight);
        const SceneUtil::FixtureCone cone = SceneUtil::findFixtureCone(*marked.mRoot, *marked.mLight);
        EXPECT_EQ(cone.mCosine, expected.mCosine);
        EXPECT_EQ(cone.mInner, expected.mInner);
        EXPECT_EQ(cone.mRange, expected.mRange);
        EXPECT_EQ(cone.mAxis, expected.mAxis);
    }

    /// Glass round the light, a cap, a pipe.
    struct Lamp : Fixture
    {
        osg::Geometry* mGlass = addBox({ -8.f, -8.f, -20.f }, { 8.f, 8.f, 20.f }, true);
        osg::Geometry* mCaps = addBox({ -6.f, -6.f, 17.f }, { 6.f, 6.f, 19.f }, false);
        osg::Geometry* mPipe = addBox({ 12.f, -1.f, 10.f }, { 50.f, 1.f, 12.f }, false);
    };

    TEST(SceneUtilFixtureReach, FindsPipesBehindGlass)
    {
        Lamp lamp;
        EXPECT_EQ(lamp.reach(), std::vector<const osg::Drawable*>{ lamp.mPipe });
    }

    TEST(SceneUtilFixtureReach, KeepsShadedPartsOpen)
    {
        Lamp lamp;
        // A collar above the cap, past the glass.
        lamp.addBox({ -6.f, -6.f, 24.f }, { 6.f, 6.f, 60.f }, false);
        EXPECT_EQ(lamp.reach(), std::vector<const osg::Drawable*>{ lamp.mPipe });
    }

    TEST(SceneUtilFixtureReach, KeepsVisiblePartsOpen)
    {
        Lamp lamp;
        lamp.mRoot->removeChild(lamp.mGlass);
        EXPECT_TRUE(lamp.reach().empty());
    }

    TEST(SceneUtilFixtureReach, KeepsInnerPartsOpen)
    {
        Fixture lamp;
        // A glow card before a part near the flame.
        lamp.addBox({ 2.f, -30.f, -30.f }, { 2.01f, 30.f, 30.f }, true);
        lamp.addBox({ 4.f, -2.f, -2.f }, { 6.f, 2.f, 2.f }, false);
        EXPECT_TRUE(lamp.reach().empty());
    }

    TEST(SceneUtilFixtureReach, IgnoresFlameCards)
    {
        Fixture candle;
        // A card through the flame, a holder beside it.
        candle.addBox({ 0.01f, -3.f, -3.f }, { 0.02f, 3.f, 3.f }, true);
        candle.addBox({ 5.f, -2.f, -10.f }, { 15.f, 2.f, -4.f }, false);
        EXPECT_TRUE(candle.reach().empty());
    }

    TEST(SceneUtilInteriorFill, ScalesAnInteriorTowardBlack)
    {
        const osg::Vec4f scaled = SceneUtil::scaleInteriorFill({ 0.2f, 0.4f, 0.8f, 1.f }, 0.25f, true);
        EXPECT_FLOAT_EQ(scaled.r(), 0.05f);
        EXPECT_FLOAT_EQ(scaled.g(), 0.1f);
        EXPECT_FLOAT_EQ(scaled.b(), 0.2f);
        EXPECT_FLOAT_EQ(scaled.a(), 1.f);
    }

    TEST(SceneUtilInteriorFill, LeavesExteriorsAndFullFill)
    {
        const osg::Vec4f colour(0.2f, 0.4f, 0.8f, 1.f);
        EXPECT_EQ(SceneUtil::scaleInteriorFill(colour, 0.f, false), colour);
        EXPECT_EQ(SceneUtil::scaleInteriorFill(colour, 1.f, true), colour);
    }

    // Vanilla's fallback: linear, three over the radius.
    constexpr float sRadius = 280.f;
    constexpr float sLinear = 3.f / sRadius;

    /// OpenGL's attenuation at the shipped multiplier.
    float classicAttenuation(float distance)
    {
        const float radius = sRadius * SceneUtil::sDefaultLightRadiusMultiplier;
        if (distance >= radius)
            return 0.f;
        const float edge = std::clamp((distance / radius - 0.75f) / 0.25f, 0.f, 1.f);
        return (1.f - edge * edge) * (1.f - edge * edge) / (sLinear * distance);
    }

    /// Farthest distance still at t, in r / 1000 steps.
    template <class Attenuation>
    float reachAt(Attenuation attenuation, float t)
    {
        float reach = 0.f;
        for (int step = 1; step < 6000; ++step)
        {
            const float distance = sRadius * static_cast<float>(step) / 1000.f;
            if (attenuation(distance) >= t)
                reach = distance;
        }
        return reach / sRadius;
    }

    TEST(SceneUtilPhysicalFalloff, BrightCoreSmoothEdge)
    {
        const float radius = sRadius * SceneUtil::sDefaultLightRadiusMultiplier;
        const auto physical = [&](float distance) {
            return SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, distance);
        };
        // The gain holds at a third of the radius.
        EXPECT_NEAR(physical(radius / 3.f), SceneUtil::sPhysicalGain / SceneUtil::sDefaultLightRadiusMultiplier, 1e-4f);
        // Brighter than OpenGL near the light.
        EXPECT_GE(reachAt(physical, 1.f), reachAt(classicAttenuation, 1.f));
        EXPECT_GE(reachAt(physical, 0.5f), reachAt(classicAttenuation, 0.5f));
        // The core passes 1.53; the window dims the tail.
        EXPECT_GT(physical(radius / 12.f), 2.f);
        EXPECT_LT(physical(radius * 0.9f), 0.05f);
        // The smooth window ends the pool a little sooner.
        EXPECT_LT(reachAt(physical, 0.05f), reachAt(classicAttenuation, 0.05f));
        EXPECT_GT(reachAt(physical, 0.05f), 0.85f * reachAt(classicAttenuation, 0.05f));
    }

    TEST(SceneUtilPhysicalFalloff, NeverDarkensWithMultiplier)
    {
        // The largest drop, where and at which multiplier.
        float drop = 0.f;
        float where = 0.f;
        float at = 0.f;
        // Likewise the largest change from 1 inside the shared part.
        float change = 0.f;
        float changeWhere = 0.f;
        float changeAt = 0.f;
        for (int step = 1; step < 600; ++step)
        {
            const float distance = sRadius * static_cast<float>(step) / 100.f;
            const bool shared = distance < SceneUtil::sPhysicalShared * sRadius;
            float previous = 0.f;
            float first = 0.f;
            for (int quarter = 4; quarter <= 24; ++quarter)
            {
                const float multiplier = static_cast<float>(quarter) / 4.f;
                const float current
                    = SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, sRadius * multiplier, distance);
                if (previous - current > drop)
                {
                    drop = previous - current;
                    where = distance;
                    at = multiplier;
                }
                if (quarter == 4)
                    first = current;
                else if (shared && std::abs(current / first - 1.f) > change)
                {
                    change = std::abs(current / first - 1.f);
                    changeWhere = distance;
                    changeAt = multiplier;
                }
                previous = current;
            }
        }
        EXPECT_EQ(drop, 0.f) << "at distance " << where << ", multiplier " << at;
        // The multiplier moves the pool's end, never its brightness.
        EXPECT_LT(change, 0.01f) << "at distance " << changeWhere << ", multiplier " << changeAt;
        EXPECT_EQ(SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, sRadius, 300.f), 0.f);
        EXPECT_GT(SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, sRadius * 3.f, 300.f), 0.f);
    }

    TEST(SceneUtilPhysicalFalloff, CapsCoreAndEdge)
    {
        const float radius = sRadius * SceneUtil::sDefaultLightRadiusMultiplier;
        EXPECT_FLOAT_EQ(
            SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, 0.f), SceneUtil::sPhysicalCap);
        EXPECT_EQ(SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, radius), 0.f);
        EXPECT_EQ(SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, radius * 1.5f), 0.f);
        float previous = SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, 0.f);
        for (int step = 1; step < 100; ++step)
        {
            const float distance = radius * static_cast<float>(step) / 100.f;
            const float current = SceneUtil::physicalAttenuation(0.f, sLinear, 0.f, sRadius, radius, distance);
            EXPECT_LE(current, previous) << distance;
            EXPECT_GT(current, 0.f) << distance;
            previous = current;
        }
    }

    /// Panes facing x, each with its own UV rectangle.
    osg::ref_ptr<osg::Geometry> makePanes(const std::vector<osg::Vec2f>& panes, const osg::Vec2f& size, float u = 0.f)
    {
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec2Array> uvs = new osg::Vec2Array;
        for (const osg::Vec2f& corner : panes)
        {
            const std::array<osg::Vec2f, 4> square{ osg::Vec2f(0.f, 0.f), osg::Vec2f(1.f, 0.f), osg::Vec2f(1.f, 1.f),
                osg::Vec2f(0.f, 1.f) };
            for (const int index : { 0, 1, 2, 0, 2, 3 })
            {
                const osg::Vec2f at = square[index];
                vertices->push_back(osg::Vec3f(0.f, corner.x() + at.x() * size.x(), corner.y() + at.y() * size.y()));
                normals->push_back(osg::Vec3f(1.f, 0.f, 0.f));
                uvs->push_back(osg::Vec2f(u + 0.25f * at.x(), 0.25f + 0.5f * at.y()));
            }
        }
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(vertices);
        geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(0, uvs, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices->size())));
        return geometry;
    }

    std::vector<osg::Vec2f> paneRow(int count, float spacing)
    {
        std::vector<osg::Vec2f> panes;
        panes.reserve(static_cast<std::size_t>(count));
        for (int pane = 0; pane < count; ++pane)
            panes.emplace_back(static_cast<float>(pane) * spacing, 100.f);
        return panes;
    }

    TEST(SceneUtilGlowPatches, MergesAWallOfPanes)
    {
        // Twenty panes of 40 by 60 across 1,000 units.
        const osg::ref_ptr<osg::Geometry> wall = makePanes(paneRow(20, 50.f), osg::Vec2f(40.f, 60.f));
        SceneUtil::GlowSurface surface;
        surface.mEmission = osg::Vec3f(1.f, 0.8f, 0.5f);
        const std::vector<SceneUtil::GlowPatch> patches = SceneUtil::findGlowPatches(*wall, surface);
        ASSERT_FALSE(patches.empty());
        EXPECT_LE(patches.size(), 5u);
        osg::Vec3f flux;
        for (const SceneUtil::GlowPatch& patch : patches)
        {
            EXPECT_NEAR(patch.mNormal.x(), 1.f, 1e-4f);
            EXPECT_NEAR(patch.mCentre.x(), 0.f, 1e-3f);
            // The patch spans its panes, not the cell.
            EXPECT_NEAR(patch.mAlong.length() + patch.mAcross.length(), 30.f + 128.f, 30.f);
            flux += patch.mFlux;
        }
        EXPECT_NEAR(flux.x(), 20.f * 40.f * 60.f, 1.f);
        EXPECT_NEAR(flux.y(), 0.8f * 20.f * 40.f * 60.f, 1.f);
    }

    TEST(SceneUtilGlowPatches, KeepsSmallAndDimGlowsOut)
    {
        SceneUtil::GlowSurface bright;
        bright.mEmission = osg::Vec3f(1.f, 1.f, 1.f);
        // A rune of 10 by 10 units.
        EXPECT_TRUE(SceneUtil::findGlowPatches(*makePanes(paneRow(1, 0.f), osg::Vec2f(10.f, 10.f)), bright).empty());
        SceneUtil::GlowSurface dim;
        dim.mEmission = osg::Vec3f(0.2f, 0.2f, 0.2f);
        EXPECT_FALSE(SceneUtil::mayGlow(dim));
        EXPECT_TRUE(SceneUtil::findGlowPatches(*makePanes(paneRow(4, 50.f), osg::Vec2f(40.f, 60.f)), dim).empty());
    }

    TEST(SceneUtilGlowPatches, ReadsTheGlowMapUnderEachPane)
    {
        // The map's left half is lit, its right half dark.
        osg::ref_ptr<osg::Image> map = new osg::Image;
        map->allocateImage(4, 1, 1, GL_RGB, GL_UNSIGNED_BYTE);
        for (unsigned int texel = 0; texel < 4; ++texel)
        {
            const unsigned char value = texel < 2 ? 255 : 0;
            unsigned char* const data = map->data(texel, 0);
            data[0] = value;
            data[1] = value;
            data[2] = value;
        }
        SceneUtil::GlowSurface surface;
        surface.mGlow = map.get();
        EXPECT_TRUE(SceneUtil::mayGlow(surface));
        const std::vector<SceneUtil::GlowPatch> lit
            = SceneUtil::findGlowPatches(*makePanes(paneRow(4, 50.f), osg::Vec2f(40.f, 60.f), 0.f), surface);
        ASSERT_FALSE(lit.empty());
        EXPECT_NEAR(lit.front().mFlux.x(), 4.f * 40.f * 60.f, 1.f);
        EXPECT_TRUE(
            SceneUtil::findGlowPatches(*makePanes(paneRow(4, 50.f), osg::Vec2f(40.f, 60.f), 0.6f), surface).empty());
    }

    TEST(SceneUtilGlowPatches, KeepsLightCardsOut)
    {
        osg::ref_ptr<osg::Image> map = new osg::Image;
        map->allocateImage(1, 1, 1, GL_RGB, GL_UNSIGNED_BYTE);
        std::fill_n(map->data(), 3, static_cast<unsigned char>(255));
        const osg::ref_ptr<osg::Geometry> panes = makePanes(paneRow(4, 50.f), osg::Vec2f(40.f, 60.f));
        // Light rays: blended, no depth writes, a glow map.
        SceneUtil::GlowSurface rays;
        rays.mEmission = osg::Vec3f(1.f, 1.f, 1.f);
        rays.mGlow = map.get();
        rays.mBlended = true;
        rays.mDepthWrite = false;
        EXPECT_FALSE(SceneUtil::mayGlow(rays));
        EXPECT_TRUE(SceneUtil::findGlowPatches(*panes, rays).empty());
        // Blended glass that writes depth still glows.
        SceneUtil::GlowSurface glass = rays;
        glass.mDepthWrite = true;
        EXPECT_FALSE(SceneUtil::findGlowPatches(*panes, glass).empty());
        SceneUtil::GlowSurface opaque = rays;
        opaque.mBlended = false;
        EXPECT_FALSE(SceneUtil::findGlowPatches(*panes, opaque).empty());
    }

    /// A map of colours with alpha, one texel each.
    osg::ref_ptr<osg::Image> makeMap(const std::vector<osg::Vec4ub>& texels)
    {
        osg::ref_ptr<osg::Image> map = new osg::Image;
        map->allocateImage(static_cast<int>(texels.size()), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE);
        std::copy(texels.begin(), texels.end(), reinterpret_cast<osg::Vec4ub*>(map->data()));
        return map;
    }

    TEST(SceneUtilParticleGlow, SamplesAdditiveParticles)
    {
        // Half the map is clear: fire colour, half cover.
        const osg::ref_ptr<osg::Image> map = makeMap({ { 255, 128, 0, 255 }, { 0, 0, 255, 0 } });
        SceneUtil::ParticleSurface fire;
        fire.mDiffuse = map.get();
        fire.mBlended = true;
        fire.mAdditive = true;
        fire.mAlphaWeighted = true;
        const osg::Vec4f glow = SceneUtil::particleGlow(fire);
        EXPECT_NEAR(glow.x(), 1.f, 0.01f);
        EXPECT_NEAR(glow.y(), 0.5f, 0.01f);
        EXPECT_NEAR(glow.z(), 0.f, 0.01f);
        EXPECT_NEAR(glow.w(), 0.5f, 0.01f);
        // An object's own light bounces already.
        fire.mLit = true;
        EXPECT_EQ(SceneUtil::particleGlow(fire), osg::Vec4f());
    }

    TEST(SceneUtilParticleGlow, TintsUnblendedParticles)
    {
        const osg::ref_ptr<osg::Image> map = makeMap({ { 255, 255, 255, 255 } });
        SceneUtil::ParticleSurface spell;
        spell.mDiffuse = map.get();
        spell.mEmission = osg::Vec3f(0.2f, 0.6f, 2.f);
        EXPECT_EQ(SceneUtil::particleGlow(spell), osg::Vec4f(0.2f, 0.6f, 1.f, 1.f));
        // Blended, the same card paints over the scene.
        spell.mBlended = true;
        spell.mAlphaWeighted = true;
        EXPECT_EQ(SceneUtil::particleGlow(spell), osg::Vec4f());
    }

    TEST(SceneUtilParticleGlow, RejectsNonemissiveParticles)
    {
        // Smoke, snow and ripples paint over the scene.
        for (const osg::Vec4ub texel : { osg::Vec4ub(128, 128, 128, 255), osg::Vec4ub(255, 255, 255, 255) })
        {
            const osg::ref_ptr<osg::Image> map = makeMap({ texel });
            SceneUtil::ParticleSurface surface;
            surface.mDiffuse = map.get();
            surface.mBlended = true;
            surface.mAlphaWeighted = true;
            EXPECT_EQ(SceneUtil::particleGlow(surface), osg::Vec4f());
            surface.mEmission = osg::Vec3f(1.f, 1.f, 1.f);
            EXPECT_EQ(SceneUtil::particleGlow(surface), osg::Vec4f());
        }
        // Dark blood stays dark even when added.
        const osg::ref_ptr<osg::Image> blood = makeMap({ { 60, 0, 0, 255 } });
        SceneUtil::ParticleSurface cloud;
        cloud.mDiffuse = blood.get();
        cloud.mBlended = true;
        cloud.mAdditive = true;
        EXPECT_EQ(SceneUtil::particleGlow(cloud), osg::Vec4f());
    }

    TEST(SceneUtilParticleGlow, FindsObjectLight)
    {
        osg::ref_ptr<osg::Group> cell = new osg::Group;
        osg::ref_ptr<osg::PositionAttitudeTransform> object = new osg::PositionAttitudeTransform;
        osg::ref_ptr<osg::Group> mesh = new osg::Group;
        osg::ref_ptr<osg::Group> flame = new osg::Group;
        osg::ref_ptr<osg::Group> attach = new osg::Group;
        cell->addChild(object);
        object->addChild(mesh);
        mesh->addChild(flame);
        mesh->addChild(attach);
        const osg::NodePath path{ cell.get(), object.get(), mesh.get(), flame.get() };
        // A light beside the object belongs to another.
        cell->addChild(new SceneUtil::LightSource);
        EXPECT_FALSE(SceneUtil::carriesLight(path));
        attach->addChild(new SceneUtil::LightSource);
        EXPECT_TRUE(SceneUtil::carriesLight(path));
        // Without a transform no object owns the particles.
        EXPECT_FALSE(SceneUtil::carriesLight({ cell.get(), mesh.get(), flame.get() }));
    }
}
