#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/lightcontroller.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>

#include <components/esm3/refnum.hpp>
#include <components/misc/rng.hpp>
#include <components/settings/values.hpp>
#include <components/vulkan/bindings.hpp>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <osg/Camera>
#include <osg/DispatchCompute>
#include <osg/FrameStamp>
#include <osg/Matrixf>
#include <osg/NodeVisitor>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderStage>
#include <osgUtil/StateGraph>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <set>
#include <vector>

namespace
{
    using SceneUtil::LightManager;
    using SceneUtil::LightSettings;
    using SceneUtil::LightSource;

    osg::ref_ptr<LightSource> makeLight(float radius, bool distant = false, std::uint64_t pagedId = 0)
    {
        osg::ref_ptr<LightSource> source = new LightSource;
        source->setLight(SceneUtil::Light{});
        source->setRadius(radius);
        source->setDistant(distant);
        source->setPagedId(pagedId);
        return source;
    }

    class LightControllerTest : public testing::Test
    {
    protected:
        Misc::Rng::Generator mSavedRandom = Misc::Rng::getGenerator();
        osg::ref_ptr<LightSource> mSource = makeLight(64.f);
        osg::ref_ptr<LightSource> mOther = makeLight(64.f);

        ~LightControllerTest() override { Misc::Rng::getGenerator() = mSavedRandom; }

        static std::vector<double> times(double rate, double seconds)
        {
            std::vector<double> result;
            const int frames = static_cast<int>(std::lround(rate * seconds));
            result.reserve(static_cast<std::size_t>(frames) + 1);
            for (int frame = 0; frame <= frames; ++frame)
                result.push_back(frame / rate);
            return result;
        }

        static std::vector<float> sample(LightSource& source, SceneUtil::LightController::LightType type,
            const std::vector<double>& times, float fade = 1.f)
        {
            Misc::Rng::getGenerator().seed(42);
            osg::ref_ptr<SceneUtil::LightController> controller = new SceneUtil::LightController;
            controller->setType(type);
            controller->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
            controller->setSpecular(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
            source.setActorFade(fade);
            osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
            osg::NodeVisitor visitor(osg::NodeVisitor::UPDATE_VISITOR, osg::NodeVisitor::TRAVERSE_ALL_CHILDREN);
            visitor.setFrameStamp(stamp);
            std::vector<float> result;
            result.reserve(times.size());
            for (std::size_t frame = 0; frame < times.size(); ++frame)
            {
                stamp->setFrameNumber(static_cast<unsigned int>(frame));
                stamp->setSimulationTime(times[frame]);
                visitor.setTraversalNumber(static_cast<unsigned int>(frame));
                (*controller)(&source, &visitor);
                result.push_back(source.getLight(frame)->getDiffuse().r());
            }
            return result;
        }
    };

    TEST_F(LightControllerTest, StaysBoundedAndSmooth)
    {
        const std::vector<float> values = sample(*mSource, SceneUtil::LightController::LT_Flicker, times(120., 60.));
        const auto [lowest, highest] = std::minmax_element(values.begin(), values.end());
        EXPECT_GE(*lowest, 0.5f);
        EXPECT_LE(*highest, 0.75f);
        const float mean = std::accumulate(values.begin(), values.end(), 0.f) / static_cast<float>(values.size());
        EXPECT_NEAR(mean, 0.625f, 0.035f);
        for (std::size_t i = 1; i < values.size(); ++i)
            EXPECT_LE(std::abs(values[i] - values[i - 1]), 0.025f);
    }

    TEST_F(LightControllerTest, MatchesAcrossFrameRates)
    {
        const std::vector<float> at30 = sample(*mSource, SceneUtil::LightController::LT_Flicker, times(30., 6.));
        const std::vector<float> at60 = sample(*mSource, SceneUtil::LightController::LT_Flicker, times(60., 6.));
        const std::vector<float> at120 = sample(*mSource, SceneUtil::LightController::LT_Flicker, times(120., 6.));
        for (std::size_t halfSecond = 0; halfSecond <= 12; ++halfSecond)
        {
            EXPECT_NEAR(at30[halfSecond * 15], at60[halfSecond * 30], 2e-4f);
            EXPECT_NEAR(at30[halfSecond * 15], at120[halfSecond * 60], 2e-4f);
        }
    }

    TEST_F(LightControllerTest, DoublesSlowDurations)
    {
        const std::vector<float> fast = sample(*mSource, SceneUtil::LightController::LT_Flicker, times(60., 4.));
        const std::vector<float> slow = sample(*mSource, SceneUtil::LightController::LT_FlickerSlow, times(60., 8.));
        for (std::size_t quarterSecond = 0; quarterSecond <= 16; ++quarterSecond)
            EXPECT_NEAR(fast[quarterSecond * 15], slow[quarterSecond * 30], 2e-4f);
    }

    TEST_F(LightControllerTest, VariesIndependentLights)
    {
        const std::vector<double> at = times(60., 3.);
        const std::vector<float> first = sample(*mSource, SceneUtil::LightController::LT_Flicker, at);
        const std::vector<float> second = sample(*mOther, SceneUtil::LightController::LT_Flicker, at);
        float separation = 0.f;
        for (std::size_t i = 0; i < first.size(); ++i)
            separation = std::max(separation, std::abs(first[i] - second[i]));
        EXPECT_GT(separation, 0.01f);
    }

    TEST_F(LightControllerTest, KeepsPauseAndFade)
    {
        std::vector<double> paused = times(60., 0.5);
        paused.insert(paused.end(), 30, paused.back());
        const std::vector<float> still = sample(*mSource, SceneUtil::LightController::LT_Flicker, paused);
        EXPECT_FLOAT_EQ(still[30], still.back());

        const std::vector<double> at = times(60., 3.);
        const std::vector<float> full = sample(*mSource, SceneUtil::LightController::LT_Flicker, at);
        const std::vector<float> faded = sample(*mSource, SceneUtil::LightController::LT_Flicker, at, 0.4f);
        for (std::size_t i = 0; i < full.size(); ++i)
            EXPECT_NEAR(faded[i], full[i] * 0.4f, 1e-6f);
    }

    TEST_F(LightControllerTest, PreservesNormalAndPulses)
    {
        const std::vector<double> at = times(15., 0.4);
        EXPECT_THAT(sample(*mSource, SceneUtil::LightController::LT_Normal, at), testing::Each(testing::FloatEq(1.f)));

        const std::array<float, 7> pulse{ 0.675f, 0.675f, 0.65f, 0.60625f, 0.5484375f, 0.4800781f, 0.4038086f };
        const std::array<float, 7> slow{ 0.675f, 0.675f, 0.6625f, 0.640625f, 0.6117188f, 0.5775391f, 0.5394043f };
        const std::vector<float> pulseValues = sample(*mSource, SceneUtil::LightController::LT_Pulse, at);
        const std::vector<float> slowValues = sample(*mSource, SceneUtil::LightController::LT_PulseSlow, at);
        for (std::size_t i = 0; i < at.size(); ++i)
        {
            EXPECT_NEAR(pulseValues[i], pulse[i], 1e-6f);
            EXPECT_NEAR(slowValues[i], slow[i], 1e-6f);
        }
    }

    struct GridFixture
    {
        osg::ref_ptr<LightManager> mManager;
        osg::ref_ptr<osg::Camera> mCamera = new osg::Camera;
        osg::ref_ptr<osgUtil::RenderStage> mStage = new osgUtil::RenderStage;
        osg::ref_ptr<osgUtil::CullVisitor> mCull = new osgUtil::CullVisitor;
        osg::ref_ptr<osg::RefMatrix> mView = new osg::RefMatrix;
        osg::ref_ptr<osg::FrameStamp> mStamp = new osg::FrameStamp;
        std::vector<osg::ref_ptr<LightSource>> mSources;
        std::vector<osg::Vec3f> mPositions;

        explicit GridFixture(unsigned int frame, bool distant = false, int maxLights = 8, bool clustered = false)
        {
            mManager = new LightManager(
                LightSettings{
                    .mClusteredLighting = clustered, .mMaxLights = maxLights, .mSupportsClustered = clustered },
                nullptr);
            mManager->setDistantLightsEnabled(distant);
            mStamp->setFrameNumber(frame);
            mStage->setCamera(mCamera);
            mCull->setFrameStamp(mStamp);
            mCull->setRenderStage(mStage);
            mManager->update(frame);
        }

        void addLight(const osg::Vec3f& position, float radius, unsigned int frame)
        {
            osg::ref_ptr<LightSource> source = makeLight(radius);
            mManager->addLight(source, osg::Matrixf::translate(position), frame);
            mSources.push_back(source);
            mPositions.push_back(position);
        }

        std::set<int> query(const osg::BoundingSphere& bound, unsigned int frame)
        {
            LightManager::LightList out;
            mManager->getLightsIntersecting(mCull, mView, frame, bound, out);
            std::set<int> ids;
            for (const auto* light : out)
                ids.insert(light->mLightSource->getId());
            EXPECT_EQ(out.size(), ids.size());
            return ids;
        }

        std::vector<int> limited(
            const osg::BoundingSphere& bound, unsigned int frame, const std::set<LightSource*>* ignored = nullptr)
        {
            LightManager::LightList out;
            mManager->getLightsIntersecting(mCull, mView, frame, bound, out);
            mManager->limitLightList(bound, ignored, out);
            std::vector<int> ids;
            for (const auto* light : out)
                ids.push_back(light->mLightSource->getId());
            return ids;
        }

        std::set<int> bruteForce(const osg::BoundingSphere& bound) const
        {
            std::set<int> ids;
            for (std::size_t i = 0; i < mSources.size(); ++i)
            {
                const float reach = bound.radius() + mSources[i]->getRadius();
                if ((mPositions[i] - bound.center()).length() < reach)
                    ids.insert(mSources[i]->getId());
            }
            return ids;
        }
    };

    TEST(SceneUtilLightManager, fadesFixtureRank)
    {
        GridFixture fixture(1, false, 64, true);
        fixture.mManager->setShadowMasks(true);
        fixture.mManager->setWorldShadows(true);
        fixture.mManager->processChangedSettings(1.f, 0.f, 0.85f);
        fixture.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        fixture.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 8192)));
        fixture.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        for (int i = 0; i < 7; ++i)
            fixture.addLight(osg::Vec3f(i * 8.f, 0.f, -100.f), 800.f, 1);
        fixture.addLight(osg::Vec3f(-100.f, 0.f, -400.f), 800.f, 1);
        fixture.addLight(osg::Vec3f(100.f, 0.f, -400.f), 800.f, 1);
        for (const auto& source : fixture.mSources)
            source->setFixture(osg::Vec4f(0.f, 0.f, -1.f, 0.5f), osg::Vec2f(10.f, 256.f));
        auto* cull = dynamic_cast<SceneUtil::LightManagerCullCallback*>(fixture.mManager->getCullCallback());
        ASSERT_NE(cull, nullptr);
        std::vector<unsigned int> world(std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords);
        std::iota(world.begin(), world.end(), 1000u);
        unsigned int frame = 1;
        const auto weights = [&](float eye, std::size_t count) {
            ++frame;
            fixture.mManager->update(frame);
            fixture.mManager->setWorldRecords(frame, world);
            fixture.mView = new osg::RefMatrix(osg::Matrixd::translate(-eye, 0.f, 0.f));
            fixture.mCamera->setViewMatrix(*fixture.mView);
            for (std::size_t i = 0; i < count; ++i)
            {
                fixture.mManager->addLight(fixture.mSources[i], osg::Matrixf::translate(fixture.mPositions[i]), frame);
                fixture.mSources[i]->setShadowMask(frame, static_cast<unsigned int>(i + 1));
            }
            fixture.mManager->getLightsInViewSpace(fixture.mCull, fixture.mView, frame);
            // Cluster selection needs an uploaded-light buffer.
            cull->mCache[fixture.mCamera].mGPULights[frame % 2]
                = new osg::BufferTemplate<std::vector<SceneUtil::PointLight>>;
            const auto view = fixture.mManager->clusterView(fixture.mCamera, frame);
            constexpr std::size_t cones = 1 + LightManager::sFixtureLights * LightManager::sFixtureWords;
            const std::size_t head = cones + world.size();
            std::array<float, 9> result{};
            EXPECT_EQ(view.mIds.size(), count);
            EXPECT_EQ(view.mMasks.size(), head + count);
            if (view.mMasks.size() != head + count)
                return result;
            EXPECT_EQ(view.mMasks[0], std::min(count, LightManager::sFixtureLights));
            EXPECT_TRUE(std::equal(world.begin(), world.end(), view.mMasks.begin() + cones));
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto id = std::find(view.mIds.begin(), view.mIds.end(), fixture.mSources[i]->getId());
                EXPECT_NE(id, view.mIds.end());
                if (id != view.mIds.end())
                {
                    EXPECT_EQ(view.mMasks[head + std::distance(view.mIds.begin(), id)], i + 1);
                }
            }
            for (unsigned int i = 0; i < view.mMasks[0]; ++i)
            {
                const std::size_t base = 1 + i * LightManager::sFixtureWords;
                const unsigned int light = view.mMasks[base];
                EXPECT_LT(light, view.mIds.size());
                if (light >= view.mIds.size())
                    continue;
                for (std::size_t j = 0; j < count; ++j)
                    if (view.mIds[light] == fixture.mSources[j]->getId())
                        std::memcpy(&result[j], &view.mMasks[base + LightManager::sFixtureWords - 1], sizeof(float));
            }
            return result;
        };
        for (const std::size_t count : { 0u, 1u, 8u })
        {
            const auto full = weights(400.f, count);
            for (std::size_t i = 0; i < count; ++i)
                EXPECT_FLOAT_EQ(full[i], 1.f);
        }
        for (const float direction : { -1.f, 1.f })
        {
            const std::size_t target = direction < 0.f ? 7 : 8;
            EXPECT_FLOAT_EQ(weights(direction * 400.f, 9)[target], 1.f);
            const float fading = weights(direction * 30.f, 9)[target];
            EXPECT_GT(fading, 0.f);
            EXPECT_LT(fading, 1.f);
            EXPECT_LT(weights(direction, 9)[target], 0.001f);
            EXPECT_FLOAT_EQ(weights(-direction, 9)[target], 0.f);
            EXPECT_LT(weights(direction, 9)[target], 0.001f);
            EXPECT_NEAR(weights(direction * 30.f, 9)[target], fading, 1e-6f);
            EXPECT_FLOAT_EQ(weights(direction * 400.f, 9)[target], 1.f);
        }
    }

    TEST(SceneUtilLightManager, skipsNegativeFixtureCones)
    {
        GridFixture fixture(1, false, 64, true);
        fixture.mManager->setShadowMasks(true);
        fixture.mManager->processChangedSettings(1.f, 0.f, 0.85f);
        fixture.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        fixture.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 8192)));
        fixture.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        fixture.addLight(osg::Vec3f(0.f, 0.f, -100.f), 800.f, 1);
        fixture.addLight(osg::Vec3f(8.f, 0.f, -100.f), 800.f, 1);
        for (const auto& source : fixture.mSources)
            source->setFixture(osg::Vec4f(0.f, 0.f, -1.f, 0.5f), osg::Vec2f(10.f, 256.f));
        fixture.mSources[0]->setNegative(true);
        auto* cull = dynamic_cast<SceneUtil::LightManagerCullCallback*>(fixture.mManager->getCullCallback());
        ASSERT_NE(cull, nullptr);
        fixture.mManager->getLightsInViewSpace(fixture.mCull, fixture.mView, 1);
        cull->mCache[fixture.mCamera].mGPULights[1] = new osg::BufferTemplate<std::vector<SceneUtil::PointLight>>;
        const auto view = fixture.mManager->clusterView(fixture.mCamera, 1);
        ASSERT_EQ(view.mIds.size(), 2u);
        // Only the lamp keeps its cone.
        ASSERT_EQ(view.mMasks[0], 1u);
        ASSERT_LT(view.mMasks[1], view.mIds.size());
        EXPECT_EQ(view.mIds[view.mMasks[1]], fixture.mSources[1]->getId());
    }

    TEST(SceneUtilLightManager, packsMeshlessFogFlag)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, true, 8, true);
        fixture.mManager->setShadowMasks(true);
        fixture.mManager->setSunlight(std::make_shared<SceneUtil::Light>());
        fixture.mManager->setDistantPixelScale(720.f);
        fixture.mCull->setTraversalNumber(frame);
        fixture.mCull->setStateGraph(new osgUtil::StateGraph);
        fixture.mStage->setInitialViewMatrix(fixture.mView);
        fixture.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        fixture.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 8192)));
        fixture.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        fixture.addLight(osg::Vec3f(0.f, 0.f, -100.f), 800.f, frame);
        fixture.addLight(osg::Vec3f(8.f, 0.f, -100.f), 800.f, frame);
        fixture.mSources[0]->setEmpty(true);
        fixture.mSources[1]->setEmpty(false);
        for (const auto& source : fixture.mSources)
            source->getLight(frame)->setAmbient(osg::Vec4f(0.1f, 0.2f, 0.3f, 0.4f));
        auto* cull = dynamic_cast<SceneUtil::LightManagerCullCallback*>(fixture.mManager->getCullCallback());
        ASSERT_NE(cull, nullptr);
        auto& cache = cull->mCache[fixture.mCamera];
        cache.mClusterComputeNode[frame] = new osg::DispatchCompute;
        cache.mClusterComputeNode[frame]->getOrCreateStateSet()->addUniform(
            new osg::Uniform("inverseProjectionMatrix", osg::Matrixf{}));
        cache.mCullComputeNode[frame] = new osg::DispatchCompute;
        (*cull)(fixture.mManager, fixture.mCull);
        const auto cluster = fixture.mManager->clusterView(fixture.mCamera, frame);
        ASSERT_EQ(cluster.mIds.size(), 2u);
        const auto& lights = cache.mGPULights[frame]->getData();
        ASSERT_EQ(lights.size(), 2u);
        for (std::size_t i = 0; i < lights.size(); ++i)
        {
            EXPECT_FLOAT_EQ(lights[i].mAmbient.w(), cluster.mIds[i] == fixture.mSources[0]->getId() ? 1.f : 0.f);
            EXPECT_EQ(osg::Vec3f(lights[i].mAmbient.x(), lights[i].mAmbient.y(), lights[i].mAmbient.z()),
                osg::Vec3f(0.1f, 0.2f, 0.3f));
        }
    }

    TEST(SceneUtilLightManager, rebuildsViewWithoutUpdate)
    {
        GridFixture fixture(1);
        fixture.addLight(osg::Vec3f(), 64.f, 1);
        const int id = fixture.mSources[0]->getId();
        ASSERT_EQ(fixture.mManager->getLightsInViewSpace(fixture.mCull, fixture.mView, 1).size(), 1u);
        ASSERT_EQ(fixture.query(osg::BoundingSphere(osg::Vec3f(), 1.f), 1), std::set{ id });
        // A screenshot frame culls before its update traversal.
        fixture.mView->set(osg::Matrixf::translate(1000.f, 0.f, 0.f));
        EXPECT_EQ(fixture.mManager->getLightsInViewSpace(fixture.mCull, fixture.mView, 2).size(), 1u);
        EXPECT_EQ(fixture.query(osg::BoundingSphere(osg::Vec3f(1000.f, 0.f, 0.f), 1.f), 2), std::set{ id });
    }

    TEST(SceneUtilLightGrid, matchesBruteForce)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame);
        for (int x = 0; x < 3; ++x)
            for (int y = 0; y < 3; ++y)
                for (int z = 0; z < 3; ++z)
                    fixture.addLight(osg::Vec3f(x * 512.f, y * 512.f, z * 512.f), 96.f, frame);
        for (const osg::BoundingSphere& bound :
            { osg::BoundingSphere({ 512, 512, 512 }, 64), osg::BoundingSphere({ 512, 512, 512 }, 700),
                osg::BoundingSphere({ 512, 512, 512 }, 4096), osg::BoundingSphere({ 4096, 4096, 4096 }, 32) })
        {
            SCOPED_TRACE(bound.radius());
            const auto expected = fixture.bruteForce(bound);
            EXPECT_EQ(fixture.query(bound, frame), expected);
            EXPECT_EQ(fixture.query(bound, frame), expected);
        }
        EXPECT_EQ(fixture.query(osg::BoundingSphere({ 512, 512, 512 }, 4096), frame).size(), 27u);
        EXPECT_TRUE(fixture.query(osg::BoundingSphere({ 4096, 4096, 4096 }, 32), frame).empty());
    }

    TEST(SceneUtilLightGrid, hidesDistantLightsWhileDisabled)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const osg::ref_ptr<LightSource> source = makeLight(64.f);
        source->setDistant(true);

        fixture.mManager->setDistantLightsEnabled(true);
        fixture.mManager->addDistantBound(source, bound, frame);
        fixture.mManager->update(frame + 1);
        EXPECT_EQ(fixture.query(bound, frame + 1), std::set{ source->getId() });

        fixture.mManager->setDistantLightsEnabled(false);
        fixture.mManager->update(frame + 2);
        EXPECT_TRUE(fixture.query(bound, frame + 2).empty());

        fixture.mManager->setDistantLightsEnabled(true);
        fixture.mManager->update(frame + 3);
        EXPECT_EQ(fixture.query(bound, frame + 3), std::set{ source->getId() });
    }

    TEST(SceneUtilLightManager, lightsThroughClustersWhenRequired)
    {
        const auto clustered = [](bool setting, bool required) {
            const osg::ref_ptr<LightManager> manager = new LightManager(
                LightSettings{
                    .mClusteredLighting = setting, .mSupportsClustered = true, .mRequiresClustered = required },
                nullptr);
            return manager->getClusteredLighting();
        };
        EXPECT_TRUE(clustered(false, true));
        EXPECT_TRUE(clustered(true, true));
        EXPECT_TRUE(clustered(true, false));
        EXPECT_FALSE(clustered(false, false));
    }

    TEST(SceneUtilLightManager, keepsClustersWhenRequired)
    {
        const osg::ref_ptr<LightManager> required
            = new LightManager(LightSettings{ .mSupportsClustered = true, .mRequiresClustered = true }, nullptr);
        // The settings window turns the user setting off.
        required->enableClustered(false);
        EXPECT_TRUE(required->getClusteredLighting());

        const osg::ref_ptr<LightManager> chosen
            = new LightManager(LightSettings{ .mClusteredLighting = true, .mSupportsClustered = true }, nullptr);
        chosen->enableClustered(false);
        EXPECT_FALSE(chosen->getClusteredLighting());
    }

    TEST(SceneUtilLightManager, reconfiguresBackend)
    {
        constexpr int maxLights = 12;
        const osg::ref_ptr<LightManager> manager = new LightManager(
            LightSettings{ .mMaxLights = maxLights, .mSupportsClustered = true, .mRequiresClustered = true }, nullptr);
        EXPECT_TRUE(manager->getClusteredLighting());

        manager->configureBackend(false, false);
        EXPECT_FALSE(manager->getClusteredLighting());
        EXPECT_EQ(manager->getMaxLights(), maxLights);

        const osg::Uniform* const buffer = manager->getStateSet()->getUniform("LightBuffer");
        ASSERT_NE(buffer, nullptr);
        EXPECT_EQ(buffer->getNumElements(), maxLights);
    }

    TEST(SceneUtilDepth, changesDirection)
    {
        const bool original = SceneUtil::AutoDepth::isReversed();
        SceneUtil::AutoDepth::setReversed(true);
        EXPECT_TRUE(SceneUtil::AutoDepth::isReversed());
        SceneUtil::AutoDepth::setReversed(false);
        EXPECT_FALSE(SceneUtil::AutoDepth::isReversed());
        SceneUtil::AutoDepth::setReversed(original);
    }

    TEST(SceneUtilLightGrid, matchesBruteForceWithNonFiniteLights)
    {
        constexpr unsigned int frame = 1;
        constexpr float nan = std::numeric_limits<float>::quiet_NaN();
        constexpr float inf = std::numeric_limits<float>::infinity();
        GridFixture fixture(frame);
        // No distance fade, so far lights reach the grid.
        fixture.mManager->processChangedSettings(1.f, 0.f, 0.f);
        fixture.addLight(osg::Vec3f(), 96.f, frame);
        fixture.addLight(osg::Vec3f(nan, nan, nan), 96.f, frame);
        fixture.addLight(osg::Vec3f(inf, 0.f, 0.f), 96.f, frame);
        // Their box spans more than a float holds.
        fixture.addLight(osg::Vec3f(3e38f, 0.f, 0.f), 96.f, frame);
        fixture.addLight(osg::Vec3f(-3e38f, 0.f, 0.f), 96.f, frame);
        const std::vector<LightManager::LightSourceViewBound>& lights
            = fixture.mManager->getLightsInViewSpace(fixture.mCull, fixture.mView, frame);
        ASSERT_EQ(lights.size(), 5u);
        for (const osg::BoundingSphere& bound :
            { osg::BoundingSphere({ 0, 0, 0 }, 64), osg::BoundingSphere({ 3e38f, 0, 0 }, 64),
                osg::BoundingSphere({ nan, nan, nan }, 64), osg::BoundingSphere({ 0, 0, 0 }, inf) })
        {
            SCOPED_TRACE(bound.center().x());
            std::set<int> expected;
            for (const LightManager::LightSourceViewBound& light : lights)
                if (light.mViewBound.intersects(bound))
                    expected.insert(light.mLightSource->getId());
            EXPECT_EQ(fixture.query(bound, frame), expected);
        }
        EXPECT_EQ(fixture.query(osg::BoundingSphere({ 0, 0, 0 }, inf), frame).size(), 3u);
    }

    TEST(SceneUtilLightGrid, sizesLightsFromTheSceneCamera)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, true, 8, true);
        const osg::Vec3f position(0.f, 0.f, -2048.f);
        fixture.mManager->setDistantPixelScale(720.f);
        fixture.addLight(position, 96.f, frame);
        // A slot cell is small.
        fixture.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        fixture.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 8192)));
        fixture.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);

        const osg::BoundingSphere bound(position, 64.f);
        EXPECT_EQ(fixture.query(bound, frame), std::set{ fixture.mSources.front()->getId() });
    }

    TEST(SceneUtilLightGrid, tracksClusterRangePerBuffer)
    {
        SceneUtil::LightManagerCullCallback::ViewData view;
        const osg::Matrixd projection;

        EXPECT_TRUE(view.updateCluster(0, 8192.f, projection));
        EXPECT_TRUE(view.updateCluster(1, 8192.f, projection));
        EXPECT_FALSE(view.updateCluster(0, 8192.f, projection));
        EXPECT_FALSE(view.updateCluster(1, 8192.f, projection));
        EXPECT_TRUE(view.updateCluster(0, 16384.f, projection));
        EXPECT_TRUE(view.updateCluster(1, 16384.f, projection));
    }

    struct DistanceFixture
    {
        GridFixture mGrid{ 1, true, 8, true };
        std::array<osg::ref_ptr<LightSource>, 3> mSources{ makeLight(96.f), makeLight(96.f), makeLight(96.f) };
        std::array<float, 3> mDepths;

        explicit DistanceFixture(const std::array<float, 3>& depths)
            : mDepths(depths)
        {
            // Every light spans enough pixels.
            mGrid.mManager->setDistantPixelScale(1e6f);
            mGrid.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
            mGrid.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 1e5)));
            mGrid.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        }

        /// The lights one frame keeps in view.
        const std::vector<LightManager::LightSourceViewBound>& view(
            unsigned int frame, float multiplier, float distance, float fadeStart)
        {
            LightManager& manager = *mGrid.mManager;
            manager.processChangedSettings(multiplier, distance, fadeStart);
            manager.update(frame);
            for (std::size_t i = 0; i < mSources.size(); ++i)
            {
                manager.addLight(mSources[i], osg::Matrixf::translate(0.f, 0.f, -mDepths[i]), frame);
                mSources[i]->getLight(frame)->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
            }
            return manager.getLightsInViewSpace(mGrid.mCull, mGrid.mView, frame);
        }

        /// Each light's diffuse, zero when dropped.
        std::vector<float> diffuse(unsigned int frame, float distance, float fadeStart)
        {
            std::vector<float> result(mSources.size(), 0.f);
            for (const auto& bound : view(frame, 1.f, distance, fadeStart))
                for (std::size_t i = 0; i < mSources.size(); ++i)
                    if (bound.mLightSource == mSources[i])
                        result[i] = mSources[i]->getLight(frame)->getDiffuse().x();
            return result;
        }

        /// Each light's view radius, zero when dropped.
        std::vector<float> radii(unsigned int frame, float multiplier)
        {
            std::vector<float> result(mSources.size(), 0.f);
            for (const auto& bound : view(frame, multiplier, 0.f, 0.85f))
                for (std::size_t i = 0; i < mSources.size(); ++i)
                    if (bound.mLightSource == mSources[i])
                        result[i] = bound.mViewBound.radius();
            return result;
        }
    };

    TEST(SceneUtilLightDistance, fadesClusteredLights)
    {
        DistanceFixture fixture({ 1024.f, 3072.f, 5120.f });
        EXPECT_EQ(fixture.diffuse(2, 4096.f, 0.5f), (std::vector<float>{ 1.f, 0.5f, 0.f }));
        // A settings change applies on the next frame.
        EXPECT_EQ(fixture.diffuse(3, 4096.f, 0.75f), (std::vector<float>{ 1.f, 1.f, 0.f }));
        EXPECT_EQ(fixture.diffuse(4, 0.f, 0.75f), (std::vector<float>{ 1.f, 1.f, 1.f }));
    }

    TEST(SceneUtilLightDistance, fadesFarLightsAtTheDefault)
    {
        const float shipped = LightSettings{}.mMaximumLightDistance;
        EXPECT_EQ(Settings::shaders().mMaximumLightDistance.get(), shipped);
        DistanceFixture fixture({ 1024.f, 4096.f, 20000.f });
        fixture.mGrid.mManager->setDistantLightRange(81920.f);
        // Zero keeps far lights out to the view distance.
        EXPECT_EQ(fixture.diffuse(2, 0.f, 0.85f), (std::vector<float>{ 1.f, 1.f, 1.f }));
        EXPECT_EQ(fixture.mGrid.mManager->getClusterFar(), 81920.f);
        // The default is one cell, as without distant lights.
        EXPECT_EQ(fixture.diffuse(3, shipped, 0.85f), (std::vector<float>{ 1.f, 1.f, 0.f }));
        EXPECT_EQ(fixture.mGrid.mManager->getClusterFar(), shipped);
        EXPECT_EQ(fixture.diffuse(4, 2048.f, 0.5f), (std::vector<float>{ 1.f, 0.f, 0.f }));
        // Without distant lights the default fades.
        fixture.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_EQ(fixture.diffuse(5, shipped, 0.85f), (std::vector<float>{ 1.f, 1.f, 0.f }));
    }

    TEST(SceneUtilLightDistance, slider_top_is_continuous)
    {
        DistanceFixture fixture({ 1024.f, 4096.f, 20000.f });
        LightManager& manager = *fixture.mGrid.mManager;
        manager.setDistantLightRange(327680.f);
        const std::vector<float> below = fixture.diffuse(2, 8191.f, 0.85f);
        const float belowFar = manager.getClusterFar();
        // The slider maximum is a distance like its neighbour.
        EXPECT_EQ(fixture.diffuse(3, 8192.f, 0.85f), below);
        EXPECT_NEAR(manager.getClusterFar(), belowFar, 1.f);
    }

    TEST(SceneUtilLightRadius, appliesTheShippedMultiplier)
    {
        const float shipped = Settings::shaders().mLightRadiusMultiplier.get();
        EXPECT_EQ(shipped, 1.75f); // Preserve the custom host's shipped light reach.
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        using testing::Each;
        using testing::FloatNear;
        EXPECT_THAT(fixture.radii(2, shipped), Each(FloatNear(96.f * shipped, 0.01f)));
        EXPECT_EQ(fixture.mGrid.mManager->getPointLightRadiusMultiplier(), shipped);
        EXPECT_THAT(fixture.radii(3, 3.f), Each(FloatNear(288.f, 0.01f)));
        fixture.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_THAT(fixture.radii(4, shipped), Each(FloatNear(96.f * shipped, 0.01f)));
    }

    TEST(SceneUtilLightRadius, extendsCarriedLights)
    {
        const float shipped = Settings::shaders().mLightRadiusMultiplier.get();
        const float carried = Settings::shaders().mCarriedLightReachMultiplier.get();
        EXPECT_GT(carried, 1.f);
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        fixture.mSources[1]->setCarried(true);
        // A dark light keeps the shipped reach, held or not.
        fixture.mSources[2]->setCarried(true);
        fixture.mSources[2]->setNegative(true);
        fixture.mGrid.mManager->setCarriedReachMultiplier(carried);
        using testing::ElementsAre;
        using testing::FloatNear;
        EXPECT_THAT(fixture.radii(2, shipped),
            ElementsAre(FloatNear(96.f * shipped, 0.01f), FloatNear(96.f * shipped * carried, 0.01f),
                FloatNear(96.f * shipped, 0.01f)));
        // OpenGL treats held lights like placed ones.
        fixture.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_THAT(fixture.radii(3, shipped), testing::Each(FloatNear(96.f * shipped, 0.01f)));
    }

    TEST(SceneUtilLightRadius, extendsVulkanProjectiles)
    {
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        fixture.mSources[1]->setProjectile(true);
        fixture.mSources[2] = new LightSource(*fixture.mSources[1], osg::CopyOp::SHALLOW_COPY);
        unsigned int frame = 2;
        for (const float multiplier : { 1.f, SceneUtil::sDefaultLightRadiusMultiplier, 3.25f })
        {
            using testing::ElementsAre;
            using testing::FloatNear;
            EXPECT_THAT(fixture.radii(frame++, multiplier),
                ElementsAre(FloatNear(96.f * multiplier, 0.01f), FloatNear(192.f * multiplier, 0.01f),
                    FloatNear(192.f * multiplier, 0.01f)));
        }
        fixture.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_THAT(fixture.radii(frame, 1.f), testing::Each(testing::FloatNear(96.f, 0.01f)));
    }

    TEST(SceneUtilLightRadius, marksTheFirstPersonLightForTheFog)
    {
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        const LightManager& manager = *fixture.mGrid.mManager;
        fixture.mSources[1]->setFirstPerson(true);
        fixture.mSources[2]->setCarried(true);
        fixture.mSources[2]->setFirstPerson(true);
        fixture.mGrid.mManager->setCarriedReachMultiplier(2.f);
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[0]), 1.f);
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[1]), -1.f);
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[2]), -0.5f);
        // OpenGL keeps the record's fourth word.
        fixture.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[2]), 1.f);
    }

    TEST(SceneUtilLightRadius, glowsHeldLightsAtThePlacedReach)
    {
        const float shipped = Settings::shaders().mLightRadiusMultiplier.get();
        const float carried = Settings::shaders().mCarriedLightReachMultiplier.get();
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        const LightManager& manager = *fixture.mGrid.mManager;
        fixture.mSources[1]->setCarried(true);
        fixture.mSources[2]->setCarried(true);
        fixture.mSources[2]->setNegative(true);
        fixture.mGrid.mManager->setCarriedReachMultiplier(carried);
        const std::vector<float> radii = fixture.radii(2, shipped);
        using testing::FloatNear;
        // Surfaces see the carried reach, the fog the placed one.
        EXPECT_THAT(radii[1], FloatNear(96.f * shipped * carried, 0.01f));
        EXPECT_THAT(radii[1] * manager.getFogWord(*fixture.mSources[1]), FloatNear(96.f * shipped, 0.01f));
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[0]), 1.f);
        // A dark light keeps its reach in both.
        EXPECT_EQ(manager.getFogWord(*fixture.mSources[2]), 1.f);
    }

    TEST(SceneUtilLightRadius, extendsAHeldLightEverywhere)
    {
        const float shipped = Settings::shaders().mLightRadiusMultiplier.get();
        DistanceFixture fixture({ 1024.f, 2048.f, 4096.f });
        fixture.mSources[1]->setCarried(true);
        // The vanilla fallback: linear, three over the radius.
        constexpr float own = 96.f;
        constexpr float linear = 3.f / own;
        for (const float carried : { 1.5f, 2.f, 4.f })
        {
            fixture.mGrid.mManager->setCarriedReachMultiplier(carried);
            const std::vector<float> radii = fixture.radii(2, shipped);
            // Never dimmer than placed, and lit past its pool.
            for (int step = 0; step < 100; ++step)
            {
                const float distance = radii[1] * static_cast<float>(step) / 100.f;
                const float placed = SceneUtil::physicalAttenuation(0.f, linear, 0.f, own, radii[0], distance);
                const float held = SceneUtil::physicalAttenuation(0.f, linear, 0.f, own, radii[1], distance);
                EXPECT_GE(held, placed) << carried << " at " << distance;
                EXPECT_GT(held, 0.f) << carried << " at " << distance;
            }
        }
    }

    /// Gothren's floor in Tel Aruhn, lit by lamps and darkened.
    struct FloorFixture
    {
        struct Placed
        {
            osg::ref_ptr<LightSource> mSource;
            osg::Vec3f mPosition;
            osg::Vec4f mColour;
        };

        /// Diffuse luminance a floor point takes, by sign.
        struct Share
        {
            float mPositive = 0.f;
            float mNegative = 0.f;
            /// From lights whose shared part holds the point.
            float mShared = 0.f;
        };

        GridFixture mGrid{ 1, true, 8, true };
        const osg::Vec3f mPoint{ 470.f, -385.f, 61.f };
        // Two lamp stands, a lantern, two dark lights overhead.
        std::array<Placed, 5> mLights{
            Placed{ makeLight(128.f), osg::Vec3f(574.4f, -508.5f, 212.f), osg::Vec4f(0.96f, 0.55f, 0.16f, 1.f) },
            Placed{ makeLight(128.f), osg::Vec3f(404.1f, -380.8f, 212.f), osg::Vec4f(0.96f, 0.55f, 0.16f, 1.f) },
            Placed{ makeLight(256.f), osg::Vec3f(516.9f, -402.8f, 423.f), osg::Vec4f(0.14f, 0.57f, 1.f, 1.f) },
            Placed{ makeLight(256.f), osg::Vec3f(543.6f, -424.2f, 667.4f), osg::Vec4f(-1.f, -1.f, -1.f, 1.f) },
            Placed{ makeLight(128.f), osg::Vec3f(597.2f, -309.f, 278.5f), osg::Vec4f(-1.f, -1.f, -1.f, 1.f) },
        };
        unsigned int mFrame = 1;

        FloorFixture()
        {
            mGrid.mManager->setDistantPixelScale(1e6f);
            mGrid.mCull->pushViewport(new osg::Viewport(0, 0, 16, 16));
            mGrid.mCull->pushProjectionMatrix(new osg::RefMatrix(osg::Matrixd::perspective(60, 1, 1, 1e5)));
            mGrid.mCull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
            for (const Placed& placed : mLights)
            {
                placed.mSource->setNegative(placed.mColour.r() < 0.f);
                for (unsigned int frame = 0; frame < 2; ++frame)
                {
                    // The vanilla fallback: linear, three over the radius.
                    SceneUtil::Light& light = *placed.mSource->getLight(frame);
                    light.setDiffuse(placed.mColour);
                    light.setConstantAttenuation(0.f);
                    light.setLinearAttenuation(3.f / placed.mSource->getRadius());
                    light.setQuadraticAttenuation(0.f);
                }
            }
        }

        Share lit(float multiplier, bool physical) { return lit(multiplier, physical, mPoint); }

        Share lit(float multiplier, bool physical, const osg::Vec3f& point)
        {
            LightManager& manager = *mGrid.mManager;
            ++mFrame;
            manager.processChangedSettings(multiplier, 0.f, 0.85f);
            manager.update(mFrame);
            for (const Placed& placed : mLights)
                manager.addLight(placed.mSource, osg::Matrixf::translate(placed.mPosition), mFrame);
            Share share;
            for (const auto& bound : manager.getLightsInViewSpace(mGrid.mCull, mGrid.mView, mFrame))
            {
                const SceneUtil::Light& light = *bound.mLightSource->getLight(mFrame);
                const osg::Vec3f away = bound.mViewBound.center() - point;
                const float distance = away.length();
                const float radius = bound.mViewBound.radius();
                const float linear = light.getLinearAttenuation();
                float attenuation = 0.f;
                if (physical)
                    attenuation = SceneUtil::physicalAttenuation(
                        0.f, linear, 0.f, bound.mLightSource->getRadius(), radius, distance);
                else if (distance < radius)
                {
                    // What calcAttenuation's edge fade keeps.
                    const float edge = std::clamp((distance / radius - 0.75f) / 0.25f, 0.f, 1.f);
                    const float kept = (1.f - edge * edge) * (1.f - edge * edge);
                    attenuation = kept / (linear * distance);
                }
                const osg::Vec4f& diffuse = light.getDiffuse();
                const float luminance = 0.2126f * diffuse.r() + 0.7152f * diffuse.g() + 0.0722f * diffuse.b();
                const float term = luminance * std::max(away.z() / distance, 0.f) * attenuation;
                (term < 0.f ? share.mNegative : share.mPositive) += term;
                if (distance < SceneUtil::sPhysicalShared * bound.mLightSource->getRadius())
                    share.mShared += term;
            }
            return share;
        }
    };

    TEST(SceneUtilLightRadius, neverDarkensAFloorAsTheMultiplierRises)
    {
        const float shipped = Settings::shaders().mLightRadiusMultiplier.get();
        for (const bool physical : { true, false })
        {
            SCOPED_TRACE(physical ? "physical falloff" : "classic falloff");
            FloorFixture fixture;
            FloorFixture::Share previous = fixture.lit(shipped, physical);
            for (const float multiplier : { 3.25f, 5.f })
            {
                const FloorFixture::Share current = fixture.lit(multiplier, physical);
                // Shadows can take the lamps, never the dark lights.
                EXPECT_GE(current.mNegative, previous.mNegative) << multiplier;
                EXPECT_GE(current.mPositive + current.mNegative, previous.mPositive + previous.mNegative) << multiplier;
                previous = current;
            }
            // Under a lamp, inside its own pool, nothing brightens.
            const osg::Vec3f underLamp(404.1f, -380.8f, 152.f);
            const float shared = fixture.lit(shipped, physical, underLamp).mShared;
            EXPECT_GT(shared, 0.f);
            EXPECT_NEAR(fixture.lit(3.25f, physical, underLamp).mShared, shared, 1e-3f * shared);
        }
        // OpenGL scales dark lights as upstream does.
        FloorFixture opengl;
        opengl.mGrid.mManager->setDistantLightsEnabled(false);
        EXPECT_LT(opengl.lit(5.f, false).mNegative, opengl.lit(shipped, false).mNegative);
    }

    TEST(SceneUtilLightDistance, limitsClusterDepth)
    {
        const osg::ref_ptr<LightManager> manager = new LightManager(
            LightSettings{ .mMaximumLightDistance = 4096.f, .mSupportsClustered = true, .mRequiresClustered = true },
            nullptr);
        manager->setDistantLightsEnabled(true);
        manager->setDistantLightRange(81920.f);
        EXPECT_EQ(manager->getClusterFar(), 4096.f);
        // Zero lets paged lights reach the view distance.
        manager->processChangedSettings(1.f, 0.f, 0.85f);
        EXPECT_EQ(manager->getClusterFar(), 81920.f);
        manager->setDistantLightsEnabled(false);
        EXPECT_EQ(manager->getClusterFar(), 8192.f);
    }

    TEST(SceneUtilLightDistance, classic_cluster_depth)
    {
        const osg::ref_ptr<LightManager> manager = new LightManager(
            LightSettings{ .mMaximumLightDistance = 0.f, .mSupportsClustered = true, .mRequiresClustered = true },
            nullptr);
        manager->setDistantLightsEnabled(true);
        manager->setDistantLightRange(81920.f);
        for (const bool reach : { false, true, false })
        {
            SCOPED_TRACE(reach);
            manager->setVulkanReach(reach);
            for (const float distance : { 0.f, 4096.f, 20000.f })
            {
                manager->processChangedSettings(1.f, distance, 0.85f);
                const float expected = distance > 0.f ? distance : reach ? 81920.f : 8192.f;
                EXPECT_EQ(manager->getClusterFar(), expected);
            }
        }
        manager->setDistantLightsEnabled(false);
        manager->processChangedSettings(1.f, 0.f, 0.85f);
        for (const bool reach : { false, true })
        {
            manager->setVulkanReach(reach);
            EXPECT_EQ(manager->getClusterFar(), 8192.f);
        }
    }

    TEST(SceneUtilLightDistance, skipsFadedShadowLights)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere region(osg::Vec3f(), 16384.f);
        const osg::ref_ptr<LightSource> inside = makeLight(96.f);
        const osg::ref_ptr<LightSource> outside = makeLight(96.f);
        const osg::ref_ptr<LightSource> paged = makeLight(96.f, true, 42);
        const auto shadowed = [&](unsigned int frame, float distance) {
            fixture.mManager->processChangedSettings(1.f, distance, 0.85f);
            fixture.mManager->update(frame);
            fixture.mManager->addLight(inside, osg::Matrixf::translate(1024.f, 0.f, 0.f), frame);
            fixture.mManager->addLight(outside, osg::Matrixf::translate(5120.f, 0.f, 0.f), frame);
            fixture.mManager->addDistantBound(paged, osg::BoundingSphere(osg::Vec3f(0.f, 6144.f, 0.f), 96.f), frame);
            // A slot from an earlier frame clears.
            outside->setShadowMask(frame, 1u);
            std::vector<LightManager::LightSourceBound> lights;
            fixture.mManager->getShadowLights(frame, region, lights);
            EXPECT_EQ(outside->getShadowMask(frame), 0u);
            std::vector<const LightSource*> result;
            result.reserve(lights.size());
            for (const LightManager::LightSourceBound& light : lights)
                result.push_back(light.mLightSource.get());
            return result;
        };
        EXPECT_EQ(shadowed(2, 4096.f), (std::vector<const LightSource*>{ inside.get() }));
        EXPECT_EQ(shadowed(3, 0.f), (std::vector<const LightSource*>{ inside.get(), outside.get(), paged.get() }));
    }

    TEST(SceneUtilLightGrid, activationKeepsOneLight)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const auto distant = makeLight(64.f, true, 42);
        const auto active = makeLight(64.f, false, 42);
        fixture.mManager->addDistantBound(distant, bound, 1);
        fixture.mManager->update(2);
        ASSERT_EQ(fixture.query(bound, 2), std::set{ distant->getId() });
        fixture.mManager->addDistantBound(distant, bound, 2);

        for (unsigned int frame = 3; frame <= 8; ++frame)
        {
            SCOPED_TRACE(frame);
            fixture.mManager->update(frame);
            fixture.mManager->addLight(active, osg::Matrixf(), frame);
            EXPECT_EQ(fixture.query(bound, frame), std::set{ active->getId() });
        }
    }

    TEST(SceneUtilLightGrid, deactivationKeepsOneLight)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const osg::ref_ptr<LightSource> active = makeLight(64.f, false, 42);
        osg::ref_ptr<LightSource> distant = makeLight(64.f, true, 42);
        fixture.mManager->addLight(active, osg::Matrixf(), 1);
        ASSERT_EQ(fixture.query(bound, 1), std::set{ active->getId() });

        fixture.mManager->update(2);
        fixture.mManager->addDistantBound(distant, bound, 2);
        EXPECT_EQ(fixture.query(bound, 2), std::set{ distant->getId() });
        fixture.mManager->update(3);
        EXPECT_EQ(fixture.query(bound, 3), std::set{ distant->getId() });
    }

    TEST(SceneUtilLightGrid, deduplicatesPagedCopies)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const auto first = makeLight(64.f, true, 42);
        const auto second = makeLight(64.f, true, 42);
        fixture.mManager->addDistantBound(first, bound, 1);
        fixture.mManager->addDistantBound(second, bound, 1);
        fixture.mManager->update(2);
        EXPECT_EQ(fixture.query(bound, 2), std::set{ second->getId() });
    }

    TEST(SceneUtilLightGrid, prefersActiveDuringCull)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        std::set<int> expected;
        for (std::uint64_t id : { 3, 1, 2 })
        {
            const osg::ref_ptr<LightSource> active = makeLight(64.f, false, id);
            fixture.mManager->addLight(active, osg::Matrixf(), 1);
            expected.insert(active->getId());
            osg::ref_ptr<LightSource> distant = makeLight(64.f, true, id);
            fixture.mManager->addDistantBound(distant, bound, 1);
        }
        EXPECT_EQ(fixture.query(bound, 1), expected);
    }

    TEST(SceneUtilLightGrid, keepsCoincidentReferences)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const osg::ref_ptr<LightSource> active = makeLight(64.f, false, 1);
        fixture.mManager->addLight(active, osg::Matrixf(), 1);
        std::set<int> expected{ active->getId() };
        for (std::uint64_t id : { 0, 2 })
        {
            osg::ref_ptr<LightSource> distant = makeLight(64.f, true, id);
            fixture.mManager->addDistantBound(distant, bound, 1);
            expected.insert(distant->getId());
        }
        EXPECT_EQ(fixture.query(bound, 1), expected);
    }

    TEST(SceneUtilLightGrid, usesActiveTransform)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere origin(osg::Vec3f(), 64.f);
        const osg::BoundingSphere moved(osg::Vec3f(512.f, 0.f, 0.f), 64.f);
        osg::ref_ptr<LightSource> distant = makeLight(64.f, true, 42);
        fixture.mManager->addDistantBound(distant, origin, 1);
        const osg::ref_ptr<LightSource> active = makeLight(64.f, false, 42);
        fixture.mManager->addLight(active, osg::Matrixf::translate(moved.center()), 1);
        EXPECT_TRUE(fixture.query(origin, 1).empty());
        EXPECT_EQ(fixture.query(moved, 1), std::set{ active->getId() });
    }

    TEST(SceneUtilLightGrid, expiresPagedLights)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        osg::ref_ptr<LightSource> distant = makeLight(64.f, true, 42);
        fixture.mManager->addDistantBound(distant, bound, 1);
        ASSERT_EQ(fixture.query(bound, 1), std::set{ distant->getId() });
        for (unsigned int frame = 2; frame <= 5; ++frame)
        {
            fixture.mManager->update(frame);
            EXPECT_EQ(fixture.query(bound, frame), std::set{ distant->getId() });
        }
        fixture.mManager->update(6);
        EXPECT_TRUE(fixture.query(bound, 6).empty());
    }

    TEST(SceneUtilLightGrid, retainsEarlierViewSources)
    {
        GridFixture fixture(1, true);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        osg::ref_ptr<LightSource> first = makeLight(64.f, true, 42);
        fixture.mManager->addDistantBound(first, bound, 1);
        ASSERT_EQ(fixture.query(bound, 1), std::set{ first->getId() });
        const osg::observer_ptr<LightSource> observer(first);
        first = nullptr;

        osg::ref_ptr<LightSource> second = makeLight(64.f, true, 42);
        fixture.mManager->addDistantBound(second, bound, 1);
        const osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        fixture.mStage->setCamera(camera);
        EXPECT_EQ(fixture.query(bound, 1), std::set{ second->getId() });
        EXPECT_TRUE(observer.valid());
        fixture.mStage->setCamera(fixture.mCamera);
        ASSERT_TRUE(observer.valid());
        EXPECT_EQ(fixture.query(bound, 1), std::set{ observer->getId() });
        fixture.mManager->update(2);
        EXPECT_FALSE(observer.valid());
    }

    TEST(SceneUtilLightLimit, keepsEveryLightUnderTheLimit)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, false, 8);
        for (int step = 1; step <= 4; ++step)
            fixture.addLight(osg::Vec3f(step * 100.f, 0.f, 0.f), 512.f, frame);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        std::vector<int> expected;
        expected.reserve(fixture.mSources.size());
        for (const auto& source : fixture.mSources)
            expected.push_back(source->getId());
        EXPECT_EQ(fixture.limited(bound, frame), expected);
    }

    TEST(SceneUtilLightLimit, cutsByRadiusOverDistance)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, false, 2);
        // radius/distance squared: 0.0032, 0.005689, 0.0512, 0.0008
        fixture.addLight(osg::Vec3f(200.f, 0.f, 0.f), 128.f, frame);
        fixture.addLight(osg::Vec3f(300.f, 0.f, 0.f), 512.f, frame);
        fixture.addLight(osg::Vec3f(100.f, 0.f, 0.f), 512.f, frame);
        fixture.addLight(osg::Vec3f(400.f, 0.f, 0.f), 128.f, frame);
        const osg::BoundingSphere bound(osg::Vec3f(), 300.f);
        const std::vector<int> kept = fixture.limited(bound, frame);
        ASSERT_EQ(kept.size(), 2u);
        EXPECT_EQ(kept, (std::vector<int>{ fixture.mSources[2]->getId(), fixture.mSources[1]->getId() }));
    }

    TEST(SceneUtilLightLimit, dropsIgnoredSources)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, false, 8);
        for (int step = 1; step <= 3; ++step)
            fixture.addLight(osg::Vec3f(step * 100.f, 0.f, 0.f), 512.f, frame);
        const osg::BoundingSphere bound(osg::Vec3f(), 64.f);
        const std::set<LightSource*> ignored{ fixture.mSources[1].get() };
        EXPECT_EQ(fixture.limited(bound, frame, &ignored),
            (std::vector<int>{ fixture.mSources[0]->getId(), fixture.mSources[2]->getId() }));
    }

    TEST(SceneUtilLightLimit, keepsNothingOutOfReach)
    {
        constexpr unsigned int frame = 1;
        GridFixture fixture(frame, false, 8);
        fixture.addLight(osg::Vec3f(4096.f, 0.f, 0.f), 64.f, frame);
        EXPECT_TRUE(fixture.limited(osg::BoundingSphere(osg::Vec3f(), 64.f), frame).empty());
    }

    TEST(SceneUtilLightGrid, separatesContentFiles)
    {
        EXPECT_EQ(SceneUtil::pagedLightId(ESM::RefNum{ 42, -1 }), 0u);
        EXPECT_NE(SceneUtil::pagedLightId(ESM::RefNum{ 42, 0 }), 0u);
        EXPECT_NE(SceneUtil::pagedLightId(ESM::RefNum{ 42, 0 }), SceneUtil::pagedLightId(ESM::RefNum{ 42, 1 }));
    }

    TEST(PPLightBuffer, copies_lights_and_count_as_std140)
    {
        SceneUtil::PPLightBuffer buffer;
        SceneUtil::Light light;
        light.setPosition(osg::Vec4f(1, 2, 3, 1));
        light.setDiffuse(osg::Vec4f(0.5f, 0.25f, 0.125f, 1));
        light.setLinearAttenuation(0.5f);
        buffer.clear(7);
        buffer.setLight(7, &light, 64.f);
        buffer.updateCount(7);

        std::vector<std::byte> block(std::size_t{ SceneUtil::PPLightBuffer::sMaxPPLightsArraySize } * 16 + 16);
        buffer.copyTo(7, block);
        std::array<float, 12> values{};
        std::memcpy(values.data(), block.data(), sizeof(values));
        EXPECT_EQ(values[0], 1.f);
        EXPECT_EQ(values[2], 3.f);
        EXPECT_EQ(values[5], 0.25f);
        EXPECT_EQ(values[9], 0.5f);
        EXPECT_EQ(values[11], 64.f);
        std::int32_t count = 0;
        std::memcpy(
            &count, block.data() + std::size_t{ SceneUtil::PPLightBuffer::sMaxPPLightsArraySize } * 16, sizeof(count));
        EXPECT_EQ(count, 1);
    }
}
