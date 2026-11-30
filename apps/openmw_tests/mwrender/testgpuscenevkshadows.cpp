#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/weatherlight.hpp>
#include <apps/openmw/mwrender/skyutil.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/sceneutil/farshadow.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/horizon.hpp>
#include <components/terrain/morph.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Math>
#include <osg/Texture2D>
#include <osg/Vec2d>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    TEST(MWRenderSunRays, anchorKeepsOldRays)
    {
        const osg::Vec3d toSun(0.3, -0.5, 0.8);
        const osg::Vec3d anchor(43313.4, -404764.1, 417.);
        const osg::Vec3d eye = anchor + osg::Vec3d(517.3, -260.9, 88.4);
        const osg::Vec3d moved = Clockwork::moveRayAnchor(anchor, eye, toSun);
        // The new anchor sits on an old far ray.
        const float far = static_cast<float>(Clockwork::sSunRayFarSpacing / Clockwork::sSunRaySpacing);
        const osg::Vec2f shift = Clockwork::eyeOnRays(anchor, eye, toSun) - Clockwork::eyeOnRays(moved, eye, toSun);
        EXPECT_NEAR(shift.x() / far, std::round(shift.x() / far), 1e-3);
        EXPECT_NEAR(shift.y() / far, std::round(shift.y() / far), 1e-3);
        // It lies within half a far ray of the eye.
        const osg::Vec2f near = Clockwork::eyeOnRays(moved, eye, toSun);
        EXPECT_LE(std::abs(near.x()), far / 2.f + 1e-3f);
        EXPECT_LE(std::abs(near.y()), far / 2.f + 1e-3f);
        osg::Vec3d along = toSun;
        along.normalize();
        EXPECT_NEAR((eye - moved) * along, 0., 1e-6);
    }

    TEST(MWRenderWeatherLight, pulseMovesCascades)
    {
        const osg::Vec4f sun(1.f, 0.f, 0.f, 0.f);
        const osg::Vec4f colour(1.f, 1.f, 1.f, 1.f);
        osg::Vec3f flash(0.f, 1.f, 1.f);
        flash.normalize();
        auto light = std::make_shared<SceneUtil::Light>();
        const auto cascadeDirection = [&](float turn, float strength) {
            const Clockwork::LightningLight pulse = Clockwork::lightningLight(
                sun, colour, colour, colour, Lightning{ flash, 1.f, 1.f, 1.f, turn }, strength);
            light->setPosition(pulse.mPosition);
            SceneUtil::MWShadowTechnique::LightData cascade(nullptr);
            cascade.setLightData(nullptr, light, osg::Matrixd::identity());
            return cascade.lightDir;
        };
        const osg::Vec3d normal(-1., 0., 0.);
        EXPECT_EQ(cascadeDirection(1.f, 0.f), normal);
        EXPECT_NEAR((cascadeDirection(1.f, 1.f) + osg::Vec3d(flash)).length(), 0., 1e-6);
        EXPECT_EQ(cascadeDirection(0.f, 1.f), normal);
    }

    TEST_F(MWRenderGpuSceneVk, names_the_shadow_cascades)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        const std::array<osg::ref_ptr<osg::Camera>, 3> cameras{
            makeShadowCamera(1, 512),
            makeShadowCamera(static_cast<int>(Vulkan::Bindings::sShadowCascades), 512),
            makeShadowCamera(-1, 512),
        };
        for (const osg::ref_ptr<osg::Camera>& camera : cameras)
        {
            camera->addChild(makeTriangles(3, 0.f));
            root->addChild(camera);
        }
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setCullMask(Mask_Scene | Mask_RenderToTexture);
        cullFrame(*root, *view, 0);

        osgUtil::RenderStage* const main = view->getRenderStage();
        ASSERT_NE(main, nullptr);
        std::map<const osg::Camera*, Clockwork::ViewDesc> described;
        for (const auto& [order, stage] : main->getPreRenderList())
            described.emplace(stage->getCamera(),
                Clockwork::describeView(*stage, stage->getCamera()->getProjectionMatrix(), view->getCamera()));

        ASSERT_EQ(described.size(), cameras.size());
        ASSERT_TRUE(described.at(cameras[0]).mShadowMap.has_value());
        EXPECT_EQ(*described.at(cameras[0]).mShadowMap, 1u);
        EXPECT_FALSE(described.at(cameras[1]).mShadowMap.has_value());
        EXPECT_FALSE(described.at(cameras[2]).mShadowMap.has_value());
        ASSERT_FALSE(described.at(cameras[0]).mAttachments.empty());
        EXPECT_EQ(described.at(cameras[0]).mAttachments.front().mWidth, 512);
    }

    TEST_F(MWRenderGpuSceneVk, names_light_depth_slices)
    {
        std::vector<Clockwork::DrawPass> passes(6);
        passes[0].mShadowMap = 0;
        passes[1].mShadowSlot = 0;
        passes[2].mShadowSlot = 0;
        passes[2].mShadowPass = 1;
        passes[3].mWorldFace = 0;
        passes[4].mFarShadow = true;
        passes[5].mGiSun = true;
        for (const Clockwork::DrawPass& pass : passes)
        {
            EXPECT_EQ(Clockwork::casting(pass), Clockwork::lightDepthView(Clockwork::drawView(pass)));
            EXPECT_TRUE(Clockwork::casting(pass));
        }

        // Copies of a named pass: GCC 13 misreads assigned temporaries.
        const Clockwork::DrawPass plain;
        passes.assign(4, plain);
        passes[1].mReflection = true;
        passes[2].mViewSlice = 0;
        passes[3].mPrecipitation = true;
        for (const Clockwork::DrawPass& pass : passes)
        {
            EXPECT_EQ(Clockwork::casting(pass), Clockwork::lightDepthView(Clockwork::drawView(pass)));
            EXPECT_FALSE(Clockwork::casting(pass));
        }
    }

    TEST_F(MWRenderGpuSceneVk, casts_without_blend_order)
    {
        Device& value = shared();

        CasterScene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> firstState = makeBin(10, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> secondState = makeBin(10, "DepthSortedBin", true);
        secondState->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        const GpuScene::Id first = GpuSceneVkFixture::bucket(*scene.mScene, *firstState, *program);
        const GpuScene::Id second = GpuSceneVkFixture::bucket(*scene.mScene, *secondState, *program);
        std::vector<GpuSceneVkFixture::Bucket>& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
        buckets[first].mCommandOffset = 0;
        buckets[first].mCommandCount = 1;
        buckets[second].mCommandOffset = 1;
        buckets[second].mCommandCount = 1;
        device.mCommandCount = 2;

        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(1);
        chunks[0].mGeneration = 7;
        chunks[0].mFirstInstance = 0;
        chunks[0].mOrdered = {
            { osg::Vec3f(2.f, 0.f, 0.f), 0, first },
            { osg::Vec3f(1.f, 0.f, 0.f), 1, second },
        };
        GpuSceneVkFixture::Record record;
        record.mChunks.push_back(
            { 1, osg::Vec3f(3.f, 4.f, 5.f), 0, 7, static_cast<std::uint32_t>(chunks[0].mOrdered.size()) });
        record.mOrdered = chunks[0].mOrdered;
        const osg::Vec4f axis(-1.f, 0.f, 0.f, 0.f);

        std::vector<GpuSceneVkFixture::Placement> placements(1);
        std::vector<GpuSceneVkFixture::Item> castingItems;
        GpuSceneVkFixture::chunks(*scene.mScene, record, placements, axis, 1, castingItems, true);
        EXPECT_TRUE(castingItems.empty());
        EXPECT_EQ(placements[0].mMeta[0], 7u);
        EXPECT_EQ(placements[0].mOffset, osg::Vec4f(3.f, 4.f, 5.f, 0.f));

        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 1, false, ranges, Clockwork::DrawPhase::All, 0);
        ASSERT_EQ(ranges.size(), 2u);
        const auto firstRange
            = std::find_if(ranges.begin(), ranges.end(), [first](const auto& range) { return range.mBucket == first; });
        const auto secondRange = std::find_if(
            ranges.begin(), ranges.end(), [second](const auto& range) { return range.mBucket == second; });
        ASSERT_NE(firstRange, ranges.end());
        ASSERT_NE(secondRange, ranges.end());
        EXPECT_EQ(firstRange->mOffset, 2u);
        EXPECT_EQ(firstRange->mCount, 1u);
        EXPECT_EQ(secondRange->mOffset, 3u);
        EXPECT_EQ(secondRange->mCount, 1u);

        placements = { {} };
        std::vector<GpuSceneVkFixture::Item> mainItems;
        GpuSceneVkFixture::chunks(*scene.mScene, record, placements, axis, 0, mainItems);
        ASSERT_EQ(mainItems.size(), 2u);
        mainItems[0].mCommand = 20;
        mainItems[1].mCommand = 21;
        device.mOrderedItems = { mainItems };
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges);
        ASSERT_EQ(ranges.size(), 2u);
        EXPECT_EQ(ranges[0].mOffset, 20u);
        EXPECT_EQ(ranges[1].mOffset, 21u);

        const std::array<osg::ref_ptr<osg::Geometry>, 2> geometry{ makeBound(1.f), makeBound(2.f) };
        std::vector<GpuSceneVkFixture::Mesh>& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        meshes.resize(geometry.size());
        for (std::size_t i = 0; i < meshes.size(); ++i)
        {
            meshes[i].mGeometry = geometry[i].get();
            meshes[i].mFirstIndex = static_cast<std::uint32_t>(i * 3);
            meshes[i].mIndexCount = 3;
            meshes[i].mBaseVertex = static_cast<std::int32_t>(i * 2);
            meshes[i].mVertexCount = 2;
            meshes[i].mGeneration = 1;
        }
        std::vector<std::vector<GpuSceneVkFixture::Dynamic>> dynamic(1);
        const std::array<GpuScene::Id, 4> dynamicMeshes{ 1u, 0u, 1u, 0u };
        const std::array<float, 4> depths{ 1.f, 4.f, 2.f, 3.f };
        for (std::size_t i = 0; i < dynamicMeshes.size(); ++i)
        {
            const GpuScene::Id mesh = dynamicMeshes[i];
            GpuSceneVkFixture::Dynamic item;
            item.mGeometry = geometry[mesh];
            item.mCenter.x() = depths[i];
            item.mMesh = mesh;
            item.mGeneration = 1;
            item.mBucket = first;
            item.mFade = 0.5f;
            dynamic[0].push_back(std::move(item));
        }

        device.mDynamicCommand.mHost = true;
        device.mDynamicInstance.mHost = true;
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        value.mRing->begin(0);
        GpuSceneVkFixture::dynamic(*scene.mScene, dynamic, { axis }, 0, items);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_EQ(items[0].size(), 4u);
        ASSERT_EQ(device.mDynamicViews.size(), 1u);
        EXPECT_EQ(device.mDynamicViews[0], std::make_pair(4u, 4u));

        items = { {} };
        value.mRing->begin(1);
        GpuSceneVkFixture::dynamic(*scene.mScene, dynamic, { axis }, 0, items, { true });
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_TRUE(items[0].empty());
        ASSERT_EQ(device.mDynamicViews.size(), 1u);
        EXPECT_EQ(device.mDynamicViews[0], std::make_pair(4u, 2u));
        const std::span<const VkDrawIndexedIndirectCommand> commands
            = mapArena<VkDrawIndexedIndirectCommand>(value, device.mDynamicCommand, 0, 2);
        EXPECT_EQ(commands[0].firstIndex, 0u);
        EXPECT_EQ(commands[0].instanceCount, 2u);
        EXPECT_EQ(commands[1].firstIndex, 3u);
        EXPECT_EQ(commands[1].instanceCount, 2u);
        const std::span<const GpuSceneVkFixture::Instance> instances
            = mapArena<GpuSceneVkFixture::Instance>(value, device.mDynamicInstance, 0, 4);
        for (const GpuSceneVkFixture::Instance& instance : instances)
            EXPECT_FLOAT_EQ(std::bit_cast<float>(instance.mMaterial[1]), 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, picks_a_cascade_by_its_unwarped_box)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Camera> camera = makeShadowCamera(0, 512);
        camera->addChild(makeTriangles(3, 0.f));
        root->addChild(camera);
        // The warped map reaches past the casters' crop box.
        camera->setProjectionMatrix(osg::Matrixd::ortho(-100, 100, -100, 100, -100, 100));
        camera->setUserValue("clockworkValidProjection", osg::Matrixd::ortho(-50, 50, -100, 100, -100, 100));
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setCullMask(Mask_Scene | Mask_RenderToTexture);
        cullFrame(*root, *view, 0);

        osgUtil::RenderStage* const main = view->getRenderStage();
        ASSERT_NE(main, nullptr);
        ASSERT_EQ(main->getPreRenderList().size(), 1u);
        const Clockwork::ViewDesc cascade = Clockwork::describeView(
            *main->getPreRenderList().front().second, camera->getProjectionMatrix(), view->getCamera());
        ASSERT_TRUE(cascade.mValidProjection.has_value());
        Clockwork::ViewDesc eye;
        const Clockwork::ShadowCascade space = Clockwork::shadowSpace(eye, cascade);
        const osg::Matrixd toWorld = osg::Matrixd::inverse(cascade.mView);
        // In the map, outside the box: the next cascade shades.
        const osg::Vec3f outside = osg::Vec3d(75, 0, 0) * toWorld;
        EXPECT_GT((outside * space.mValidRegion).x(), 1.f);
        EXPECT_LT((outside * space.mShadowSpace).x(), 1.f);
        const osg::Vec3f inside = osg::Vec3d(25, 0, 0) * toWorld;
        EXPECT_LT((inside * space.mValidRegion).x(), 1.f);
    }

    float storedDepth(const ShadowRender& frame, float x, float y)
    {
        const std::size_t column
            = std::min<std::size_t>(sCascadeWidth - 1, static_cast<std::size_t>(x * sCascadeWidth));
        const std::size_t row = std::min<std::size_t>(sCascadeWidth - 1, static_cast<std::size_t>(y * sCascadeWidth));
        float value = 0.f;
        std::memcpy(&value, frame.mDepth.data() + (row * sCascadeWidth + column) * 4, sizeof(value));
        return value;
    }

    void expectShade(const ShadowRender& frame, float x, float y, float expected)
    {
        EXPECT_NEAR(shade(frame, x, y), expected, 0.02f) << x << ',' << y;
    }

    /// Culls frames zero and one, then takes both views.
    std::optional<ShadowViews> cullShadowViews(const ShadowFixture& fixture)
    {
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        return captureShadowViews(*fixture.mView, *fixture.mCascade);
    }

    /// One cascade over the floor and its caster.
    struct CascadeCase
    {
        osg::Texture2D* mTexture = nullptr;
        bool mCaster = true;
        /// Adds a ramp rising from the caster.
        bool mRamp = false;
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
    };

    /// Draws one shadow frame, then checks it.
    void checkCascade(const CascadeCase& setup, const std::function<void(GpuScene&, const ShadowRender&)>& check)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, setup.mTexture, setup.mCaster);
        if (setup.mRamp)
        {
            // A ramp rising from the caster far past the light.
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
            osg::ref_ptr<osg::Group> ramp = makeQuadNode(*program, osg::Vec3f(-10.f, -10.f, sCasterHeight),
                osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 1.e8f, 1.2e8f), nullptr, Mask_Object);
            scene.mScene->capture(*ramp, GpuProducer::Animation, Mask_Object);
            scene.mScene->getNode()->addChild(ramp);
        }
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
                sShadowWidth, 120.f, nullptr, nullptr, nullptr, setup.mSamples);
        check(*scene.mScene, rendered);
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    TEST_F(MWRenderGpuSceneVk, casts_a_cascade_shadow)
    {
        checkCascade({}, [](GpuScene& scene, const ShadowRender& rendered) {
            expectShade(rendered, 0.5f, 0.5f, sShadowed);
            expectShade(rendered, 0.05f, 0.05f, sLit);
            expectShade(rendered, 0.3f, 0.5f, sLit);
            // The caster sits nearer the light.
            EXPECT_NEAR(storedDepth(rendered, 0.5f, 0.5f), 0.32773f, 0.001f);
            EXPECT_NEAR(storedDepth(rendered, 0.05f, 0.05f), 0.49580f, 0.001f);
            // Steady opaque casters draw without a fragment stage.
            const std::vector<Clockwork::PipelineKey> keys = scene.pipelines()->keys();
            EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const Clockwork::PipelineKey& key) {
                return key.mDepthOnly && key.mOffset
                    && static_cast<VkCompareOp>(key.mDepthCompare)
                    == (key.mDynamicTests ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_LESS);
            }));
        });
    }

    TEST_F(MWRenderGpuSceneVk, dithers_a_fading_caster_in_map_texels)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
        ASSERT_NE(above, nullptr);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Object));
        scene.mScene->captureActor(*actor, *actor);
        scene.mScene->getNode()->addChild(actor);
        scene.mScene->setActorFade(*actor, 0.5f);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true);
        Vulkan::destroyTarget(*value.mDevice, cascade);

        // The caster covers texels 96 to 160 of 256.
        std::size_t kept = 0;
        std::size_t texels = 0;
        for (std::size_t row = 100; row < 156; ++row)
            for (std::size_t column = 100; column < 156; ++column)
            {
                float depth = 0.f;
                std::memcpy(&depth, rendered.mDepth.data() + (row * sCascadeWidth + column) * 4, sizeof(depth));
                const bool caster = std::abs(depth - 0.32773f) < 0.001f;
                EXPECT_EQ(caster, bayerRank(column, row) < 8) << column << ',' << row << ' ' << depth;
                kept += caster;
                ++texels;
            }
        EXPECT_EQ(kept * 2, texels);
    }

    TEST_F(MWRenderGpuSceneVk, stops_the_sun_at_a_floor_behind_its_caster)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1), true);
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
        ASSERT_NE(above, nullptr);
        // An upper floor over the left half, hidden from view.
        osg::ref_ptr<osg::Group> upper = makeQuadNode(*above, osg::Vec3f(-sShadowExtent, -sShadowExtent, 10.f),
            osg::Vec3f(sShadowExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sShadowExtent, 0.f), nullptr, Mask_Object);
        scene.mScene->capture(*upper, GpuProducer::Animation, Mask_Object);
        scene.mScene->getNode()->addChild(upper);
        // The actor stands across that floor's edge.
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Object));
        scene.mScene->captureActor(*actor, *actor);
        scene.mScene->getNode()->addChild(actor);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const Vulkan::ImageHandle blockers = makeBlockerTarget(value);
        const ShadowRender rendered = renderShadowFrame(
            value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth, 120.f,
            nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT,
            [](Clockwork::DrawPass& main) { main.mSunBlockerMargin = 2.f; }, &blockers);
        Vulkan::destroyTarget(*value.mDevice, blockers);
        Vulkan::destroyTarget(*value.mDevice, cascade);

        // Blocker draws rasterize front faces only.
        const std::vector<Clockwork::PipelineKey> keys = scene.mScene->pipelines()->keys();
        const auto blocker = [](const Clockwork::PipelineKey& key) {
            const bool output = key.mColourFormat == VK_FORMAT_UNDEFINED || key.mBlendOp == VK_BLEND_OP_MIN;
            return output && key.mOffset && key.mOffsetFactor == 0.f;
        };
        EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), blocker));
        for (const Clockwork::PipelineKey& key : keys)
            if (blocker(key))
            {
                EXPECT_EQ(key.mCullMode,
                    static_cast<std::uint32_t>(key.mDynamicTests ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT));
            }

        // Past the edge the shadow reaches the ground.
        expectShade(rendered, 0.5625f, 0.5f, sShadowed);
        // Under the upper floor the ground stays lit.
        expectShade(rendered, 0.4375f, 0.5f, sLit);
        expectShade(rendered, 0.05f, 0.05f, sLit);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_blockers_equal_in_colour_and_depth)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mFloatBlend)
            GTEST_SKIP() << "No float colour blending";

        // Depth blockers first, then the early tested colour map.
        std::array<std::vector<std::byte>, 2> maps;
        std::array<std::vector<std::byte>, 2> pictures;
        for (const bool colour : { false, true })
        {
            Shader::ShaderManager::DefineMap defines = shadowDefines(1);
            defines["earlyBlockers"] = colour ? "1" : "0";
            CasterScene scene(value, defines, true);
            ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
            osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
            ASSERT_NE(above, nullptr);
            // Two overlapping floors under the caster, a roof above it.
            const std::array<std::array<osg::Vec3f, 3>, 3> quads{ {
                { osg::Vec3f(-sShadowExtent, -sShadowExtent, 10.f), osg::Vec3f(sShadowExtent, 0.f, 0.f),
                    osg::Vec3f(0.f, 2.f * sShadowExtent, 0.f) },
                { osg::Vec3f(-15.f, -15.f, 5.f), osg::Vec3f(30.f, 0.f, 0.f), osg::Vec3f(0.f, 30.f, 0.f) },
                { osg::Vec3f(-30.f, -5.f, 30.f), osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 10.f, 0.f) },
            } };
            for (const std::array<osg::Vec3f, 3>& quad : quads)
            {
                osg::ref_ptr<osg::Group> node = makeQuadNode(*above, quad[0], quad[1], quad[2], nullptr, Mask_Object);
                scene.mScene->capture(*node, GpuProducer::Animation, Mask_Object);
                scene.mScene->getNode()->addChild(node);
            }
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->addChild(makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Object));
            scene.mScene->captureActor(*actor, *actor);
            scene.mScene->getNode()->addChild(actor);
            const std::optional<ShadowViews> views = cullShadowViews(fixture);
            ASSERT_TRUE(views.has_value());
            scene.mScene->sealFrame(1);

            const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
            const Vulkan::ImageHandle blockers = makeBlockerTarget(value, colour);
            const ShadowRender rendered = renderShadowFrame(
                value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth, 120.f,
                nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT,
                [](Clockwork::DrawPass& main) { main.mSunBlockerMargin = 2.f; }, &blockers);
            const std::size_t next = (1 + 1) % Vulkan::sFramesInFlight;
            maps[colour] = readLevel(value, next, blockers, 0, blockers.mWidth * blockers.mHeight * 4,
                colour ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
            pictures[colour] = rendered.mPixels;
            Vulkan::destroyTarget(*value.mDevice, blockers);
            Vulkan::destroyTarget(*value.mDevice, cascade);
        }
        // Depth blockers mark caster-free texels zero; both mean empty.
        std::set<float> depths;
        for (std::size_t offset = 0; offset + sizeof(float) <= maps[0].size(); offset += sizeof(float))
        {
            float depth = 0.f;
            std::memcpy(&depth, maps[0].data() + offset, sizeof(depth));
            if (depth == 0.f)
            {
                depth = 1.f;
                std::memcpy(maps[0].data() + offset, &depth, sizeof(depth));
            }
            if (depth < 1.f)
                depths.insert(depth);
        }
        // The floors block somewhere.
        EXPECT_GT(depths.size(), 1u);
        EXPECT_TRUE(maps[0] == maps[1]);
        EXPECT_TRUE(pictures[0] == pictures[1]);
    }

    TEST_F(MWRenderGpuSceneVk, floors_stop_sun_penumbras)
    {
        Device& value = shared();

        constexpr std::uint32_t width = 256;
        constexpr float height = 560.f;
        CasterScene scene(value, shadowDefines(1), true);
        scene.mSunSoft = osg::Vec4f(2.f, Clockwork::sSunSoftest, 0.f, 2.f);
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false, height, width);
        osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
        ASSERT_NE(above, nullptr);
        // An upper floor over the left half, hidden from view.
        osg::ref_ptr<osg::Group> upper = makeQuadNode(*above, osg::Vec3f(-sShadowExtent, -sShadowExtent, 10.f),
            osg::Vec3f(sShadowExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sShadowExtent, 0.f), nullptr, Mask_Object);
        scene.mScene->capture(*upper, GpuProducer::Animation, Mask_Object);
        scene.mScene->getNode()->addChild(upper);
        // A high actor across that edge casts wide penumbras.
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(makeShadowQuad(*above, height, sCasterExtent, nullptr, Mask_Object));
        scene.mScene->captureActor(*actor, *actor);
        scene.mScene->getNode()->addChild(actor);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const float lift = height - sCasterHeight;
        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const Vulkan::ImageHandle blockers = makeBlockerTarget(value);
        const ShadowRender rendered = renderShadowFrame(
            value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, width, 120.f + lift,
            nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT,
            [](Clockwork::DrawPass& main) { main.mSunBlockerMargin = 2.f; }, &blockers);
        Vulkan::destroyTarget(*value.mDevice, blockers);
        Vulkan::destroyTarget(*value.mDevice, cascade);

        // Shade of the middle row at a world x.
        const auto at = [&](float x) { return shade(rendered, 0.5f + x / (2.f * sShadowExtent), 0.5f); };
        float under = sLit;
        for (int step = 20; step <= 72; ++step)
            under = std::min(under, at(-0.25f * step));
        // Past the edge the core and its penumbra stay.
        EXPECT_LT(at(5.f), sShadowed + 0.05f);
        EXPECT_LT(at(11.f), sLit - 0.1f);
        EXPECT_GT(at(11.f), sShadowed + 0.1f);
        // Under the upper floor no outline is left.
        EXPECT_GT(under, sLit - 0.03f);
    }

    TEST_F(MWRenderGpuSceneVk, skips_clipped_indoor_cascades)
    {
        Device& value = shared();

        for (const char* softness : { "0", "1" })
        {
            for (double near : { 1., 51. })
            {
                SCOPED_TRACE(near);
                Shader::ShaderManager::DefineMap defines = shadowDefines(1);
                defines["sunShadowSoftness"] = softness;
                CasterScene scene(value, defines, true);
                ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
                osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
                ASSERT_NE(above, nullptr);
                osg::ref_ptr<osg::Group> upper = makeShadowQuad(*above, 10.f, sShadowExtent, nullptr, Mask_Object);
                scene.mScene->capture(*upper, GpuProducer::Animation, Mask_Object);
                scene.mScene->getNode()->addChild(upper);
                osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
                actor->addChild(makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Object));
                scene.mScene->captureActor(*actor, *actor);
                scene.mScene->getNode()->addChild(actor);
                // Clip the floor beyond either depth boundary.
                fixture.mCascade->setProjectionMatrixAsOrtho(
                    -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, near, near == 1. ? 45. : 120.);
                const std::optional<ShadowViews> views = cullShadowViews(fixture);
                ASSERT_TRUE(views.has_value());
                scene.mScene->sealFrame(1);

                const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
                const Vulkan::ImageHandle blockers = makeBlockerTarget(value);
                const ShadowRender rendered = renderShadowFrame(
                    value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth,
                    120.f, nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT,
                    [](Clockwork::DrawPass& main) { main.mSunBlockerMargin = 2.f; }, &blockers);
                Vulkan::destroyTarget(*value.mDevice, blockers);
                Vulkan::destroyTarget(*value.mDevice, cascade);

                // The actor reaches the map despite the depth crop.
                EXPECT_LT(storedDepth(rendered, 0.5f, 0.5f), 0.95f);
                if (near > 1.)
                {
                    EXPECT_NEAR(storedDepth(rendered, 0.5f, 0.5f), 0.f, 0.00001f);
                }
                // An incomplete cascade defers to later cascades.
                expectShade(rendered, 0.5f, 0.5f, sLit);
                expectShade(rendered, 0.05f, 0.05f, sLit);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_later_indoor_shadows)
    {
        Device& value = shared();

        const Vulkan::ImageHandle complete = makeCascadeTarget(value);
        const Vulkan::ImageHandle clipped = makeCascadeTarget(value);
        const Vulkan::ImageHandle blockers = makeBlockerTarget(value);
        std::optional<Clockwork::ShadowCascade> later;
        for (double near : { 1., 51. })
        {
            SCOPED_TRACE(near);
            Shader::ShaderManager::DefineMap defines = shadowDefines(2);
            defines["sunShadowSoftness"] = "0";
            CasterScene scene(value, defines, true);
            ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
            osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
            ASSERT_NE(above, nullptr);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->addChild(makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Object));
            scene.mScene->captureActor(*actor, *actor);
            scene.mScene->getNode()->addChild(actor);
            // The receiver fits; the near crop clips its caster.
            fixture.mCascade->setProjectionMatrixAsOrtho(
                -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, near, 120.);
            const std::optional<ShadowViews> views = cullShadowViews(fixture);
            ASSERT_TRUE(views.has_value());
            scene.mScene->sealFrame(1);

            const ShadowRender rendered = renderShadowFrame(
                value, scene, *views, near == 1. ? complete : clipped, Clockwork::ShadowCasting{ 1.1f, 4.f, false },
                true, sShadowWidth, 120.f, nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT,
                [&](Clockwork::DrawPass& main) {
                    main.mSunBlockerMargin = 2.f;
                    if (near > 1.)
                        main.mShadows[1] = *later;
                },
                &blockers);
            if (near == 1.)
            {
                later = Clockwork::shadowSpace(views->mMain, views->mCascade);
                later->mImage = complete.mView;
                EXPECT_GT(storedDepth(rendered, 0.5f, 0.5f), 0.1f);
            }
            else
                EXPECT_NEAR(storedDepth(rendered, 0.5f, 0.5f), 0.f, 0.00001f);
            // The complete cascade keeps the legitimate floor shadow.
            expectShade(rendered, 0.5f, 0.5f, sShadowed);
            expectShade(rendered, 0.05f, 0.05f, sLit);
        }
        Vulkan::destroyTarget(*value.mDevice, blockers);
        Vulkan::destroyTarget(*value.mDevice, clipped);
        Vulkan::destroyTarget(*value.mDevice, complete);
    }

    TEST_F(MWRenderGpuSceneVk, holds_cascade_blockers_only_indoors)
    {
        Device& value = shared();

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        Vulkan::ImageHandle blockers;
        // One frame outdoors, two indoors, one outdoors again.
        const std::array<bool, 4> indoors{ false, true, true, false };
        VkImage first = VK_NULL_HANDLE;
        for (std::size_t frame = 0; frame < indoors.size(); ++frame)
        {
            value.mRing->begin(frame % Vulkan::sFramesInFlight);
            const bool ready
                = Clockwork::fitBlockerMap(*value.mDevice, value.mRing->commands(), cascade, blockers, indoors[frame]);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            EXPECT_EQ(ready, indoors[frame]) << frame;
            EXPECT_EQ(blockers.mImage != VK_NULL_HANDLE, indoors[frame]) << frame;
            if (!indoors[frame])
                continue;
            EXPECT_EQ(blockers.mWidth, cascade.mWidth);
            EXPECT_EQ(blockers.mHeight, cascade.mHeight);
            // A second interior frame keeps the same map.
            if (first != VK_NULL_HANDLE)
            {
                EXPECT_EQ(blockers.mImage, first);
            }
            first = blockers.mImage;
        }
        Vulkan::destroyTarget(*value.mDevice, blockers);
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    TEST_F(MWRenderGpuSceneVk, casts_a_cascade_at_one_sample_under_four)
    {
        checkCascade({ .mSamples = VK_SAMPLE_COUNT_4_BIT }, [](GpuScene& scene, const ShadowRender& rendered) {
            expectShade(rendered, 0.5f, 0.5f, sShadowed);
            expectShade(rendered, 0.05f, 0.05f, sLit);
            expectShade(rendered, 0.3f, 0.5f, sLit);
            expectSampleCounts(scene, VK_SAMPLE_COUNT_4_BIT);
        });
    }

    /// Units the edge's partial shade spans.
    float edgeWidth(const ShadowRender& frame)
    {
        const float span = sLit - sShadowed;
        float first = -1.f;
        float last = -1.f;
        for (std::size_t column = frame.mWidth / 2; column < frame.mWidth; ++column)
        {
            const float x = (column + 0.5f) / frame.mWidth;
            const float part = (shade(frame, x, 0.5f) - sShadowed) / span;
            if (part <= 0.02f || part >= 0.98f)
                continue;
            if (first < 0.f)
                first = x;
            last = x;
        }
        if (first < 0.f)
            return 0.f;
        return (last - first + 1.f / frame.mWidth) * 2.f * sShadowExtent;
    }

    /// One soft sun arm, drawn in its own scene.
    struct SoftArm
    {
        float mEdge = -1.f;
        float mCentre = -1.f;
        /// Shade along the measured row's right half.
        std::vector<float> mProfile;
    };

    /// What one soft arm changes in the shared fixture.
    struct SoftScene
    {
        /// Half the cascade's side, and its texels.
        float mExtent = sShadowExtent;
        std::uint32_t mTexels = sCascadeWidth;
        /// Adds nodes before the first cull.
        std::function<void(Scene&)> mAdd;
    };

    SoftArm renderSoftArm(Device& value, float height, const osg::Vec4f& soft, const SoftScene& setup = {})
    {
        constexpr std::uint32_t width = 256;
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["sunShadowSoftness"] = soft.x() > 0.f ? "1" : "0";
        CasterScene scene(value, defines);
        scene.mSunSoft = soft;
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true, height, width);
        const float lift = std::max(height - sCasterHeight, 0.f);
        const int texels = static_cast<int>(setup.mTexels);
        fixture.mCascade->setViewport(0, 0, texels, texels);
        fixture.mCascade->setProjectionMatrixAsOrtho(
            -setup.mExtent, setup.mExtent, -setup.mExtent, setup.mExtent, 1., 120. + lift);
        if (setup.mAdd)
            setup.mAdd(scene);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        EXPECT_TRUE(views.has_value());
        if (!views.has_value())
            return {};
        scene.mScene->sealFrame(1);
        const Vulkan::ImageHandle cascade = makeCascadeTarget(value, setup.mTexels);
        const ShadowRender rendered = renderShadowFrame(
            value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, width, 120.f + lift);
        SoftArm arm{ edgeWidth(rendered), shade(rendered, 0.5f, 0.5f), {} };
        for (std::size_t column = width / 2; column < width; ++column)
            arm.mProfile.push_back(shade(rendered, (column + 0.5f) / width, 0.5f));
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return arm;
    }

    /// One arm of the penumbra width table.
    float renderEdge(Device& value, float height, float softness)
    {
        return renderSoftArm(value, height, { softness, Clockwork::sSunSoftest, 0.f, softness }).mEdge;
    }

    TEST_F(MWRenderGpuSceneVk, widens_the_sun_penumbra)
    {
        Device& value = shared();

        // One cascade texel over the test's extent.
        constexpr float texel = 2.f * sShadowExtent / sCascadeWidth;
        constexpr float spread = 0.008727f;
        const float hard = renderEdge(value, 140.f, 0.f);
        const float near = renderEdge(value, 140.f, 1.f);
        const float far = renderEdge(value, 560.f, 1.f);
        const float high = renderEdge(value, 2100.f, 1.f);
        // One compare leaves a bilinear texel.
        EXPECT_LE(hard, 2.f * texel);
        // The half-degree rule at two and eight metres.
        EXPECT_NEAR(near, 140.f * spread, 2.f * texel);
        EXPECT_NEAR(far, 560.f * spread, 2.f * texel);
        EXPECT_GT(far, near);
        EXPECT_GT(near, hard);
        // No texel cap; this small map's border bounds thirty metres.
        EXPECT_GT(high, far + texel);
        EXPECT_LT(high, 0.1f * 2.f * sShadowExtent);
        EXPECT_LT(high, 2100.f * spread);
    }

    /// Floor shade under a caster and beside it, plus a raised grass quad's.
    struct GrassShade
    {
        float mUnder = -1.f;
        float mBeside = -1.f;
        float mRaised = -1.f;
    };

    GrassShade renderGrassShade(Device& value, bool grass, float height)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["groundcoverStompMode"] = "0";
        defines["groundcoverStompIntensity"] = "0";
        CasterScene scene(value, defines);
        osg::ref_ptr<osg::Program> program = makeGroundcoverProgram(scene);
        EXPECT_NE(program, nullptr);
        if (program == nullptr)
            return {};
        ShadowFixture fixture
            = makeShadowFixture(scene, nullptr, true, height, sShadowWidth, grass ? program.get() : nullptr);
        // A grass top thirty units up, clear of the caster.
        osg::ref_ptr<osg::Group> raised = makeQuadNode(*program, osg::Vec3f(-36.f, -4.f, 30.f),
            osg::Vec3f(8.f, 0.f, 0.f), osg::Vec3f(0.f, 8.f, 0.f), nullptr, Mask_Static);
        scene.mScene->capture(*raised, GpuProducer::Animation, Mask_Static);
        scene.mScene->getNode()->addChild(raised);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        EXPECT_TRUE(views.has_value());
        if (!views.has_value())
            return {};
        scene.mScene->sealFrame(1);
        const float lift = std::max(height - sCasterHeight, 0.f);
        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered = renderShadowFrame(value, scene, *views, cascade,
            Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth, 120.f + lift);
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return { shade(rendered, 0.5f, 0.5f), shade(rendered, 0.85f, 0.5f), shade(rendered, 0.05f, 0.5f) };
    }

    TEST_F(MWRenderGpuSceneVk, keeps_grass_from_shading_grass)
    {
        Device& value = shared();

        // A caster within a tuft's height leaves grass lit.
        const GrassShade low = renderGrassShade(value, true, 20.f);
        EXPECT_NEAR(low.mUnder, low.mBeside, 0.02f);
        // A taller one still shades it.
        const GrassShade high = renderGrassShade(value, true, 40.f);
        EXPECT_LT(high.mUnder, high.mBeside - 0.1f);
        // Other floors keep the low caster's shadow.
        const GrassShade floor = renderGrassShade(value, false, 20.f);
        EXPECT_LT(floor.mUnder, floor.mBeside - 0.1f);
    }

    TEST_F(MWRenderGpuSceneVk, darkens_grass_toward_its_base)
    {
        Device& value = shared();

        // The floor is grass at its base; the raised quad, grass at its top.
        const GrassShade shade = renderGrassShade(value, true, 20.f);
        ASSERT_GT(shade.mRaised, 0.1f);
        EXPECT_LT(shade.mBeside, 0.8f * shade.mRaised);
        EXPECT_GT(shade.mBeside, 0.4f * shade.mRaised);
    }

    TEST_F(MWRenderGpuSceneVk, matches_classic_grass_lighting)
    {
        Device& value = shared();
        for (const bool perPixel : { false, true })
            for (const bool classic : { false, true })
                for (const bool below : { false, true })
                {
                    SCOPED_TRACE(testing::Message() << perPixel << ',' << classic << ',' << below);
                    CasterScene scene(value,
                        { { "classicLighting", classic ? "1" : "0" }, { "forcePPL", perPixel ? "1" : "0" },
                            { "shadows_enabled", "0" }, { "exponentialFog", "0" }, { "radialFog", "0" },
                            { "skyBlending", "0" } });
                    const auto program = makeGroundcoverProgram(scene);
                    ASSERT_NE(program, nullptr);
                    ShadowFixture fixture
                        = makeShadowFixture(scene, nullptr, false, sCasterHeight, sShadowWidth, program.get());
                    if (below)
                        fixture.mView->setViewMatrix(
                            osg::Matrixd::lookAt(osg::Vec3d(0., 0., -100.), osg::Vec3d(), osg::Vec3d(0., 1., 0.)));
                    const auto views = cullShadowViews(fixture);
                    ASSERT_TRUE(views.has_value());
                    scene.mScene->sealFrame(1);
                    const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
                    const ShadowRender frame = renderShadowFrame(value, scene, *views, cascade, {}, false);
                    Vulkan::destroyTarget(*value.mDevice, cascade);
                    // OpenGL's lighting modules do not inherit groundcover's local define.
                    const float expected = classic ? 0.8f : (below ? 0.38f : 0.8f) * 0.55f;
                    EXPECT_NEAR(shade(frame, 0.5f, 0.5f), expected, 2.f / 255.f);
                }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_sun_penumbra_across_cascades)
    {
        Device& value = shared();

        // The default test texel, then one four times coarser.
        constexpr std::uint32_t texels = 1024;
        constexpr float coarseTexel = 32.f * sShadowExtent / texels;
        const osg::Vec4f soft(1.f, Clockwork::sSunSoftest, 0.f, 1.f);
        const float fine = renderSoftArm(value, 2100.f, soft, { 4.f * sShadowExtent, texels, {} }).mEdge;
        const float coarse = renderSoftArm(value, 2100.f, soft, { 16.f * sShadowExtent, texels, {} }).mEdge;
        EXPECT_NEAR(fine, coarse, 2.f * coarseTexel);

        // Consistency must not buy taps: one gather, eight, sixteen.
        std::ifstream file(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders/lib/light/sunsoft.glsl");
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::smatch search;
        ASSERT_TRUE(std::regex_search(text, search, std::regex(R"(const int sSunSearch = (\d+);)")));
        EXPECT_LE(std::stoi(search[1]), 8);
        std::smatch filter;
        ASSERT_TRUE(std::regex_search(text, filter, std::regex(R"(int taps = [^?;]+\? (\d+) : (\d+);)")));
        EXPECT_LE(std::max(std::stoi(filter[1]), std::stoi(filter[2])), 16);
        const std::size_t gather = text.find("textureGather");
        EXPECT_EQ(text.find("textureGather", gather + 1), std::string::npos);
    }

    TEST_F(MWRenderGpuSceneVk, ignores_a_low_caster_beside_a_tall_edge)
    {
        Device& value = shared();

        constexpr float texel = 2.f * sShadowExtent / sCascadeWidth;
        const osg::Vec4f soft(1.f, Clockwork::sSunSoftest, 0.f, 1.f);
        // Knee-high actor parts past the wall's penumbra, inside the search.
        SoftScene beside;
        beside.mAdd = [](Scene& scene) {
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            for (const float side : { 3.f, -6.f })
                actor->addChild(makeQuadNode(*program, osg::Vec3f(6.f, side, sCasterHeight), osg::Vec3f(14.f, 0.f, 0.f),
                    osg::Vec3f(0.f, 3.f, 0.f), nullptr, Mask_Object));
            scene.mScene->captureActor(*actor, *actor);
            scene.mScene->getNode()->addChild(actor);
        };
        const float alone = renderSoftArm(value, 560.f, soft).mEdge;
        const float mixed = renderSoftArm(value, 560.f, soft, beside).mEdge;
        EXPECT_GT(alone, 2.f * texel);
        EXPECT_NEAR(mixed, alone, texel);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_sloped_receivers_lit_beside_a_tall_caster)
    {
        Device& value = shared();

        // A receiver above the floor, level or thirty degrees up.
        const auto receiver = [](float rise) {
            SoftScene result;
            result.mAdd = [rise](Scene& scene) {
                osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
                const float lift = 30.f;
                osg::ref_ptr<osg::Group> ramp
                    = makeQuadNode(*program, osg::Vec3f(-sShadowExtent, -sShadowExtent, lift - sShadowExtent * rise),
                        osg::Vec3f(2.f * sShadowExtent, 0.f, 0.f),
                        osg::Vec3f(0.f, 2.f * sShadowExtent, 2.f * sShadowExtent * rise), nullptr, Mask_Static);
                scene.mScene->capture(*ramp, GpuProducer::Animation, Mask_Static);
                scene.mScene->getNode()->addChild(ramp);
            };
            return result;
        };
        const SoftScene level = receiver(0.f);
        const SoftScene slope = receiver(std::tan(osg::DegreesToRadians(30.f)));
        // Clear sky, then haze, radius short of the search.
        const std::array softs{ osg::Vec4f(1.f, Clockwork::sSunSoftest, 0.f, 1.f),
            osg::Vec4f(4.f, Clockwork::sSunWidest, 0.f, 1.f) };
        for (const osg::Vec4f& soft : softs)
            for (const float height : { 560.f, 2100.f })
            {
                const SoftArm flat = renderSoftArm(value, height, soft, level);
                const SoftArm sloped = renderSoftArm(value, height, soft, slope);
                ASSERT_EQ(sloped.mProfile.size(), flat.mProfile.size());
                float worst = 0.f;
                std::size_t at = 0;
                for (std::size_t column = 0; column < flat.mProfile.size(); ++column)
                    if (std::abs(sloped.mProfile[column] - flat.mProfile[column]) > worst)
                    {
                        worst = std::abs(sloped.mProfile[column] - flat.mProfile[column]);
                        at = column;
                    }
                // The slope's own taps leave the edge's profile alone.
                EXPECT_LT(worst, 0.05f) << "height " << height << " discs " << soft.x() << " column " << at;
            }
    }

    TEST_F(MWRenderGpuSceneVk, widens_the_penumbra_under_the_same_defines)
    {
        Device& value = shared();

        // Every arm shares defines, hence pipelines.
        constexpr float texel = 2.f * sShadowExtent / sCascadeWidth;
        const SoftArm narrow = renderSoftArm(value, 140.f, { 1.f, Clockwork::sSunSoftest, 0.f, 1.f });
        const SoftArm wide = renderSoftArm(value, 140.f, { 3.f, Clockwork::sSunSoftest, 0.f, 3.f });
        const SoftArm capped = renderSoftArm(value, 140.f, { 3.f, 2.f, 0.f, 3.f });
        const SoftArm faded = renderSoftArm(value, 140.f, { 1.f, Clockwork::sSunSoftest, 1.f, 1.f });
        EXPECT_GT(wide.mEdge, narrow.mEdge + 2.f * texel);
        EXPECT_LT(capped.mEdge, wide.mEdge - texel);
        EXPECT_NEAR(narrow.mCentre, sShadowed, 0.02f);
        // A full fade leaves the sun unshadowed.
        EXPECT_NEAR(faded.mCentre, sLit, 0.02f);
    }

    TEST_F(MWRenderGpuSceneVk, lights_without_a_caster)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true);

        expectShade(rendered, 0.5f, 0.5f, sLit);
        expectShade(rendered, 0.05f, 0.05f, sLit);
        EXPECT_NEAR(storedDepth(rendered, 0.5f, 0.5f), 0.49580f, 0.001f);
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    TEST_F(MWRenderGpuSceneVk, skips_casterless_sun_cascades)
    {
        Device& value = shared();

        for (const bool casters : { true, false })
        {
            SCOPED_TRACE(casters);
            // Soft sun shadows always sample their maps.
            Shader::ShaderManager::DefineMap defines = shadowDefines(1);
            defines["sunShadowSoftness"] = "0";
            CasterScene scene(value, defines);
            ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
            const std::optional<ShadowViews> views = cullShadowViews(fixture);
            ASSERT_TRUE(views.has_value());
            scene.mScene->sealFrame(1);

            const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
            // Without the flag the receiver skips a filled map.
            const ShadowRender rendered = renderShadowFrame(value, scene, *views, cascade,
                Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth, 120.f, nullptr, nullptr, nullptr,
                VK_SAMPLE_COUNT_1_BIT, [casters](Clockwork::DrawPass& main) { main.mSunCasters = casters; });
            Vulkan::destroyTarget(*value.mDevice, cascade);

            EXPECT_TRUE(scene.mScene->castersRecorded());
            EXPECT_NEAR(storedDepth(rendered, 0.5f, 0.5f), 0.32773f, 0.001f);
            expectShade(rendered, 0.5f, 0.5f, casters ? sShadowed : sLit);
            expectShade(rendered, 0.05f, 0.05f, sLit);
        }
    }

    TEST_F(MWRenderGpuSceneVk, clamps_the_reference_depth)
    {
        Device& value = shared();

        for (const char* softness : { "0", "1" })
            for (const double tilt : { 0., 5. })
            {
                SCOPED_TRACE(softness);
                SCOPED_TRACE(tilt);
                Shader::ShaderManager::DefineMap defines = shadowDefines(1);
                defines["sunShadowSoftness"] = softness;
                CasterScene scene(value, defines);
                ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
                fixture.mCascade->setViewMatrix(
                    osg::Matrixd::rotate(osg::DegreesToRadians(tilt), osg::Vec3d(1., 0., 0.))
                    * fixture.mCascade->getViewMatrix());
                // The floor lies beyond the cascade's far plane.
                fixture.mCascade->setProjectionMatrixAsOrtho(
                    -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 50.);
                const std::optional<ShadowViews> views = cullShadowViews(fixture);
                ASSERT_TRUE(views.has_value());
                scene.mScene->sealFrame(1);

                const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
                const ShadowRender rendered = renderShadowFrame(
                    value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true);

                // A caster still shades it, an empty texel does not.
                expectShade(rendered, 0.5f, 0.5f, sShadowed);
                expectShade(rendered, 0.05f, 0.05f, sLit);
                Vulkan::destroyTarget(*value.mDevice, cascade);
            }
    }

    TEST_F(MWRenderGpuSceneVk, skips_transparent_caster_texels)
    {
        // The caster's right column is transparent.
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(
            makePixels(2, 2, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 255, 0 }));
        checkCascade({ .mTexture = texture.get() }, [](GpuScene&, const ShadowRender& rendered) {
            expectShade(rendered, 0.4375f, 0.5f, sShadowed);
            expectShade(rendered, 0.5625f, 0.5f, sLit);
            EXPECT_NEAR(storedDepth(rendered, 0.4375f, 0.5f), 0.32773f, 0.001f);
            EXPECT_NEAR(storedDepth(rendered, 0.5625f, 0.5f), 0.49580f, 0.001f);
        });
    }

    TEST_F(MWRenderGpuSceneVk, casts_no_sun_shadow_from_added_light)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        const auto sheet = [&](float x, osg::BlendFunc::BlendFuncMode destination) {
            osg::ref_ptr<osg::Group> node = makeQuadNode(*program, osg::Vec3f(x, -10.f, sCasterHeight),
                osg::Vec3f(16.f, 0.f, 0.f), osg::Vec3f(0.f, 20.f, 0.f), nullptr, Mask_Object);
            osg::StateSet* state = node->getChild(0)->getOrCreateStateSet();
            state->setMode(GL_BLEND, osg::StateAttribute::ON);
            state->setAttribute(new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, destination));
            state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
            scene.mScene->capture(*node, GpuProducer::Animation, Mask_Object);
            scene.mScene->getNode()->addChild(node);
        };
        // A glow card beside a blended sheet.
        sheet(-20.f, osg::BlendFunc::ONE);
        sheet(4.f, osg::BlendFunc::ONE_MINUS_SRC_ALPHA);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true);
        // The glow leaves the floor's depth.
        EXPECT_NEAR(storedDepth(rendered, 0.35f, 0.5f), 0.49580f, 0.001f);
        // The sheet casts through its alpha.
        EXPECT_NEAR(storedDepth(rendered, 0.65f, 0.5f), 0.32773f, 0.001f);
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    TEST_F(MWRenderGpuSceneVk, blended_sun_matches_mode)
    {
        Device& value = shared();

        if (!value.mDevice->caps().mLayerAtomics || !value.mDevice->caps().mPixelInterlock)
            GTEST_SKIP() << "No layer atomics";
        for (const bool classic : { false, true })
            for (const bool layers : { false, true })
            {
                SCOPED_TRACE(::testing::Message() << "classic " << classic << ", layers " << layers);
                Shader::ShaderManager::DefineMap defines = shadowDefines(1);
                defines["sunVolume"] = "1";
                defines["classicShadows"] = classic ? "1" : "0";
                CasterScene scene(value, defines);
                ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
                osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
                TestingOpenMW::ShaderTemplate particle = TestingOpenMW::shaderTemplates().front();
                particle.mDefines["alphaToCoverage"] = "0";
                particle.mDefines["forcePPL"] = "0";
                particle.mDefines["particle"] = "1";
                particle.mDefines["particlePointLighting"] = "1";
                particle.mDefines["simpleLighting"] = "0";
                particle.mDefines["exponentialFog"] = "0";
                particle.mDefines["radialFog"] = "0";
                particle.mDefines["skyBlending"] = "0";
                particle.mDefines["useTreeAnim"] = "0";
                osg::ref_ptr<osg::Program> particles
                    = scene.mShaders.getProgram("objects", particle.mDefines, nullptr, {}, particle.mCapabilities);
                ASSERT_NE(program, nullptr);
                ASSERT_NE(particles, nullptr);
                const auto sheet = [&](osg::Program& sheetProgram, float x) {
                    osg::ref_ptr<osg::Group> node = makeQuadNode(sheetProgram, osg::Vec3f(x, -4.f, 5.f),
                        osg::Vec3f(7.f, 0.f, 0.f), osg::Vec3f(0.f, 8.f, 0.f), nullptr, Mask_Static);
                    osg::StateSet* state = node->getChild(0)->getOrCreateStateSet();
                    state->setMode(GL_BLEND, osg::StateAttribute::ON);
                    state->setAttribute(
                        new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE_MINUS_SRC_ALPHA));
                    state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
                    // Depth-writing blends would draw sorted, not layered.
                    state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false));
                    scene.mScene->capture(*node, GpuProducer::Animation, Mask_Static);
                    scene.mScene->getNode()->addChild(node);
                };
                // Both blended sheets lie in the shadow.
                sheet(*program, -8.f);
                sheet(*particles, 1.f);
                const std::optional<ShadowViews> views = cullShadowViews(fixture);
                ASSERT_TRUE(views.has_value());
                scene.mScene->sealFrame(1);

                const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
                const auto layersAt = [&](Clockwork::DrawPass&) {
                    scene.mScene->setLayers(layers, sShadowWidth, sShadowWidth, VK_SAMPLE_COUNT_1_BIT);
                };
                // The first frame discovers the buckets used for layers.
                if (layers)
                {
                    renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
                        sShadowWidth, 120.f, nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT, layersAt);
                    cullFrame(*fixture.mRoot, *fixture.mView, 2);
                    cullFrame(*fixture.mRoot, *fixture.mView, 3);
                    scene.mScene->sealFrame(3);
                }
                const ShadowRender rendered = renderShadowFrame(value, scene, *views, cascade,
                    Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true, sShadowWidth, 120.f, nullptr, nullptr, nullptr,
                    VK_SAMPLE_COUNT_1_BIT, layersAt, nullptr, nullptr, 1, layers ? 3 : 1);
                EXPECT_EQ(GpuSceneVkFixture::device(*scene.mScene).mLayerComposites > 0, layers);
                Vulkan::destroyTarget(*value.mDevice, cascade);

                // The opaque floor keeps the cascade.
                expectShade(rendered, 0.5f, 0.4f, sShadowed);
                // Classic surfaces retain the cascade without a light volume.
                expectShade(rendered, 0.44f, 0.5f, classic ? sShadowed : sLit);
                expectShade(rendered, 0.56f, 0.5f, classic ? sShadowed : sLit);
            }
    }

    TEST_F(MWRenderGpuSceneVk, offsets_the_stored_depth)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender plain
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 0.f, 0.f, false }, true);
        const ShadowRender offset
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 0.f, 4096.f, false }, true);

        // A positive offset stores the caster further.
        EXPECT_GT(storedDepth(offset, 0.5f, 0.5f), storedDepth(plain, 0.5f, 0.5f));
        EXPECT_GT(storedDepth(offset, 0.05f, 0.05f), storedDepth(plain, 0.05f, 0.05f));
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_long_casters_biased)
    {
        checkCascade({ .mCaster = false, .mRamp = true }, [](GpuScene&, const ShadowRender& rendered) {
            // The ramp's first units still shade the floor.
            expectShade(rendered, 0.5f, 0.5625f, sShadowed);
            expectShade(rendered, 0.5f, 0.7f, sLit);
        });
    }

    /// A quad ten units up that morphs toward thirty.
    osg::ref_ptr<osg::Group> makeMorphQuad(osg::Program& program, float left, float end, unsigned int mask)
    {
        osg::ref_ptr<osg::Group> node = makeQuadNode(program, osg::Vec3f(left, -7.f, 10.f), osg::Vec3f(14.f, 0.f, 0.f),
            osg::Vec3f(0.f, 14.f, 0.f), nullptr, mask);
        osg::Geometry* geometry = node->getChild(0)->asGeometry();
        osg::ref_ptr<osg::Vec4Array> morph = new osg::Vec4Array(geometry->getVertexArray()->getNumElements());
        std::fill(morph->begin(), morph->end(), osg::Vec4f(30.f, end, 0.f, 0.f));
        geometry->setTexCoordArray(7, morph, osg::Array::BIND_PER_VERTEX);
        return node;
    }

    TEST_F(MWRenderGpuSceneVk, morphs_only_terrain_casters_from_the_main_eye)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        const auto& templates = TestingOpenMW::shaderTemplates();
        const auto terrain = std::find_if(templates.begin(), templates.end(),
            [](const TestingOpenMW::ShaderTemplate& entry) { return entry.mVertex == "terrain.vert"; });
        ASSERT_NE(terrain, templates.end());
        Shader::ShaderManager::DefineMap defines = terrain->mDefines;
        defines["normalMap"] = "0";
        defines["blendMap"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("terrain", defines, nullptr, {}, terrain->mCapabilities);
        ASSERT_NE(program, nullptr);

        // The main eye stands far west of the cascade.
        scene.mLodEye = osg::Vec3d(-2000., 0., 10.);
        const float reach = static_cast<float>(osg::Vec2d(scene.mLodEye.x() + 31., scene.mLodEye.y()).length());
        const float middle = std::round(reach / 0.85f);
        const float half = Terrain::Morph::weight(reach, middle);
        ASSERT_NEAR(half, 0.5f, 0.01f);
        const auto addChunk = [&](float left, float end, GpuProducer producer) {
            osg::ref_ptr<osg::Group> node = makeMorphQuad(*program, left, end, Mask_Static);
            std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*node, ~0u, false);
            ASSERT_NE(source, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            scene.mScene->getNode()->addChild(
                scene.mScene->createChunk(std::move(instances), node->getBound(), false, producer, Mask_Static));
        };
        // Mid-band and band's end terrain, then a static.
        addChunk(-38.f, middle, GpuProducer::Terrain);
        addChunk(-18.f, 1500.f, GpuProducer::Terrain);
        addChunk(2.f, 1500.f, GpuProducer::Animation);
        // A fading actor's material word holds a float.
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(makeMorphQuad(*program, 22.f, 1500.f, Mask_Object));
        scene.mScene->captureActor(*actor, *actor);
        scene.mScene->getNode()->addChild(actor);
        scene.mScene->setActorFade(*actor, 0.3f);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 0.f, 0.f, false }, true);
        Vulkan::destroyTarget(*value.mDevice, cascade);

        // The cascade stores (59 - height) / 119.
        const auto stored = [](float height) { return (59.f - height) / 119.f; };
        EXPECT_NEAR(storedDepth(rendered, 0.1125f, 0.5f), stored(10.f + 20.f * half), 0.0005f);
        EXPECT_NEAR(storedDepth(rendered, 0.3625f, 0.5f), stored(30.f), 0.0005f);
        EXPECT_NEAR(storedDepth(rendered, 0.6125f, 0.5f), stored(10.f), 0.0005f);
        // Kept actor texels stay at the actor's own height.
        std::size_t kept = 0;
        for (std::size_t row = 108; row < 148; ++row)
            for (std::size_t column = 200; column < 242; ++column)
            {
                float depth = 0.f;
                std::memcpy(&depth, rendered.mDepth.data() + (row * sCascadeWidth + column) * 4, sizeof(depth));
                const bool own = std::abs(depth - stored(10.f)) < 0.0005f;
                EXPECT_TRUE(own || std::abs(depth - stored(0.f)) < 0.0005f) << column << ',' << row << ' ' << depth;
                kept += own;
            }
        EXPECT_GT(kept, 0u);
    }

    /// groundcover.vert's bend at a vertex, without stomping.
    osg::Vec2f groundcoverBend(const osg::Vec3f& world, float height, float wind, double time)
    {
        const float strength = osg::Vec3f(wind, wind, 1.f).length();
        const auto wave = [&](double rate, float scale, float weight, bool cosine) {
            const double x = rate * time + world.x() / scale;
            const double y = rate * time + world.y() / scale;
            return osg::Vec2f(static_cast<float>(weight * (cosine ? std::cos(x) : std::sin(x))),
                static_cast<float>(weight * (cosine ? std::cos(y) : std::sin(y))));
        };
        const osg::Vec2f harmonics = wave(1., 1100.f, 1.f - 0.10f * strength, false)
            + wave(2., 750.f, 1.f - 0.04f * strength, true) + wave(3., 500.f, 1.f + 0.14f * strength, false)
            + wave(5., 200.f, 1.f + 0.28f * strength, false);
        return harmonics * ((2.f * wind + 0.1f) * std::clamp(0.02f * height, 0.f, 1.f));
    }

    /// Where a grass tuft's top sits in the cascade along x, at a time.
    float grassCasterX(Device& value, float height, float wind, double time)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["groundcoverStompMode"] = "0";
        defines["groundcoverStompIntensity"] = "0";
        CasterScene scene(value, defines, false, true);
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, false);
        osg::ref_ptr<osg::Program> program = makeGroundcoverProgram(scene);
        EXPECT_NE(program, nullptr);
        if (program == nullptr)
            return std::numeric_limits<float>::quiet_NaN();
        osg::ref_ptr<osg::Group> node = makeQuadNode(*program, osg::Vec3f(-6.f, -6.f, height),
            osg::Vec3f(12.f, 0.f, 0.f), osg::Vec3f(0.f, 12.f, 0.f), nullptr, Mask_Static);
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*node, ~0u, false);
        EXPECT_NE(source, nullptr);
        if (source == nullptr)
            return std::numeric_limits<float>::quiet_NaN();
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        scene.mScene->getNode()->addChild(scene.mScene->createChunk(
            std::move(instances), node->getBound(), false, GpuProducer::Groundcover, Mask_Static));
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        EXPECT_TRUE(views.has_value());
        if (!views.has_value())
            return std::numeric_limits<float>::quiet_NaN();
        scene.mScene->sealFrame(1);

        scene.mWindSpeed = wind;
        scene.mSimulationTime = time;
        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 0.f, 0.f, false }, true);
        Vulkan::destroyTarget(*value.mDevice, cascade);
        // The cascade stores (59 - height) / 119.
        const float stored = (59.f - height) / 119.f;
        double sum = 0.;
        std::size_t count = 0;
        for (std::size_t row = 0; row < sCascadeWidth; ++row)
            for (std::size_t column = 0; column < sCascadeWidth; ++column)
            {
                float depth = 0.f;
                std::memcpy(&depth, rendered.mDepth.data() + (row * sCascadeWidth + column) * 4, sizeof(depth));
                if (std::abs(depth - stored) > 0.002f)
                    continue;
                sum += -sShadowExtent + (column + 0.5) * 2. * sShadowExtent / sCascadeWidth;
                ++count;
            }
        EXPECT_GT(count, 0u);
        return count == 0 ? std::numeric_limits<float>::quiet_NaN() : static_cast<float>(sum / count);
    }

    TEST_F(MWRenderGpuSceneVk, bends_grass_casters_with_the_drawn_grass)
    {
        Device& value = shared();

        // A tuft's top, where the wind bends it most.
        constexpr float height = 30.f;
        constexpr float wind = 1.f;
        for (const double time : { 0.5, 3.5 })
        {
            // The drawn grass moves by its corners' mean bend.
            osg::Vec2f bend;
            for (const osg::Vec3f corner : { osg::Vec3f(-6.f, -6.f, height), osg::Vec3f(6.f, -6.f, height),
                     osg::Vec3f(-6.f, 6.f, height), osg::Vec3f(6.f, 6.f, height) })
                bend += groundcoverBend(corner, height, wind, time) / 4.f;
            ASSERT_GT(std::abs(bend.x()), 2.f) << time;
            EXPECT_NEAR(grassCasterX(value, height, wind, time), bend.x(), 0.5f) << time;
        }
    }

    TEST_F(MWRenderGpuSceneVk, reads_a_skipped_cascade)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, false);

        expectShade(rendered, 0.5f, 0.5f, sLit);
        expectShade(rendered, 0.05f, 0.05f, sLit);
        Vulkan::destroyTarget(*value.mDevice, cascade);
    }

    /// What the distant term leaves on a terrain floor.
    struct HorizonCase
    {
        bool mDistant = true;
        /// Stored horizon toward the west, radians.
        float mHorizon = 0.f;
        /// The sun's elevation in the west, radians.
        float mElevation = 0.f;
        bool mCaster = false;
        bool mUpload = true;
        float mFadeStart = 1.f;
        /// The objects receiver instead of the terrain.
        bool mObject = false;
        /// Distance to the western caster.
        float mReach = 0.f;
        /// Ground height under the floor, as a half float.
        std::uint16_t mGround = 0;
        bool mFarDefine = false;
        /// The shadow camera draws the far map.
        bool mFar = false;
        /// The replaced far map's share; it misses the floor.
        float mFarFade = 0.f;
        /// Both directions hold the horizon.
        bool mEvery = false;
        /// Overcast sky visibility's amount; zero compiles none.
        float mSky = 0.f;
        bool mReplace = false;
        /// The view carries ShadowManager::disableShadowsForStateSet's values.
        bool mDisabled = false;
        /// The water receiver instead of the terrain.
        bool mWater = false;
        /// The sun's specular colour, all channels.
        float mSpecular = 0.f;
        bool mTerrainCaster = false;
    };

    ShadowRender renderHorizon(Device& value, const HorizonCase& setup)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["distantShadows"] = setup.mDistant ? "1" : "0";
        defines["farShadows"] = setup.mFarDefine ? "1" : "0";
        defines["skyVisibility"] = setup.mSky > 0.f ? "1" : "0";
        CasterScene scene(value, defines);
        const auto& templates = TestingOpenMW::shaderTemplates();
        const auto terrain = std::find_if(templates.begin(), templates.end(),
            [](const TestingOpenMW::ShaderTemplate& entry) { return entry.mVertex == "terrain.vert"; });
        EXPECT_NE(terrain, templates.end());
        Shader::ShaderManager::DefineMap floorDefines = terrain->mDefines;
        floorDefines["normalMap"] = "0";
        floorDefines["blendMap"] = "0";
        floorDefines["exponentialFog"] = "0";
        floorDefines["radialFog"] = "0";
        floorDefines["skyBlending"] = "0";
        osg::ref_ptr<osg::Program> floor;
        if (setup.mWater)
            floor = makeWaterProgram(scene, false);
        else if (setup.mObject)
            floor = makeReceiverProgram(scene, true);
        else
            floor = scene.mShaders.getProgram("terrain", floorDefines, nullptr, {}, terrain->mCapabilities);
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->allocateImage(1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE);
        std::memset(image->data(), 0xff, 4);
        osg::ref_ptr<osg::Texture2D> white = new osg::Texture2D(image);
        // Calm water: every wave layer faces straight up.
        osg::ref_ptr<osg::Texture2D> calm
            = setup.mWater ? makeTexture(makePixels(1, 1, GL_RGBA, { 128, 128, 255, 255 })) : nullptr;

        ShadowFixture fixture = makeShadowFixture(scene, nullptr, setup.mCaster, sCasterHeight, sShadowWidth,
            floor.get(), setup.mWater ? nullptr : white.get(), calm.get());
        if (setup.mTerrainCaster)
        {
            osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, false);
            osg::ref_ptr<osg::Group> node = makeShadowQuad(*above, sCasterHeight, sCasterExtent, nullptr, Mask_Terrain);
            scene.mScene->capture(*node, GpuProducer::Terrain, Mask_Terrain);
            scene.mScene->getNode()->addChild(node);
            fixture.mCascade->setCullMask(sFarShadowMask);
        }
        if (setup.mFar)
        {
            fixture.mCascade->setUserValue("clockworkShadowMap", -1);
            fixture.mCascade->setUserValue(SceneUtil::sFarShadowTag, true);
        }
        const std::optional<ShadowViews> views = cullShadowViews(fixture);
        EXPECT_TRUE(views.has_value());
        if (!views.has_value())
            return {};
        scene.mScene->sealFrame(1);

        // Every slot holds the one western horizon.
        HorizonSetup horizon;
        horizon.mFrame.mCells = 3;
        horizon.mFrame.mSamples = 2;
        horizon.mFrame.mDirections = 2;
        const float share = std::sqrt(setup.mHorizon / (0.5f * std::numbers::pi_v<float>));
        const float reach = std::sqrt(setup.mReach / Terrain::Horizon::sReachScale);
        // Angles, then reaches, each two directions of four samples.
        auto angles = std::make_shared<std::vector<std::uint8_t>>(16, std::uint8_t{ 0 });
        std::fill_n(angles->begin(), setup.mEvery ? 8 : 4, static_cast<std::uint8_t>(std::lround(share * 255.f)));
        std::fill_n(angles->begin() + 8, 4, static_cast<std::uint8_t>(std::lround(reach * 255.f)));
        auto ground = std::make_shared<std::vector<std::uint16_t>>(4, setup.mGround);
        if (setup.mUpload)
        {
            for (std::uint32_t y = 0; y < 3; ++y)
                for (std::uint32_t x = 0; x < 3; ++x)
                    horizon.mFrame.mTiles.push_back({ x, y, angles, ground });
            if (setup.mReplace)
                horizon.mFrame.mTiles.push_back({ 0, 0, nullptr, nullptr });
            horizon.mFrame.mReady.assign(9, std::uint8_t{ 255 });
        }
        horizon.mSun = { -std::cos(setup.mElevation), 0.f, std::sin(setup.mElevation), 0.f };
        horizon.mFadeStart = setup.mFadeStart;
        horizon.mFar = setup.mFar;
        horizon.mWeather.mSkyVisibility = setup.mSky;

        std::array<Clockwork::ViewUniform, 2> disabled;
        disabled[0].mName = "maximumShadowMapDistance";
        disabled[1].mName = "shadowFadeStart";
        const std::array<float, 2> reaches{ 0.00001f, 0.f };
        for (std::size_t index = 0; index < disabled.size(); ++index)
        {
            disabled[index].mBytes = sizeof(float);
            std::memcpy(disabled[index].mValue.data(), &reaches[index], sizeof(float));
        }
        const auto adjust = [&](Clockwork::DrawPass& pass) {
            pass.mScene.mSunSpecular = osg::Vec4f(1.f, 1.f, 1.f, 1.f) * setup.mSpecular;
            if (setup.mDisabled)
                pass.mUniforms = disabled;
            if (setup.mFarFade > 0.f)
            {
                pass.mFarPrevious = pass.mFarSpace * osg::Matrixf::translate(4.f, 4.f, 0.f);
                pass.mFarParams.w() = setup.mFarFade;
            }
        };

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        ShadowRender rendered
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
                sShadowWidth, 120.f, nullptr, nullptr, &horizon, VK_SAMPLE_COUNT_1_BIT, adjust);
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return rendered;
    }

    TEST_F(MWRenderGpuSceneVk, shades_below_the_horizon)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const float low = 30.f * degree;
        const float high = 60.f * degree;
        const ShadowRender behind = renderHorizon(value, { true, 45.f * degree, low });
        const ShadowRender above = renderHorizon(value, { true, 45.f * degree, high });
        const ShadowRender near = renderHorizon(value, { true, 45.f * degree, low, false, true, 1.e6f });
        // The sun's term alone goes; the ambient stays.
        expectShade(behind, 0.5f, 0.5f, sShadowed);
        expectShade(behind, 0.1f, 0.9f, sShadowed);
        expectShade(above, 0.5f, 0.5f, sShadowed + (sLit - sShadowed) * std::sin(high));
        // Inside the cascades' own range it stays off.
        expectShade(near, 0.5f, 0.5f, sShadowed + (sLit - sShadowed) * std::sin(low));
    }

    TEST_F(MWRenderGpuSceneVk, replaces_repeated_horizon_slot)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        HorizonCase setup{ true, 45.f * degree, 30.f * degree };
        setup.mReplace = true;
        expectShade(renderHorizon(value, setup), 0.5f, 0.5f, sShadowed + (sLit - sShadowed) * std::sin(30.f * degree));
    }

    TEST_F(MWRenderGpuSceneVk, shades_objects_below_the_horizon)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const float sun = 30.f * degree;
        HorizonCase behind{ true, 45.f * degree, sun };
        behind.mObject = true;
        HorizonCase above = behind;
        above.mHorizon = 15.f * degree;
        expectShade(renderHorizon(value, behind), 0.5f, 0.5f, sShadowed);
        expectShade(renderHorizon(value, above), 0.5f, 0.5f, sShadowed + (sLit - sShadowed) * std::sin(sun));
    }

    TEST_F(MWRenderGpuSceneVk, disabled_shadows_skip_horizon)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const float sun = 30.f * degree;
        // Previews, local maps and reflections disable shadows this way.
        HorizonCase terrain{ true, 45.f * degree, sun };
        terrain.mDisabled = true;
        HorizonCase object = terrain;
        object.mObject = true;
        const float lit = sShadowed + (sLit - sShadowed) * std::sin(sun);
        expectShade(renderHorizon(value, terrain), 0.5f, 0.5f, lit);
        expectShade(renderHorizon(value, object), 0.5f, 0.5f, lit);
    }

    TEST_F(MWRenderGpuSceneVk, dims_the_ambient_under_a_hidden_overcast_sky)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        // The sun under the horizon leaves the ambient alone.
        HorizonCase open{ true, 45.f * degree, 30.f * degree };
        open.mEvery = true;
        HorizonCase hidden = open;
        hidden.mSky = 1.f;
        HorizonCase half = hidden;
        half.mSky = 0.5f;
        HorizonCase low = hidden;
        low.mHorizon = 15.f * degree;
        expectShade(renderHorizon(value, open), 0.5f, 0.5f, sShadowed);
        // A 45 degree horizon leaves a floor half the sky.
        expectShade(renderHorizon(value, hidden), 0.5f, 0.5f, 0.5f * sShadowed);
        expectShade(renderHorizon(value, half), 0.5f, 0.5f, 0.75f * sShadowed);
        // Under a lower horizon the sun lights the floor too.
        const float cosine = std::cos(15.f * degree);
        expectShade(renderHorizon(value, low), 0.5f, 0.5f,
            cosine * cosine * sShadowed + (sLit - sShadowed) * std::sin(30.f * degree));
    }

    TEST_F(MWRenderGpuSceneVk, lifts_objects_over_near_casters)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const float sun = 30.f * degree;
        // The floor stands 1024 above the ground.
        HorizonCase near{ true, 45.f * degree, sun };
        near.mObject = true;
        near.mReach = 1500.f;
        near.mGround = 0xe400;
        HorizonCase far = near;
        far.mReach = 8000.f;
        HorizonCase terrain = near;
        terrain.mObject = false;
        const float lit = sShadowed + (sLit - sShadowed) * std::sin(sun);
        expectShade(renderHorizon(value, near), 0.5f, 0.5f, lit);
        expectShade(renderHorizon(value, far), 0.5f, 0.5f, sShadowed);
        // Terrain is the ground, so it never lifts.
        expectShade(renderHorizon(value, terrain), 0.5f, 0.5f, sShadowed);
    }

    TEST_F(MWRenderGpuSceneVk, shades_behind_a_far_static_caster)
    {
        Device& value = shared();

        // The far map alone holds the caster, straight above.
        HorizonCase far{ true, 0.f, std::numbers::pi_v<float> / 2.f, true, false };
        far.mFarDefine = true;
        far.mFar = true;
        const ShadowRender rendered = renderHorizon(value, far);
        expectShade(rendered, 0.5f, 0.5f, sShadowed);
        expectShade(rendered, 0.05f, 0.05f, sLit);
    }

    TEST_F(MWRenderGpuSceneVk, shades_far_water_with_distant_shadows)
    {
        Device& value = shared();

        // The far map alone holds the caster, straight above.
        HorizonCase shaded{ true, 0.f, std::numbers::pi_v<float> / 2.f, true, false };
        shaded.mFarDefine = true;
        shaded.mFar = true;
        shaded.mWater = true;
        shaded.mSpecular = 1.f;
        HorizonCase open = shaded;
        open.mCaster = false;
        HorizonCase matte = open;
        matte.mSpecular = 0.f;
        HorizonCase near = shaded;
        near.mFadeStart = 1.e6f;
        const float water = shade(renderHorizon(value, matte), 0.5f, 0.5f);
        const float glint = shade(renderHorizon(value, open), 0.5f, 0.5f) - water;
        ASSERT_GT(glint, 0.2f);
        // Past the cascades the far shadow hides the sun's glint.
        EXPECT_NEAR(shade(renderHorizon(value, shaded), 0.5f, 0.5f), water, 0.02f);
        // Inside their range the cascades alone shade water.
        EXPECT_NEAR(shade(renderHorizon(value, near), 0.5f, 0.5f), water + glint, 0.02f);
    }

    TEST_F(MWRenderGpuSceneVk, shades_water_behind_terrain)
    {
        Device& value = shared();
        HorizonCase terrain{ true, 0.f, std::numbers::pi_v<float> / 2.f };
        terrain.mFarDefine = true;
        terrain.mFar = true;
        terrain.mWater = true;
        terrain.mSpecular = 1.f;
        terrain.mTerrainCaster = true;
        terrain.mGround = 0xe400;
        HorizonCase open = terrain;
        open.mTerrainCaster = false;
        HorizonCase matte = open;
        matte.mSpecular = 0.f;
        HorizonCase near = terrain;
        near.mFadeStart = 1.e6f;
        const float water = shade(renderHorizon(value, matte), 0.5f, 0.5f);
        const ShadowRender visible = renderHorizon(value, open);
        const float clear = shade(visible, 0.5f, 0.5f);
        ASSERT_GT(clear - water, 0.2f);
        const ShadowRender blocked = renderHorizon(value, terrain);
        EXPECT_NEAR(shade(blocked, 0.5f, 0.5f), water, 0.02f);
        EXPECT_NEAR(shade(blocked, 0.05f, 0.05f), shade(visible, 0.05f, 0.05f), 0.02f);
        EXPECT_NEAR(shade(renderHorizon(value, near), 0.5f, 0.5f), clear, 0.02f);
    }

    TEST(MWRenderFarShadows, finishes_before_replacing_maps)
    {
        constexpr int tiles = SceneUtil::FarShadowMap::sTiles * SceneUtil::FarShadowMap::sTiles;
        for (const double elapsed : { 1. / 30., 1. / 60., 1. / 144., 0. })
        {
            float weight = 1.f;
            float previous = 1.f;
            for (int tile = 0; tile < tiles; ++tile)
            {
                weight = Clockwork::farShadowFade(weight, elapsed, tile);
                EXPECT_LE(weight, previous);
                EXPECT_GE(weight, 0.f);
                previous = weight;
            }
            // Dropping a lit map must not reveal its dark successor.
            EXPECT_FLOAT_EQ(weight, 0.f) << elapsed;
        }
        EXPECT_FLOAT_EQ(Clockwork::farShadowFade(1.f, 0.125, -1), 0.5f);
        EXPECT_FLOAT_EQ(Clockwork::farShadowFade(0.5f, 1., -1), 0.f);
        // A retried tile never brings the outgoing map back.
        EXPECT_FLOAT_EQ(Clockwork::farShadowFade(0.1f, 0., 0), 0.1f);
    }

    TEST_F(MWRenderGpuSceneVk, crossfades_a_replaced_far_map)
    {
        Device& value = shared();

        HorizonCase current{ true, 0.f, std::numbers::pi_v<float> / 2.f, true, false };
        current.mFarDefine = true;
        current.mFar = true;
        HorizonCase half = current;
        half.mFarFade = 0.5f;
        HorizonCase replaced = current;
        replaced.mFarFade = 1.f;
        expectShade(renderHorizon(value, current), 0.5f, 0.5f, sShadowed);
        // Mid-fade lies between the two maps.
        expectShade(renderHorizon(value, half), 0.5f, 0.5f, 0.5f * (sShadowed + sLit));
        expectShade(renderHorizon(value, replaced), 0.5f, 0.5f, sLit);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_frame_without_a_far_map)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        HorizonCase undrawn{ true, 45.f * degree, 30.f * degree, true };
        undrawn.mFarDefine = true;
        HorizonCase off = undrawn;
        off.mFarDefine = false;
        const ShadowRender with = renderHorizon(value, undrawn);
        ASSERT_FALSE(with.mPixels.empty());
        EXPECT_EQ(with.mPixels, renderHorizon(value, off).mPixels);
    }

    TEST_F(MWRenderGpuSceneVk, takes_the_darker_shadow)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const float sun = 30.f * degree;
        const ShadowRender both = renderHorizon(value, { true, 45.f * degree, sun, true });
        const ShadowRender cascade = renderHorizon(value, { true, 0.f, sun, true });
        // Overlapping shadows darken a point only once.
        expectShade(both, 0.5f, 0.5f, sShadowed);
        expectShade(both, 0.05f, 0.05f, sShadowed);
        expectShade(cascade, 0.5f, 0.5f, sShadowed);
        expectShade(cascade, 0.05f, 0.05f, sShadowed + (sLit - sShadowed) * std::sin(sun));
    }

    TEST_F(MWRenderGpuSceneVk, leaves_the_frame_without_the_setting)
    {
        Device& value = shared();

        constexpr float degree = std::numbers::pi_v<float> / 180.f;
        const ShadowRender uploaded = renderHorizon(value, { false, 45.f * degree, 30.f * degree, true });
        const ShadowRender none = renderHorizon(value, { false, 45.f * degree, 30.f * degree, true, false });
        ASSERT_FALSE(uploaded.mPixels.empty());
        EXPECT_EQ(uploaded.mPixels, none.mPixels);
    }
}
