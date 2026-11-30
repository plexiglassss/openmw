#include <components/sceneutil/lightcontroller.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/localshadows.hpp>

#include <gtest/gtest.h>

#include <osg/Geode>
#include <osg/Geometry>
#include <osg/MatrixTransform>
#include <osg/ShapeDrawable>
#include <osgParticle/ParticleSystem>

#include <algorithm>
#include <array>
#include <cmath>

namespace
{
    using SceneUtil::LightManager;
    using SceneUtil::LightSettings;
    using SceneUtil::LightSource;
    using SceneUtil::LocalShadowManager;

    class LocalShadowsTest : public testing::Test
    {
    protected:
        osg::ref_ptr<LightManager> mManager = new LightManager(LightSettings{}, nullptr);
        LocalShadowManager mShadows{ *mManager, 2 };
        std::vector<osg::ref_ptr<LightSource>> mSources;
        std::vector<osg::Vec3f> mPositions;
        unsigned int mFrame = 0;

        LocalShadowsTest()
        {
            mManager->update(0);
            mShadows.configure({});
            mShadows.prepare(true, osg::Vec3f(), 1);
        }

        SceneUtil::PositionAttitudeTransform* addCaster(float x, bool player = false)
        {
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> caster = new SceneUtil::PositionAttitudeTransform;
            caster->setNodeMask(1);
            caster->setPosition(osg::Vec3f(x, 0, 0));
            osg::ref_ptr<osg::Geode> model = new osg::Geode;
            model->addDrawable(new osg::ShapeDrawable(new osg::Box(osg::Vec3f(0, 0, 32), 32, 32, 64)));
            caster->addChild(model);
            mShadows.addCaster(caster, player);
            return caster;
        }

        LightSource* addLight(float brightness, const osg::Vec3f& position = osg::Vec3f(0, 100, 100))
        {
            osg::ref_ptr<LightSource> source = new LightSource;
            source->setLight(SceneUtil::Light{});
            source->setRadius(1000);
            for (unsigned int frame = 0; frame < 2; ++frame)
                source->getLight(frame)->setDiffuse(osg::Vec4f(brightness, brightness, brightness, 1));
            mSources.push_back(source);
            mPositions.push_back(position);
            return source;
        }

        void advance()
        {
            ++mFrame;
            mManager->update(mFrame);
            for (std::size_t i = 0; i < mSources.size(); ++i)
                if (mSources[i]->getDistant())
                    mManager->addDistantBound(
                        mSources[i], osg::BoundingSphere(mPositions[i], mSources[i]->getRadius()), mFrame);
                else
                    mManager->addLight(mSources[i], osg::Matrixf::translate(mPositions[i]), mFrame);
            mShadows.update(mFrame, mFrame * 0.1);
        }

        int slotCount() const
        {
            return static_cast<int>(std::count_if(mShadows.getSlots().begin(), mShadows.getSlots().end(),
                [](const auto& slot) { return slot.mCaster.valid(); }));
        }

        /// The summed weight of one caster's slots.
        float casterWeight(const osg::Node* caster) const
        {
            float sum = 0.f;
            for (const LocalShadowManager::Slot& slot : mShadows.getSlots())
                if (slot.mCaster.get() == caster)
                    sum += slot.mWeight;
            return sum;
        }

        static void setBrightness(LightSource& light, float brightness)
        {
            for (unsigned int frame = 0; frame < 2; ++frame)
                light.getLight(frame)->setDiffuse(osg::Vec4f(brightness, brightness, brightness, 1));
        }
    };

    TEST_F(LocalShadowsTest, LeavesUnlitActorsUnshadowed)
    {
        addCaster(0);
        advance();
        EXPECT_EQ(slotCount(), 0);
        addLight(-1);
        addLight(1, osg::Vec3f(0, 0, 32));
        addLight(1, osg::Vec3f(0, 2000, 100));
        advance();
        EXPECT_EQ(slotCount(), 0);
    }

    TEST_F(LocalShadowsTest, AcceptsLowLights)
    {
        auto* caster = addCaster(0);
        caster->getChild(0)->setNodeMask(4);
        auto* candle = addLight(1, osg::Vec3f(24, 0, 8));
        candle->setRadius(16);
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), candle);
    }

    TEST_F(LocalShadowsTest, ShadowsCarriedLights)
    {
        auto* caster = addCaster(0);
        auto* torch = addLight(1);
        caster->addChild(torch);
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mCaster.get(), caster);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), torch);
        EXPECT_NE(torch->getShadowMask(mFrame), 0u);
        const osg::Matrixf matrix = mShadows.getSlotData(mFrame)[0].mMatrix;
        const osg::Vec3f projected = osg::Vec3f(0, 0, 32) * matrix;
        EXPECT_GT(projected.x(), 0.f);
        EXPECT_LT(projected.x(), 0.25f);
        EXPECT_GT(projected.y(), 0.f);
        EXPECT_LT(projected.y(), 0.25f);
        EXPECT_GT(projected.z(), 0.f);
        EXPECT_LT(projected.z(), 1.f);
    }

    TEST_F(LocalShadowsTest, ClipsTheHandOfHeldLights)
    {
        auto* caster = addCaster(0);
        const osg::Vec3f eye(8, 0, 60);
        auto* torch = addLight(1, eye);
        caster->addChild(torch);
        advance();
        ASSERT_EQ(slotCount(), 1);
        ASSERT_EQ(mShadows.getSlots()[0].mLight.get(), torch);
        const osg::Matrixf matrix = mShadows.getSlotData(mFrame)[0].mMatrix;
        osg::Vec3f aim = osg::Vec3f(0, 0, 32) - eye;
        aim.normalize();
        EXPECT_LT((osg::Vec3f(eye + aim * 16.f) * matrix).z(), 0.f);
        const osg::Vec3f body = osg::Vec3f(eye + aim * 40.f) * matrix;
        EXPECT_GT(body.z(), 0.f);
        EXPECT_LT(body.z(), 1.f);
    }

    TEST_F(LocalShadowsTest, FitsCastersBesideCloseLights)
    {
        addCaster(0);
        // A neighbour's torch at chest height.
        addLight(1, osg::Vec3f(0, 40, 56));
        advance();
        ASSERT_EQ(slotCount(), 1);
        const LocalShadowManager::SlotData& data = mShadows.getSlotData(mFrame)[0];
        const osg::BoundingBox& bounds = mShadows.getSlots()[0].mBounds;
        // Every corner, feet included, lands in the cell.
        for (unsigned int corner = 0; corner < 8; ++corner)
        {
            const osg::Vec3f projected = bounds.corner(corner) * data.mMatrix;
            EXPECT_GT(projected.x(), data.mRect.x()) << corner;
            EXPECT_LT(projected.x(), data.mRect.z()) << corner;
            EXPECT_GT(projected.y(), data.mRect.y()) << corner;
            EXPECT_LT(projected.y(), data.mRect.w()) << corner;
            // The nearest corner sets the near plane.
            EXPECT_GE(projected.z(), -1e-4f) << corner;
            EXPECT_LT(projected.z(), 1.f) << corner;
        }
    }

    /// An arm the light hangs from, inside the body's box.
    osg::MatrixTransform* addArm(SceneUtil::PositionAttitudeTransform& caster, const char* name)
    {
        osg::ref_ptr<osg::MatrixTransform> arm = new osg::MatrixTransform(osg::Matrix::translate(24, 0, 56));
        arm->setName(name);
        osg::ref_ptr<osg::Geode> sleeve = new osg::Geode;
        sleeve->addDrawable(new osg::ShapeDrawable(new osg::Box(osg::Vec3f(0, 0, 8), 8, 8, 16)));
        arm->addChild(sleeve);
        caster.addChild(arm);
        return arm.get();
    }

    TEST_F(LocalShadowsTest, LeavesTheCarryingArmOut)
    {
        mShadows.setLimbRoots({ "Bip01 L Clavicle" });
        auto* caster = addCaster(0);
        osg::MatrixTransform* arm = addArm(*caster, "bip01 l clavicle");
        const osg::Vec3f eye(24, 0, 66);
        auto* torch = addLight(1, eye);
        arm->addChild(torch);
        advance();
        ASSERT_EQ(slotCount(), 1);
        const LocalShadowManager::Slot& slot = mShadows.getSlots()[0];
        EXPECT_EQ(slot.mLimb, arm);
        // The torso beside the flame keeps casting.
        const osg::Vec3f torso = osg::Vec3f(12, 0, 60) * mShadows.getSlotData(mFrame)[0].mMatrix;
        EXPECT_GT(torso.z(), 0.f);
        EXPECT_LT(torso.z(), 1.f);
    }

    TEST_F(LocalShadowsTest, KeepsTheArmForOtherLights)
    {
        mShadows.setLimbRoots({ "Bip01 L Clavicle" });
        auto* holder = addCaster(0);
        osg::MatrixTransform* arm = addArm(*holder, "Bip01 L Clavicle");
        auto* torch = addLight(1, osg::Vec3f(24, 0, 66));
        arm->addChild(torch);
        auto* bystander = addCaster(100);
        addArm(*bystander, "Bip01 L Clavicle");
        advance();
        ASSERT_EQ(slotCount(), 2);
        for (const LocalShadowManager::Slot& slot : mShadows.getSlots())
        {
            if (slot.mCaster == nullptr)
                continue;
            EXPECT_EQ(slot.mLight.get(), torch);
            // Another actor's torch meets the whole arm.
            EXPECT_EQ(slot.mLimb, slot.mCaster == holder ? arm : nullptr);
        }
    }

    TEST_F(LocalShadowsTest, SkipsHugeCasterParts)
    {
        auto* caster = addCaster(0);
        osg::ref_ptr<osg::Geometry> weather = new osg::Geometry;
        constexpr float huge = 1e18f;
        weather->setInitialBound(osg::BoundingBox(-huge, -huge, -huge, huge, huge, huge));
        caster->addChild(weather);
        addLight(1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        const osg::BoundingBox& bounds = mShadows.getSlots()[0].mBounds;
        EXPECT_TRUE(bounds.valid());
        EXPECT_LT(bounds.radius(), 1000.f);
        const osg::Vec3f projected = bounds.center() * mShadows.getSlotData(mFrame)[0].mMatrix;
        EXPECT_GT(projected.x(), 0.f);
        EXPECT_LT(projected.x(), 0.25f);
    }

    TEST_F(LocalShadowsTest, IgnoresParticleBounds)
    {
        auto* caster = addCaster(0);
        osg::ref_ptr<osgParticle::ParticleSystem> flame = new osgParticle::ParticleSystem;
        flame->setInitialBound(osg::BoundingBox(-44, -20, 71, -4, 20, 400));
        caster->addChild(flame);
        addLight(1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        const osg::BoundingBox& bounds = mShadows.getSlots()[0].mBounds;
        EXPECT_LT(bounds.zMax(), 100.f);
        EXPECT_GT(bounds.xMin(), -20.f);
    }

    TEST_F(LocalShadowsTest, KeepsLightsInRadius)
    {
        LocalShadowManager::Settings settings;
        settings.mLights = 1;
        mShadows.configure(settings);
        addCaster(0);
        auto* close = addLight(1);
        auto* distant = addLight(10, osg::Vec3f(0, 400, 100));
        distant->setRadius(200);
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), close);
    }

    TEST_F(LocalShadowsTest, SkipsHiddenLights)
    {
        mShadows.setVisibilityTest([](const osg::Vec3f& from, const osg::Vec3f&) { return from.y() > 0.f; });
        addCaster(0);
        auto* seen = addLight(1);
        addLight(10, osg::Vec3f(0, -100, 100));
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), seen);
    }

    TEST_F(LocalShadowsTest, KeepsLightsOverFixtureRims)
    {
        // A brazier's rim hides the body's centre, not its head.
        mShadows.setVisibilityTest([](const osg::Vec3f& from, const osg::Vec3f& to) {
            if ((from.y() - 80.f) * (to.y() - 80.f) >= 0.f)
                return true;
            const float along = (from.y() - 80.f) / (from.y() - to.y());
            return from.z() + (to.z() - from.z()) * along >= 52.f;
        });
        addCaster(0);
        auto* brazier = addLight(1, osg::Vec3f(0, 100, 56));
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), brazier);
    }

    TEST_F(LocalShadowsTest, MarksFloorsAtTheFeet)
    {
        // The probed floor ends at zero.
        mShadows.setVisibilityTest([](const osg::Vec3f& from, const osg::Vec3f& to) {
            return from.x() != to.x() || from.y() != to.y() || from.x() > 0.f;
        });
        addCaster(0);
        addLight(1);
        const auto marked = [&](int x, int y) {
            const int cell = y * LocalShadowManager::sFloorCells + x;
            return (mShadows.getSlotData(mFrame)[0].mFloorCells[0][cell / 32] >> (cell % 32)) & 1u;
        };
        advance();
        ASSERT_EQ(slotCount(), 1);
        // Untested ground counts as floor.
        EXPECT_EQ(marked(8, 8), 1u);
        // Open cells take every probe.
        for (int frame = 0; frame < 24; ++frame)
            advance();
        EXPECT_FLOAT_EQ(mShadows.getSlotData(mFrame)[0].mFloor[0].x(), -512.f);
        EXPECT_EQ(marked(7, 8), 1u);
        EXPECT_EQ(marked(8, 8), 0u);
    }

    TEST_F(LocalShadowsTest, BoundsASlotWithPlanes)
    {
        addCaster(0);
        addLight(1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        LocalShadowManager::SlotData slot = mShadows.getSlotData(mFrame)[0];
        slot.mAttenuation.w() = 0.f;
        const auto planes = SceneUtil::slotPlanes(slot, 0.f);
        const auto inside = [&planes](const osg::Vec3f& at) {
            for (const osg::Vec4f& plane : planes)
                if (osg::Vec3f(plane.x(), plane.y(), plane.z()) * at + plane.w() < 0.f)
                    return false;
            return true;
        };
        // The caster stands inside its own frustum.
        EXPECT_TRUE(inside(osg::Vec3f(0, 0, 32)));
        for (const osg::Vec4f& plane : planes)
        {
            const osg::Vec3f normal(plane.x(), plane.y(), plane.z());
            // A step past any plane falls outside.
            EXPECT_FALSE(inside(osg::Vec3f(0, 0, 32) - normal * (osg::Vec3f(0, 0, 32) * normal + plane.w() + 1.f)));
        }
        // A wider source reaches further sideways.
        slot.mAttenuation.w() = 4.f;
        const auto wide = SceneUtil::slotPlanes(slot, 0.f);
        EXPECT_LT(planes[0].w(), wide[0].w());
        EXPECT_LT(planes[1].w(), wide[1].w());
        // Slack pushes every plane outward.
        slot.mAttenuation.w() = 0.f;
        const auto slack = SceneUtil::slotPlanes(slot, 8.f);
        for (std::size_t side = 0; side < SceneUtil::sSlotPlanes; ++side)
            EXPECT_FLOAT_EQ(slack[side].w(), planes[side].w() + 8.f);
    }

    TEST_F(LocalShadowsTest, SoftensEachLightByItsKind)
    {
        LocalShadowManager::Settings settings;
        settings.mSourceRadius = 1.5f;
        settings.mCarriedSourceRadius = 3.f;
        mShadows.configure(settings);
        addCaster(0);
        auto* lantern = addLight(1);
        auto* torch = addLight(1, osg::Vec3f(0, -100, 100));
        torch->setCarried(true);
        advance();
        ASSERT_EQ(slotCount(), 2);
        const std::array original{ mShadows.getSlotData(mFrame)[0], mShadows.getSlotData(mFrame)[1] };
        for (const osg::Vec2f source :
            { osg::Vec2f(1.5f, 3.f), osg::Vec2f(8.f, 3.f), osg::Vec2f(8.f, 16.f), osg::Vec2f(1.5f, 3.f) })
        {
            settings.mSourceRadius = source.x();
            settings.mCarriedSourceRadius = source.y();
            mShadows.configure(settings);
            advance();
            ASSERT_EQ(slotCount(), 2);
            for (int i = 0; i < 2; ++i)
            {
                const auto& data = mShadows.getSlotData(mFrame)[i];
                const LightSource* light = mShadows.getSlots()[i].mLight.get();
                ASSERT_TRUE(light == lantern || light == torch);
                EXPECT_FLOAT_EQ(data.mAttenuation.w(), light == torch ? source.y() : source.x());
                EXPECT_EQ(data.mLight, original[i].mLight);
                EXPECT_EQ(data.mColor, original[i].mColor);
                for (int channel = 0; channel < 3; ++channel)
                    EXPECT_FLOAT_EQ(data.mAttenuation[channel], original[i].mAttenuation[channel]);
            }
        }
    }

    TEST_F(LocalShadowsTest, CachesTheSightTest)
    {
        int calls = 0;
        bool visible = false;
        mShadows.setVisibilityTest([&](const osg::Vec3f&, const osg::Vec3f&) {
            ++calls;
            return visible;
        });
        addCaster(0);
        addLight(1);
        advance();
        EXPECT_EQ(slotCount(), 0);
        // A hidden caster takes two rays.
        EXPECT_EQ(calls, 2);
        visible = true;
        for (int i = 0; i < 10; ++i)
            advance();
        EXPECT_EQ(calls, 2);
        EXPECT_EQ(slotCount(), 0);
        for (int i = 0; i < 6; ++i)
            advance();
        EXPECT_GT(calls, 2);
        EXPECT_EQ(slotCount(), 1);
    }

    TEST_F(LocalShadowsTest, SharesLightsAcrossActors)
    {
        addCaster(0);
        auto* player = addCaster(50, true);
        auto* light = addLight(1);
        light->setEmpty(true);
        advance();
        EXPECT_EQ(slotCount(), 2);
        EXPECT_EQ(light->getShadowMask(mFrame), 3u);
        LocalShadowManager::Settings settings;
        settings.mCasters = 1;
        mShadows.configure(settings);
        advance();
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mCaster.get(), player);
    }

    TEST_F(LocalShadowsTest, TakesOneLightOutdoors)
    {
        addCaster(0);
        addLight(1);
        addLight(1, osg::Vec3f(0, -100, 100));
        advance();
        EXPECT_EQ(slotCount(), 2);
        mShadows.prepare(true, osg::Vec3f(), 1, true);
        advance();
        advance();
        advance();
        EXPECT_EQ(slotCount(), 1);
    }

    TEST_F(LocalShadowsTest, SharesCarriedTorchesOutdoors)
    {
        mShadows.prepare(true, osg::Vec3f(), 1, true);
        auto* guard = addCaster(0);
        auto* fargoth = addCaster(200);
        auto* guardTorch = addLight(1, osg::Vec3f(20, 0, 50));
        auto* fargothTorch = addLight(1, osg::Vec3f(180, 0, 50));
        // Each actor finds the lamp brighter than the other torch.
        auto* lamp = addLight(1, osg::Vec3f(100, 100, 50));
        for (LightSource* light : { guardTorch, fargothTorch, lamp })
            for (unsigned int frame = 0; frame < 2; ++frame)
                light->getLight(frame)->setLinearAttenuation(0.05f);
        guard->addChild(guardTorch);
        fargoth->addChild(fargothTorch);
        guardTorch->setCarried(true);
        fargothTorch->setCarried(true);
        advance();
        advance();
        ASSERT_EQ(slotCount(), 4);
        const auto holds = [&](const osg::Node* caster, const LightSource* light) {
            return std::any_of(mShadows.getSlots().begin(), mShadows.getSlots().end(),
                [&](const auto& slot) { return slot.mCaster.get() == caster && slot.mLight.get() == light; });
        };
        EXPECT_TRUE(holds(guard, guardTorch));
        EXPECT_TRUE(holds(guard, fargothTorch));
        EXPECT_TRUE(holds(fargoth, fargothTorch));
        EXPECT_TRUE(holds(fargoth, guardTorch));
        EXPECT_EQ(lamp->getShadowMask(mFrame), 0u);
    }

    TEST_F(LocalShadowsTest, KeepsOnlyTheNamedLight)
    {
        addCaster(0);
        auto* torch = addLight(1);
        addLight(4, osg::Vec3f(0, -100, 100));
        mShadows.limitToLight(torch);
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), torch);
        mShadows.limitToLight(nullptr);
        advance();
        EXPECT_EQ(slotCount(), 2);
    }

    TEST_F(LocalShadowsTest, ShadowsPagedLights)
    {
        addCaster(0);
        auto* light = addLight(1);
        light->setDistant(true);
        light->setPagedId(42);
        advance();
        EXPECT_EQ(slotCount(), 0);
        mManager->setDistantLightsEnabled(true);
        advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), light);
        EXPECT_EQ(light->getShadowMask(mFrame), 1u);
        mManager->setDistantLightsEnabled(false);
        advance();
        advance();
        advance();
        EXPECT_EQ(slotCount(), 0);
    }

    TEST_F(LocalShadowsTest, ClearsTheMaskOfLightsOutOfReach)
    {
        addCaster(0);
        auto* light = addLight(1);
        light->setDistant(true);
        light->setPagedId(42);
        mManager->setDistantLightsEnabled(true);
        advance();
        advance();
        ASSERT_EQ(light->getShadowMask(mFrame), 1u);
        mPositions[0] = osg::Vec3f(0, 100000, 100);
        advance();
        advance();
        EXPECT_EQ(light->getShadowMask(mFrame), 0u);
    }

    TEST_F(LocalShadowsTest, HoldsLightUntilThreshold)
    {
        LocalShadowManager::Settings settings;
        settings.mLights = 1;
        mShadows.configure(settings);
        addCaster(0);
        auto* first = addLight(1);
        osg::ref_ptr<SceneUtil::LightController> flicker = new SceneUtil::LightController;
        flicker->setDiffuse(osg::Vec4f(1, 1, 1, 1));
        first->addUpdateCallback(flicker);
        advance();
        auto* second = addLight(1.9f);
        for (unsigned int frame = 0; frame < 2; ++frame)
            first->getLight(frame)->setDiffuse(osg::Vec4f(.25f, .25f, .25f, 1));
        // Past the hold time, under twice the score.
        for (int frame = 0; frame < 25; ++frame)
            advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(mShadows.getSlots()[0].mLight.get(), first);
        setBrightness(*second, 2.5f);
        advance();
        EXPECT_EQ(slotCount(), 2);
        EXPECT_NE(first->getShadowMask(mFrame), 0u);
        EXPECT_NE(second->getShadowMask(mFrame), 0u);
        // The hand-over crossfades over three quarters of a second.
        for (int frame = 0; frame < 7; ++frame)
            advance();
        ASSERT_EQ(slotCount(), 1);
        EXPECT_EQ(first->getShadowMask(mFrame), 0u);
    }

    TEST_F(LocalShadowsTest, HoldsAnActorsLightForTheHoldTime)
    {
        LocalShadowManager::Settings settings;
        settings.mLights = 1;
        mShadows.configure(settings);
        addCaster(0);
        const LightSource* first = addLight(1);
        advance();
        ASSERT_NE(first->getShadowMask(mFrame), 0u);
        // Eight times as bright, within the hold time.
        const LightSource* second = addLight(8, osg::Vec3f(0, -100, 100));
        while (mFrame < 20)
        {
            advance();
            EXPECT_EQ(second->getShadowMask(mFrame), 0u) << mFrame;
        }
        advance();
        advance();
        EXPECT_NE(second->getShadowMask(mFrame), 0u);
    }

    TEST_F(LocalShadowsTest, KeepsTheHeldSecondLight)
    {
        addCaster(0);
        const LightSource* first = addLight(1);
        LightSource* second = addLight(0.6f, osg::Vec3f(0, -100, 100));
        for (int frame = 0; frame < 25; ++frame)
            advance();
        ASSERT_NE(first->getShadowMask(mFrame), 0u);
        ASSERT_NE(second->getShadowMask(mFrame), 0u);
        // The second outshines the first, under twice its score.
        setBrightness(*second, 1.5f);
        advance();
        // A third beats the first, not the second.
        const LightSource* third = addLight(3, osg::Vec3f(100, 0, 100));
        for (int frame = 0; frame < 10; ++frame)
        {
            advance();
            EXPECT_NE(second->getShadowMask(mFrame), 0u) << frame;
        }
        EXPECT_NE(third->getShadowMask(mFrame), 0u);
        EXPECT_EQ(first->getShadowMask(mFrame), 0u);
    }

    TEST_F(LocalShadowsTest, CrossfadesEveryActorAtOnce)
    {
        LocalShadowManager::Settings settings;
        settings.mCasters = 3;
        settings.mLights = 1;
        mShadows.configure(settings);
        std::array<const osg::Node*, 3> casters{};
        std::array<LightSource*, 3> lamps{};
        for (std::size_t index = 0; index < casters.size(); ++index)
        {
            const float x = 1000.f * static_cast<float>(index);
            casters[index] = addCaster(x);
            addLight(1, osg::Vec3f(x, 100, 100));
            lamps[index] = addLight(0.5f, osg::Vec3f(x, -100, 100));
        }
        for (const osg::ref_ptr<LightSource>& light : mSources)
            for (unsigned int frame = 0; frame < 2; ++frame)
                light->getLight(frame)->setLinearAttenuation(0.05f);
        for (int frame = 0; frame < 25; ++frame)
            advance();
        // Every actor's other lamp brightens in the same frame.
        for (LightSource* lamp : lamps)
            setBrightness(*lamp, 4.f);
        for (int frame = 0; frame < 12; ++frame)
        {
            advance();
            for (const osg::Node* caster : casters)
                EXPECT_NEAR(casterWeight(caster), 1.f, 0.01f) << frame;
        }
        for (std::size_t index = 0; index < casters.size(); ++index)
            EXPECT_NE(lamps[index]->getShadowMask(mFrame), 0u) << index;
    }

    TEST_F(LocalShadowsTest, FadesSlotWeights)
    {
        addCaster(0);
        addLight(1);
        advance();
        const float first = mShadows.getSlotData(mFrame)[0].mWeight.x();
        EXPECT_GT(first, 0.f);
        EXPECT_LT(first, 1.f);
        for (int i = 0; i < 4; ++i)
            advance();
        EXPECT_FLOAT_EQ(mShadows.getSlotData(mFrame)[0].mWeight.x(), 1.f);
        mShadows.prepare(false, osg::Vec3f(), 1);
        advance();
        EXPECT_EQ(slotCount(), 0);
        EXPECT_FLOAT_EQ(mShadows.getSlotData(mFrame)[0].mWeight.x(), 0.f);
    }

    TEST_F(LocalShadowsTest, LaysSlotsIntoTheAtlas)
    {
        LocalShadowManager::Settings settings;
        settings.mCasters = 3;
        settings.mLights = 2;
        settings.mMapSize = 512;
        mShadows.configure(settings);
        // Each caster keeps a spare slot for hand-overs.
        EXPECT_EQ(mShadows.getSlotCount(), 9);
        EXPECT_EQ(mShadows.getAtlasWidth(), 2048);
        EXPECT_EQ(mShadows.getAtlasHeight(), 1536);
        addCaster(0);
        addLight(1);
        advance();
        const osg::Vec4f& rect = mShadows.getSlotData(mFrame)[5].mRect;
        EXPECT_NEAR(rect.x(), 0.25f, 0.01f);
        EXPECT_NEAR(rect.y(), 1.f / 3.f, 0.01f);
        EXPECT_NEAR(rect.z(), 0.5f, 0.01f);
        EXPECT_NEAR(rect.w(), 2.f / 3.f, 0.01f);
    }

    TEST_F(LocalShadowsTest, AnchorsSlotsToCasters)
    {
        auto* caster = addCaster(64);
        addLight(1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        const osg::Vec4f& anchor = mShadows.getSlotData(mFrame)[0].mAnchor;
        EXPECT_FLOAT_EQ(anchor.x(), caster->getPosition().x());
        EXPECT_FLOAT_EQ(anchor.z(), caster->getPosition().z());
        EXPECT_GT(anchor.w(), 0.f);
        // The box reaches 16 units each way, 64 up.
        const osg::Vec4f& body = mShadows.getSlotData(mFrame)[0].mWeight;
        EXPECT_NEAR(body.z(), std::sqrt(2.f) * 16.f, 0.01f);
        EXPECT_NEAR(body.w(), 64.f, 0.01f);
    }

    TEST_F(LocalShadowsTest, ClearsRemovedCasters)
    {
        addCaster(0);
        auto* light = addLight(1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        mShadows.prepare(false, osg::Vec3f(), 1);
        advance();
        EXPECT_EQ(slotCount(), 0);
        EXPECT_EQ(light->getShadowMask(mFrame), 0u);
        mShadows.prepare(true, osg::Vec3f(), 1);
        advance();
        ASSERT_EQ(slotCount(), 1);
        mShadows.clearCasters();
        advance();
        EXPECT_EQ(slotCount(), 0);
        EXPECT_EQ(light->getShadowMask(mFrame), 0u);
    }

    TEST(ActorCapsules, StandsATorsoOverTwoLegs)
    {
        const osg::Vec3f feet(10.f, 20.f, 30.f);
        const osg::Vec3f extents(22.f, 18.f, 64.f);
        const auto capsules = SceneUtil::actorCapsules(feet, osg::Quat(), extents, 1.f);
        // Girth is the box across the actor.
        const float girth = std::sqrt(22.f * 22.f + 18.f * 18.f);
        EXPECT_NEAR(capsules[0].mFrom.z(), feet.z() + 64.f * 0.7f, 0.01f);
        EXPECT_NEAR(capsules[0].mTo.z(), feet.z() + 64.f * 1.8f, 0.01f);
        EXPECT_NEAR(capsules[0].mFrom.w(), girth * 0.5f, 0.01f);
        // The legs stand apart across the facing.
        EXPECT_NEAR(capsules[1].mFrom.x() - feet.x(), girth * 0.4f, 0.01f);
        EXPECT_NEAR(capsules[2].mFrom.x() - feet.x(), -girth * 0.4f, 0.01f);
        EXPECT_NEAR(capsules[1].mTo.z(), feet.z() + 64.f * 0.7f, 0.01f);
        for (const SceneUtil::ActorCapsule& capsule : capsules)
            EXPECT_EQ(capsule.mTo.w(), 1.f);
    }

    TEST(ActorCapsules, LaysALowBodyAlongItsFacing)
    {
        const osg::Vec3f feet;
        // Wider than tall, and turned east.
        const osg::Vec3f extents(30.f, 45.f, 12.f);
        const osg::Quat facing(osg::PI_2, osg::Vec3f(0.f, 0.f, 1.f));
        const auto capsules = SceneUtil::actorCapsules(feet, facing, extents, 0.5f);
        const float girth = std::sqrt(30.f * 30.f + 45.f * 45.f);
        const osg::Vec3f ahead = facing * osg::Vec3f(0.f, 1.f, 0.f);
        const osg::Vec3f spine(0.f, 0.f, 12.f * 1.3f);
        const osg::Vec3f back = spine - ahead * (girth * 0.5f);
        const osg::Vec3f front = spine + ahead * (girth * 0.5f);
        EXPECT_NEAR(capsules[0].mFrom.x(), back.x(), 0.01f);
        EXPECT_NEAR(capsules[0].mFrom.z(), back.z(), 0.01f);
        EXPECT_NEAR(capsules[0].mTo.x(), front.x(), 0.01f);
        EXPECT_NEAR(capsules[0].mFrom.w(), 12.f * 0.7f, 0.01f);
        for (const SceneUtil::ActorCapsule& capsule : capsules)
            EXPECT_EQ(capsule.mTo.w(), 0.5f);
    }
}
