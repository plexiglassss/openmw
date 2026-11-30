#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/clockwork/scene/gpuscenevk.hpp>
#include <apps/openmw/mwrender/gpuscenekeys.hpp>
#include <apps/openmw/mwrender/gpuscenematerial.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>

#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/terrain/material.hpp>
#include <components/toutf8/toutf8.hpp>
#include <components/vfs/manager.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/ColorMaski>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/PolygonOffset>
#include <osg/Program>
#include <osg/Sampler>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osgUtil/SceneView>

namespace Shader
{
    struct ShaderManagerFixture
    {
        static std::unique_lock<std::mutex> lockTwins(ShaderManager& manager)
        {
            return std::unique_lock<std::mutex>(manager.mSpirvMutex);
        }
    };
}

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    void expectMaterialFrame(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, float first, float second)
    {
        SCOPED_TRACE(frame);
        const RenderedScene rendered = renderScene(value, scene, view, frame, slot);

        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 9, 1, 0.8f);
        expectAlpha(rendered, 9, 16, first);
        expectAlpha(rendered, 25, 16, second);
        EXPECT_EQ(rendered.mDraws, 2u);
    }

    TEST_F(MWRenderGpuSceneVk, prepared_requests_cover_draws)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        renderScene(value, scene, *view, 0, 0, true);
        auto program = makeDepthProgram(scene, false, false);
        ASSERT_NE(program, nullptr);
        auto surface = makeSurface(*program, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
        setUnitAlpha(surface);
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        scene.mScene->setPassProfile(profile);
        const auto materials
            = collectMaterials(*surface.mRoot, scene.mShaders, scene.mScene->getMaterialMode(), true, false, {}, true);
        ASSERT_EQ(materials.size(), 1u);
        ASSERT_TRUE(scene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        auto& table = *scene.mScene->pipelines();
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(60)));
        const auto queued = table.progress().mQueued;
        const auto builds = value.mCache->stats().mCreated;
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        const auto misses = Clockwork::CompileScope::misses();
        Clockwork::CompileScope gameplay(false);
        for (unsigned frame = 1; frame <= 3; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const auto rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight, true);
            ASSERT_EQ(rendered.mDraws, 1u);
            expectAlpha(rendered, 62, 16, 0.4f);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        EXPECT_EQ(value.mCache->stats().mCreated, builds);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_prepared_twins_current)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        auto view = makeCullView(*root);
        auto program = makeDepthProgram(scene, false, false);
        ASSERT_NE(program, nullptr);
        auto surface = makeSurface(*program, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
        setUnitAlpha(surface);
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        scene.mScene->setPassProfile(profile);
        const auto materials
            = collectMaterials(*surface.mRoot, scene.mShaders, scene.mScene->getMaterialMode(), true, false, {}, true);
        ASSERT_EQ(materials.size(), 1u);
        // Twins built before the first frame need no rebuild.
        ASSERT_TRUE(scene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        ASSERT_TRUE(scene.mScene->pipelines()->waitDone(std::chrono::seconds(60)));
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const auto rendered = renderScene(value, scene, *view, 0, 0, true);
        EXPECT_EQ(rendered.mDraws, 1u);
        EXPECT_TRUE(scene.mScene->twinsCurrent());
    }

    TEST_F(MWRenderGpuSceneVk, prepares_water_sides_for_the_main_view_only)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
        state->setRenderBinDetails(10, "DepthSortedBin");
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = state;
        bucket.mProgram = program;
        bucket.mBin = 10;
        bucket.mOrder = GpuSceneVkFixture::BinOrder::Depth;
        bucket.mFade = GpuSceneVkFixture::FadePhase::Blended;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        // Maps and reflections keep one sample; the main view has four.
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, false, {}, keys));
        // The crossing actor's depth keeps its water side.
        const auto crossing = device.twin(
            *scene.mScene, *program, true, false, false, false, GpuSceneVkFixture::FadePhase::None, 0, true);
        ASSERT_NE(crossing, nullptr);
        const auto sides = [&](VkSampleCountFlagBits samples) {
            return std::count_if(keys.begin(), keys.end(), [&](const GpuSceneVkFixture::Device::RangeKey& key) {
                return key.mProgram == crossing && key.mKey.mSamples == static_cast<std::uint32_t>(samples);
            });
        };
        EXPECT_GT(sides(VK_SAMPLE_COUNT_4_BIT), 0);
        EXPECT_EQ(sides(VK_SAMPLE_COUNT_1_BIT), 0);
    }

    bool containsKey(
        const std::vector<GpuSceneVkFixture::Device::RangeKey>& keys, const GpuSceneVkFixture::Device::RangeKey& drawn)
    {
        return std::any_of(keys.begin(), keys.end(), [&](const GpuSceneVkFixture::Device::RangeKey& key) {
            return key.mKey == drawn.mKey && key.mProgram == drawn.mProgram;
        });
    }

    TEST_F(MWRenderGpuSceneVk, prepares_the_reflection_probe_as_drawn)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeWaterProgram(scene, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        // Water writes no depth and clamps it.
        state->setAttributeAndModes(new osg::Depth(osg::Depth::GEQUAL, 0, 1, false), osg::StateAttribute::ON);
        state->setMode(GL_DEPTH_CLAMP, osg::StateAttribute::ON);
        state->setRenderBinDetails(10, "DepthSortedBin");
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = state;
        bucket.mProgram = program;
        bucket.mBin = 10;
        bucket.mOrder = GpuSceneVkFixture::BinOrder::Depth;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, true, {}, keys));
        // The pass probeReflection draws the water with.
        Clockwork::DrawPass probe;
        probe.mPhase = Clockwork::DrawPhase::AfterResolve;
        probe.mReflectionProbe = true;
        probe.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        probe.mSamples = VK_SAMPLE_COUNT_4_BIT;
        if (value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12)
            probe.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        GpuSceneVkFixture::Range range;
        range.mStateSet = state.get();
        range.mProgram = program.get();
        range.mSource = GpuSceneVkFixture::DrawSource::Dynamic;
        GpuSceneVkFixture::Device::RangeKey drawn;
        ASSERT_EQ(device.rangeKey(*scene.mScene, probe, range, nullptr, false, 0, drawn),
            GpuSceneVkFixture::Device::RangeVerdict::Draw);
        EXPECT_TRUE(drawn.mKey.mDepthOnly);
        EXPECT_TRUE(drawn.mKey.mDepthClamp);
        EXPECT_TRUE(containsKey(keys, drawn));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_the_sky_for_reflections)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::Depth(osg::Depth::GEQUAL, 0, 1, false), osg::StateAttribute::ON);
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = state;
        bucket.mProgram = program;
        bucket.mBin = RenderBin_Sky;
        bucket.mOrder = GpuSceneVkFixture::BinOrder::Traversal;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, true, false, {}, keys));
        // The reflection view: one sample over the scene's depth.
        Clockwork::DrawPass reflection;
        reflection.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        reflection.mDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        reflection.mReflection = true;
        reflection.mMirrored = true;
        GpuSceneVkFixture::Range range;
        range.mStateSet = state.get();
        range.mProgram = program.get();
        range.mSource = GpuSceneVkFixture::DrawSource::Dynamic;
        GpuSceneVkFixture::Device::RangeKey drawn;
        ASSERT_EQ(device.rangeKey(*scene.mScene, reflection, range, nullptr, false, 0, drawn),
            GpuSceneVkFixture::Device::RangeVerdict::Draw);
        EXPECT_TRUE(containsKey(keys, drawn));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_opaque_keys_under_effect_roots)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = new osg::StateSet;
        bucket.mProgram = program;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mPrepass = true;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, false, {}, keys));
        // An effect root adds this mask to any model.
        osg::ref_ptr<osg::StateSet> effect = new osg::StateSet;
        effect->setAttribute(new osg::ColorMaski(1, false, false, false, false));
        Clockwork::DrawPass main;
        main.mPhase = Clockwork::DrawPhase::BeforeResolve;
        main.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        main.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        main.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        main.mSamples = VK_SAMPLE_COUNT_4_BIT;
        GpuSceneVkFixture::Range range;
        range.mStateSet = effect.get();
        range.mProgram = program.get();
        for (const bool prepassed : { true, false })
        {
            GpuSceneVkFixture::Device::RangeKey drawn;
            ASSERT_EQ(device.rangeKey(*scene.mScene, main, range, nullptr, prepassed, 0, drawn),
                GpuSceneVkFixture::Device::RangeVerdict::Draw);
            EXPECT_FALSE(drawn.mKey.mNormalsWrite);
            EXPECT_TRUE(containsKey(keys, drawn)) << "prepassed " << prepassed;
        }
    }

    TEST_F(MWRenderGpuSceneVk, prepares_unprepassed_static_colour)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = new osg::StateSet;
        bucket.mProgram = program;
        bucket.mSplitsFades = true;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mPrepass = true;
        for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            profile.mSamples = samples;
            for (const auto normals : { VK_FORMAT_UNDEFINED, VK_FORMAT_R16G16B16A16_SFLOAT })
            {
                profile.mNormalsFormat = normals;
                std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
                ASSERT_TRUE(device.profileKeys(*scene.mScene, bucket, profile, 0, keys));
                ASSERT_FALSE(keys.empty());
                auto& table = *scene.mScene->pipelines();
                for (const auto& key : keys)
                    table.request(key.mKey, key.mProgram);
                ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
                Clockwork::DrawPass pass;
                pass.mPhase = Clockwork::DrawPhase::BeforeResolve;
                pass.mColourFormat = profile.mColourFormat;
                pass.mDepthFormat = profile.mDepthFormat;
                pass.mNormalsFormat = normals;
                pass.mSamples = samples;
                GpuSceneVkFixture::Range range;
                range.mStateSet = bucket.mStateSet.get();
                range.mProgram = program.get();
                const auto misses = Clockwork::CompileScope::misses();
                const auto queued = table.progress().mQueued;
                for (const auto split :
                    { decltype(range.mSplit)::Whole, decltype(range.mSplit)::Steady, decltype(range.mSplit)::Fading })
                {
                    range.mSplit = split;
                    for (const bool prepassed : { true, false, true })
                    {
                        GpuSceneVkFixture::Device::RangeKey drawn;
                        ASSERT_EQ(device.rangeKey(*scene.mScene, pass, range, nullptr, prepassed, 0, drawn),
                            GpuSceneVkFixture::Device::RangeVerdict::Draw);
                        drawn.mKey.mLocalSlots = true;
                        EXPECT_TRUE(containsKey(keys, drawn));
                        EXPECT_EQ(drawn.mKey.mDepthWrite, !prepassed);
                        EXPECT_EQ(
                            drawn.mKey.mDepthCompare, prepassed ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_GREATER_OR_EQUAL);
                        Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
                        EXPECT_NE(table.request(drawn.mKey, drawn.mProgram), VK_NULL_HANDLE);
                    }
                }
                EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
                EXPECT_EQ(table.progress().mQueued, queued);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, prepares_actor_receiver_depth)
    {
        Device& value = shared();
        for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            SCOPED_TRACE(samples);
            Scene scene(value);
            const auto program = makeReceiverProgram(scene, true, true);
            ASSERT_NE(program, nullptr);
            GpuSceneVkFixture::Bucket bucket;
            bucket.mStateSet = new osg::StateSet;
            bucket.mStateSet->setAttributeAndModes(
                new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
            bucket.mStateSet->setRenderBinDetails(RenderBin_DepthSorted, "DepthSortedBin");
            bucket.mBin = RenderBin_DepthSorted;
            bucket.mOrder = decltype(bucket.mOrder)::Depth;
            bucket.mProgram = program;
            GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            Clockwork::PassProfile profile;
            profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
            profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
            profile.mSamples = samples == VK_SAMPLE_COUNT_1_BIT ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
            profile.mFirstPersonSamples = samples;
            profile.mPrepass = true;
            profile.mSlotSurface = true;
            std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
            ASSERT_TRUE(device.profileKeys(*scene.mScene, bucket, profile, 0, keys));
            auto& table = *scene.mScene->pipelines();
            for (const auto& key : keys)
                table.request(key.mKey, key.mProgram);
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
            Clockwork::DrawPass pass;
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            pass.mReceiver = 1;
            pass.mDepthFormat = profile.mDepthFormat;
            pass.mSamples = samples;
            if (value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && samples != VK_SAMPLE_COUNT_1_BIT)
                pass.mColourFormat = profile.mColourFormat;
            GpuSceneVkFixture::Range range;
            range.mStateSet = bucket.mStateSet.get();
            range.mProgram = program.get();
            const auto misses = Clockwork::CompileScope::misses();
            const auto queued = table.progress().mQueued;
            for (const auto source : { GpuSceneVkFixture::DrawSource::Dynamic, GpuSceneVkFixture::DrawSource::Mutable })
            {
                range.mSource = source;
                GpuSceneVkFixture::Device::RangeKey drawn;
                ASSERT_EQ(device.rangeKey(*scene.mScene, pass, range, nullptr, false, 0, drawn),
                    GpuSceneVkFixture::Device::RangeVerdict::Draw);
                drawn.mKey.mLocalSlots = true;
                EXPECT_TRUE(containsKey(keys, drawn));
                EXPECT_FALSE(drawn.mKey.mSlotSurface);
                const Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
                EXPECT_NE(table.request(drawn.mKey, drawn.mProgram), VK_NULL_HANDLE);
            }
            EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
            EXPECT_EQ(table.progress().mQueued, queued);
        }
    }

    TEST_F(MWRenderGpuSceneVk, prepares_unprepassed_dynamic_colour)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A bucket whose statics never split their fades.
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = new osg::StateSet;
        bucket.mProgram = program;
        bucket.mSplitsFades = false;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mPrepass = true;
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.profileKeys(*scene.mScene, bucket, profile, 0, keys));
        auto& table = *scene.mScene->pipelines();
        for (const auto& key : keys)
            table.request(key.mKey, key.mProgram);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        Clockwork::DrawPass pass;
        pass.mPhase = Clockwork::DrawPhase::BeforeResolve;
        pass.mColourFormat = profile.mColourFormat;
        pass.mDepthFormat = profile.mDepthFormat;
        GpuSceneVkFixture::Range range;
        range.mStateSet = bucket.mStateSet.get();
        range.mProgram = program.get();
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        // Hi-Z off draws every range without the prepass.
        for (const auto source : { GpuSceneVkFixture::DrawSource::Static, GpuSceneVkFixture::DrawSource::Dynamic,
                 GpuSceneVkFixture::DrawSource::Mutable })
        {
            range.mSource = source;
            for (const bool prepassed : { true, false })
            {
                GpuSceneVkFixture::Device::RangeKey drawn;
                ASSERT_EQ(device.rangeKey(*scene.mScene, pass, range, nullptr, prepassed, 0, drawn),
                    GpuSceneVkFixture::Device::RangeVerdict::Draw);
                drawn.mKey.mLocalSlots = true;
                Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
                EXPECT_NE(table.request(drawn.mKey, drawn.mProgram), VK_NULL_HANDLE)
                    << "source " << static_cast<int>(source) << " prepassed " << prepassed;
            }
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_every_bucket_for_a_changed_profile)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        osg::ref_ptr<const osg::Program> program
            = scene.mShaders.getInstancedProgram(*cold, scene.mScene->getMaterialMode(), false, true);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        const GpuScene::Id id = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);
        const GpuSceneVkFixture::Bucket bucket = GpuSceneVkFixture::buckets(*scene.mScene)[id];
        // Upgrades draw HDR targets; all classic draws eight bits.
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mPrepass = true;
        scene.mScene->setPassProfile(profile);
        EXPECT_FALSE(scene.mScene->prepareProfile());
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        scene.mScene->setPassProfile(profile);
        EXPECT_TRUE(scene.mScene->prepareProfile());
        EXPECT_FALSE(scene.mScene->prepareProfile());
        auto& table = *scene.mScene->pipelines();
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        Clockwork::DrawPass pass;
        pass.mPhase = Clockwork::DrawPhase::BeforeResolve;
        pass.mColourFormat = profile.mColourFormat;
        pass.mDepthFormat = profile.mDepthFormat;
        GpuSceneVkFixture::Range range;
        range.mStateSet = bucket.mStateSet.get();
        range.mProgram = bucket.mProgram.get();
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        // Either Hi-Z mode finds its keys in this profile.
        for (const auto source : { GpuSceneVkFixture::DrawSource::Static, GpuSceneVkFixture::DrawSource::Dynamic })
        {
            range.mSource = source;
            for (const bool prepassed : { true, false })
            {
                GpuSceneVkFixture::Device::RangeKey drawn;
                ASSERT_EQ(device.rangeKey(*scene.mScene, pass, range, nullptr, prepassed, 0, drawn),
                    GpuSceneVkFixture::Device::RangeVerdict::Draw);
                drawn.mKey.mLocalSlots = true;
                Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
                EXPECT_NE(table.request(drawn.mKey, drawn.mProgram), VK_NULL_HANDLE)
                    << "source " << static_cast<int>(source) << " prepassed " << prepassed;
            }
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_first_person_blends_without_the_mask)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        osg::ref_ptr<const osg::Program> program
            = scene.mShaders.getInstancedProgram(*cold, scene.mScene->getMaterialMode(), false, true);
        ASSERT_NE(program, nullptr);
        // An opaque part under the first-person root.
        osg::ref_ptr<osg::StateSet> root = new osg::StateSet;
        root->setRenderBinDetails(RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        osg::ref_ptr<osg::StateSet> part = new osg::StateSet(*root, osg::CopyOp::SHALLOW_COPY);
        const std::vector<MaterialRecipe> materials{ { part, program, false, true } };
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        auto& table = *scene.mScene->pipelines();
        ASSERT_TRUE(scene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        // Invisibility's transparency updater blends it without the mask.
        osg::ref_ptr<osg::StateSet> updater = new osg::StateSet;
        updater->setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
        updater->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        updater->setRenderBinMode(osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        const std::array<const osg::StateSet*, 2> path{ root.get(), updater.get() };
        osg::ref_ptr<osg::StateSet> blended = mergeSurfaceState(path);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mLayersActive = value.mDevice->caps().mLayerAtomics && value.mDevice->caps().mPixelInterlock;
        const GpuScene::Id id = GpuSceneVkFixture::bucket(*scene.mScene, *blended, *program);
        const GpuSceneVkFixture::Bucket bucket = GpuSceneVkFixture::buckets(*scene.mScene)[id];
        ASSERT_EQ(bucket.mBin, RenderBin_FirstPerson);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.profileKeys(*scene.mScene, bucket, profile, device.layerKind(*scene.mScene, bucket), keys));
        ASSERT_FALSE(keys.empty());
        EXPECT_TRUE(std::any_of(
            keys.begin(), keys.end(), [](const auto& key) { return key.mKey.mBlend && key.mKey.mNormalsWrite; }));
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            for (const auto& key : keys)
                EXPECT_NE(table.request(key.mKey, key.mProgram), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, sets_winding_per_draw)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDynamicFrontFace)
            GTEST_SKIP() << "Pipelines keep the winding on this device";
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> upright = new osg::StateSet;
        // attach() turns parts on left bones clockwise.
        osg::ref_ptr<osg::StateSet> left = new osg::StateSet;
        left->setAttributeAndModes(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
        Clockwork::DrawPass pass;
        pass.mPhase = Clockwork::DrawPhase::BeforeResolve;
        pass.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        pass.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        pass.mSamples = VK_SAMPLE_COUNT_1_BIT;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const auto drawn = [&](const osg::StateSet& state) {
            GpuSceneVkFixture::Range range;
            range.mStateSet = &state;
            range.mProgram = program.get();
            range.mSource = GpuSceneVkFixture::DrawSource::Dynamic;
            GpuSceneVkFixture::Device::RangeKey key;
            EXPECT_EQ(device.rangeKey(*scene.mScene, pass, range, nullptr, false, 0, key),
                GpuSceneVkFixture::Device::RangeVerdict::Draw);
            return key;
        };
        const GpuSceneVkFixture::Device::RangeKey plain = drawn(*upright);
        const GpuSceneVkFixture::Device::RangeKey mirrored = drawn(*left);
        // One pipeline draws both; the draw sets the winding.
        EXPECT_FALSE(plain.mClockwise);
        EXPECT_TRUE(mirrored.mClockwise);
        EXPECT_TRUE(mirrored.mKey.mDynamicFrontFace);
        EXPECT_TRUE(mirrored.mKey == plain.mKey);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_left_parts_with_their_winding)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        osg::ref_ptr<const osg::Program> program
            = scene.mShaders.getInstancedProgram(*cold, scene.mScene->getMaterialMode(), false, true);
        ASSERT_NE(program, nullptr);
        // An opaque part and a sorted blended one.
        osg::ref_ptr<osg::StateSet> opaque = new osg::StateSet;
        osg::ref_ptr<osg::StateSet> blended = new osg::StateSet;
        blended->setMode(GL_BLEND, osg::StateAttribute::ON);
        blended->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        blended->setRenderBinDetails(10, "DepthSortedBin");
        const std::vector<MaterialRecipe> materials{ { opaque, program, false, true },
            { blended, program, false, true } };
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mPrepass = true;
        profile.mPostDepth = true;
        auto& table = *scene.mScene->pipelines();
        ASSERT_TRUE(scene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        ASSERT_TRUE(scene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT, true));
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mLayersActive = value.mDevice->caps().mLayerAtomics && value.mDevice->caps().mPixelInterlock;
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        for (const MaterialRecipe& material : materials)
        {
            // attach() turns parts on left bones clockwise.
            osg::ref_ptr<osg::StateSet> left = new osg::StateSet(*material.mState, osg::CopyOp::SHALLOW_COPY);
            left->setAttributeAndModes(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
            const GpuScene::Id plain = GpuSceneVkFixture::bucket(*scene.mScene, *left, *program);
            // Unbatched parts of a fading actor keep it too.
            for (const GpuScene::Id id : { plain, GpuSceneVkFixture::fadeBucket(*scene.mScene, plain) })
            {
                const GpuSceneVkFixture::Bucket bucket = GpuSceneVkFixture::buckets(*scene.mScene)[id];
                ASSERT_TRUE(
                    device.profileKeys(*scene.mScene, bucket, profile, device.layerKind(*scene.mScene, bucket), keys));
            }
        }
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            for (const auto& key : keys)
                EXPECT_NE(table.request(key.mKey, key.mProgram), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_slot_keys_when_the_surface_goes)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = new osg::StateSet;
        bucket.mProgram = program;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mPrepass = true;
        profile.mSlotSurface = true;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& table = *scene.mScene->pipelines();
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, false, {}, keys));
        ASSERT_TRUE(std::any_of(keys.begin(), keys.end(),
            [](const GpuSceneVkFixture::Device::RangeKey& key) { return key.mKey.mSlotSurface; }));
        for (const auto& key : keys)
            table.request(key.mKey, key.mProgram);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        scene.mScene->setPassProfile(profile);
        // Settings drop the surface; no bucket is captured.
        scene.mScene->prepareWishes(false, nullptr, true);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        profile.mSlotSurface = false;
        keys.clear();
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, false, {}, keys));
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            for (const auto& key : keys)
                EXPECT_NE(table.request(key.mKey, key.mProgram), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, prepares_captured_keys_for_post_wishes)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // Captured out of view: no settle or draw asks again.
        osg::ref_ptr<osg::StateSet> opaque = new osg::StateSet;
        osg::ref_ptr<osg::StateSet> sorted = new osg::StateSet;
        sorted->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        sorted->setRenderBinDetails(10, "DepthSortedBin");
        const std::array ids{ GpuSceneVkFixture::bucket(*scene.mScene, *opaque, *program),
            GpuSceneVkFixture::bucket(*scene.mScene, *sorted, *program) };
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mPrepass = true;
        scene.mScene->setPassProfile(profile);
        // Post processing turns on with normals and blended depth.
        Clockwork::PostWish post;
        post.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        post.mPostDepth = true;
        auto& table = *scene.mScene->pipelines();
        scene.mScene->prepareWishes(false, &post, false);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
        profile.mNormalsFormat = post.mNormalsFormat;
        profile.mPostDepth = post.mPostDepth;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        const auto take = [&](GpuScene::Id id) {
            const GpuSceneVkFixture::Bucket bucket = GpuSceneVkFixture::buckets(*scene.mScene)[id];
            return device.profileKeys(*scene.mScene, bucket, profile, 0, keys);
        };
        ASSERT_TRUE(take(ids[0]));
        EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const GpuSceneVkFixture::Device::RangeKey& key) {
            return key.mKey.mNormalsFormat == VK_FORMAT_R16G16B16A16_SFLOAT;
        }));
        const std::size_t opaqueKeys = keys.size();
        ASSERT_TRUE(take(ids[1]));
        // The blended depth pass writes no colour.
        EXPECT_TRUE(std::any_of(std::next(keys.begin(), static_cast<std::ptrdiff_t>(opaqueKeys)), keys.end(),
            [](const GpuSceneVkFixture::Device::RangeKey& key) {
                return key.mKey.mColourFormat == VK_FORMAT_UNDEFINED;
            }));
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            for (const auto& key : keys)
                EXPECT_NE(table.request(key.mKey, key.mProgram), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(120)));
    }

    TEST_F(MWRenderGpuSceneVk, finds_streamed_twins)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        const auto prepared = device.twin(*scene.mScene, *program);
        ASSERT_NE(prepared, nullptr);
        osg::ref_ptr<osg::Program> streamed = osg::clone(program.get(), osg::CopyOp::SHALLOW_COPY);
        ASSERT_NE(streamed, nullptr);
        ASSERT_NE(streamed, program);
        const auto queued = scene.mScene->pipelines()->progress().mQueued;
        const auto misses = Clockwork::CompileScope::misses();
        std::promise<void> started;
        auto twins = Shader::ShaderManagerFixture::lockTwins(scene.mShaders);
        auto request = std::async(std::launch::async, [&] {
            Clockwork::CompileScope gameplay(false);
            started.set_value();
            return device.twin(*scene.mScene, *streamed);
        });
        started.get_future().wait();
        const auto status = request.wait_for(std::chrono::milliseconds(20));
        twins.unlock();
        EXPECT_EQ(status, std::future_status::timeout);
        EXPECT_EQ(request.get(), prepared);
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(scene.mScene->pipelines()->progress().mQueued, queued);
    }

    TEST_F(MWRenderGpuSceneVk, retains_materials_across_cameras)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeDepthProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface
            = makeSurface(*program, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
        setUnitAlpha(surface);
        surface.mGeometry->setDataVariance(osg::Object::DYNAMIC);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        osg::ref_ptr<osg::Camera> nested = new osg::Camera;
        nested->setRenderOrder(osg::Camera::PRE_RENDER);
        nested->setCullingActive(false);
        nested->addChild(scene.mScene->getNode());
        root->addChild(nested);
        root->addChild(surface.mRoot);
        auto view = makeCullView(*root);
        auto override = scene.mShaders.getProgram("depthclipped", {}, nullptr, {},
            Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        ASSERT_NE(override, nullptr);
        root->getOrCreateStateSet()->setAttributeAndModes(
            override, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const RenderedScene rendered = renderScene(value, scene, *view, 1, 0);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 62, 16, 0.4f);
    }

    TEST_F(MWRenderGpuSceneVk, retains_materials_across_visitors)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeDepthProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        auto surface = makeSurface(*program, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
        setUnitAlpha(surface);
        surface.mGeometry->setDataVariance(osg::Object::DYNAMIC);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(surface.mRoot);
        root->addChild(scene.mScene->getNode());
        auto override = scene.mShaders.getProgram("depthclipped", {}, nullptr, {},
            Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        ASSERT_NE(override, nullptr);
        root->getOrCreateStateSet()->setAttributeAndModes(
            override, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        std::array views{ makeCullView(*root), makeCullView(*root) };
        views[1]->setCamera(views[0]->getCamera(), false);
        for (unsigned int frame = 1; frame <= 6; ++frame)
        {
            SCOPED_TRACE(frame);
            auto& view = *views[frame % views.size()];
            cullFrame(*root, view, frame);
            if (frame <= 2)
            {
                scene.mScene->discardFrame(frame);
                continue;
            }
            scene.mScene->sealFrame(frame);
            const auto rendered = renderScene(value, scene, view, frame, frame % Vulkan::sFramesInFlight);
            expectAlpha(rendered, 62, 16, 0.4f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, tracks_scene_state_changes)
    {
        Device& value = shared();
        for (const bool nested : { false, true })
        {
            SCOPED_TRACE(nested);
            Scene scene(value);
            auto program = makeDepthProgram(scene, false, true);
            ASSERT_NE(program, nullptr);
            auto surface = makeSurface(*program, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
            setUnitAlpha(surface);
            surface.mGeometry->setDataVariance(osg::Object::DYNAMIC);
            scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
            osg::ref_ptr<SceneUtil::LightManager> root = new SceneUtil::LightManager;
            root->setLightingMask(0);
            scene.mScene->setLightManager(root);
            osg::ref_ptr<osg::Group> parent = new osg::Group;
            osg::Group* top = nested ? root.get() : parent.get();
            osg::Group* content = nested ? parent.get() : root.get();
            top->addChild(content);
            content->addChild(surface.mRoot);
            content->addChild(scene.mScene->getNode());
            auto override = scene.mShaders.getProgram("depthclipped", {}, nullptr, {},
                Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
            ASSERT_NE(override, nullptr);
            parent->getOrCreateStateSet()->setAttributeAndModes(
                override, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            const std::array<osg::ref_ptr<osg::StateSet>, 2> states{ new osg::StateSet, new osg::StateSet };
            auto view = makeCullView(*top);
            for (unsigned int frame = 1; frame <= 4; ++frame)
            {
                SCOPED_TRACE(frame);
                root->setStateSet(states[frame % states.size()]);
                cullFrame(*top, *view, frame);
                if (frame == 1)
                {
                    scene.mScene->discardFrame(frame);
                    continue;
                }
                scene.mScene->sealFrame(frame);
                const auto rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                expectAlpha(rendered, 62, 16, 0.4f);
            }
        }
    }

    osg::Matrixf flipMatrix()
    {
        osg::Matrixf matrix;
        matrix.makeIdentity();
        matrix(0, 0) = -1;
        matrix(3, 0) = 1;
        return matrix;
    }

    osg::ref_ptr<osg::Geometry> makePass(osg::Texture2D& diffuse, osg::Texture2D* blend,
        osg::BlendFunc::BlendFuncMode source, osg::BlendFunc::BlendFuncMode destination,
        const osg::Matrixf& diffuseMatrix, const osg::Matrixf& blendMatrix)
    {
        osg::ref_ptr<osg::Geometry> geometry
            = osg::createTexturedQuadGeometry(osg::Vec3(-1, -1, 0), osg::Vec3(2, 0, 0), osg::Vec3(0, 2, 0));
        geometry->setTexCoordArray(1, geometry->getTexCoordArray(0), osg::Array::BIND_PER_VERTEX);
        osg::StateSet* state = geometry->getOrCreateStateSet();
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(source, destination), osg::StateAttribute::ON);
        state->setTextureAttribute(0, &diffuse);
        state->addUniform(new osg::Uniform("texMat0", diffuseMatrix));
        state->addUniform(new osg::Uniform("texMat1", blendMatrix));
        if (blend != nullptr)
            state->setTextureAttribute(1, blend);
        return geometry;
    }

    TEST_F(MWRenderGpuSceneVk, lands_a_texture_on_a_set_one_slot)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(makeImage());
        osg::ref_ptr<osg::Sampler> sampler = new osg::Sampler;

        GpuSceneVkFixture::Pending material{};
        material.mIndex = 0;
        material.mTextures[0] = texture;
        material.mSamplers[0] = sampler;

        value.mRing->begin(0);
        device.setMaterial(material);
        value.mSet->update();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_EQ(device.mSlots.size(), 1u);
        EXPECT_EQ(device.mSlots.begin()->second.mHandle.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
        const std::uint32_t slot = device.mSlots.begin()->second.mHandle.mSlot;
        EXPECT_EQ(material.mRecord.mMaps[0], slot + 1);
        EXPECT_EQ(material.mRecord.mMaps[1], 0u);
    }

    TEST_F(MWRenderGpuSceneVk, shares_image_slots)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Image> image = makeImage();
        osg::ref_ptr<osg::Texture2D> first = new osg::Texture2D(image);
        osg::ref_ptr<osg::Texture2D> second = new osg::Texture2D(image);
        osg::ref_ptr<osg::Sampler> sampler = new osg::Sampler;
        osg::ref_ptr<osg::Sampler> clamped = new osg::Sampler;
        clamped->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);

        std::array<GpuSceneVkFixture::Pending, 3> materials{};
        const std::array<osg::Texture2D*, 3> textures{ first.get(), second.get(), second.get() };
        const std::array<osg::Sampler*, 3> samplers{ sampler.get(), sampler.get(), clamped.get() };
        value.mRing->begin(0);
        for (std::uint32_t index = 0; index < materials.size(); ++index)
        {
            materials[index].mIndex = index;
            materials[index].mTextures[0] = textures[index];
            materials[index].mSamplers[0] = samplers[index];
            device.setMaterial(materials[index]);
        }
        value.mSet->update();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // One upload per image and sampler.
        ASSERT_EQ(device.mSlots.size(), 2u);
        EXPECT_EQ(materials[0].mRecord.mMaps[0], materials[1].mRecord.mMaps[0]);
        EXPECT_NE(materials[0].mRecord.mMaps[0], materials[2].mRecord.mMaps[0]);

        for (GpuSceneVkFixture::Pending& material : materials)
        {
            material.mTextures[0] = nullptr;
            device.setMaterial(material);
        }
        EXPECT_TRUE(device.mSlots.empty());
        EXPECT_TRUE(device.mImageKeys.empty());
    }

    TEST_F(MWRenderGpuSceneVk, limits_initial_texture_uploads)
    {
        Device& value = shared();

        for (const bool supplied : { true, false })
            for (const int budget : { 2, 0 })
            {
                SCOPED_TRACE(supplied);
                SCOPED_TRACE(budget);
                Scene scene(value);
                scene.mScene->setTextureBudget(budget);
                GpuSceneVkFixture::resolveTextures(*scene.mScene, 0);
                GpuSceneVkFixture::update(*scene.mScene, 1);
                osg::ref_ptr<osg::Program> program = makeDepthProgram(scene, false, true);
                ASSERT_NE(program, nullptr);
                osg::ref_ptr<osg::Group> captured = new osg::Group;
                for (unsigned int index = 0; index < 4; ++index)
                {
                    osg::Image::MipmapDataType offsets;
                    unsigned int bytes = 512 * 512 * 4;
                    if (supplied)
                        for (unsigned int width = 256; width != 0; width /= 2)
                        {
                            offsets.push_back(bytes);
                            bytes += width * width * 4;
                        }
                    auto data = std::make_unique<unsigned char[]>(bytes);
                    std::fill_n(data.get(), bytes, 255);
                    osg::ref_ptr<osg::Image> image = new osg::Image;
                    image->setImage(
                        512, 512, 1, GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, data.release(), osg::Image::USE_NEW_DELETE);
                    image->setMipmapLevels(offsets);
                    osg::ref_ptr<osg::Texture2D> texture = makeTexture(image);
                    texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
                    captured->addChild(makeSurface(*program, texture, -50.f + index * 25.f, 1.f,
                        SceneUtil::VertexColorModes::AmbientAndDiffuse, 1.f, 1.f, 0.f, false)
                                           .mRoot);
                }
                scene.mScene->capture(*captured, GpuProducer::Animation);
                osg::Group* root = scene.mScene->getNode();
                root->addChild(captured);
                osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
                view->getFrameStamp()->setFrameNumber(1);
                view->cull();
                scene.mScene->sealFrame(1);
                const RenderedScene rendered = renderScene(value, scene, *view, 1, 1);
                EXPECT_EQ(rendered.mDraws, 1u);
                auto& device = GpuSceneVkFixture::device(*scene.mScene);
                ASSERT_EQ(device.mSlots.size(), 4u);
                const std::uint32_t width = supplied && budget != 0 ? 256 : 512;
                for (const auto& [key, slot] : device.mSlots)
                {
                    EXPECT_EQ(slot.mHandle.mWidth, width);
                    EXPECT_NE(slot.mHandle.mImage, VK_NULL_HANDLE);
                    EXPECT_EQ(slot.mUsers, 1u);
                }
            }
    }

    TEST_F(MWRenderGpuSceneVk, lands_the_moon_mask_after_the_maps)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Texture2D> phase
            = new osg::Texture2D(makePixels(4, 4, GL_RGBA, std::vector<unsigned char>(64, 0x40)));
        osg::ref_ptr<osg::Texture2D> circle
            = new osg::Texture2D(makePixels(4, 4, GL_RGBA, std::vector<unsigned char>(64, 0xc0)));
        // The state MoonUpdater::setDefaults builds.
        osg::ref_ptr<osg::StateSet> moon = new osg::StateSet;
        moon->setTextureAttribute(0, phase);
        moon->setTextureAttribute(1, circle);
        moon->addUniform(new osg::Uniform("diffuseMap", 0));
        moon->addUniform(new osg::Uniform("maskMap", 1));
        osg::ref_ptr<osg::StateSet> cloud = new osg::StateSet;
        cloud->setTextureAttribute(0, phase);
        cloud->setTextureAttribute(1, circle);
        cloud->addUniform(new osg::Uniform("diffuseMap", 0));

        GpuSceneVkFixture::Pending masked = GpuSceneVkFixture::bindlessMaterial(*scene.mScene, *moon, 0);
        GpuSceneVkFixture::Pending plain = GpuSceneVkFixture::bindlessMaterial(*scene.mScene, *cloud, 1);
        EXPECT_EQ(masked.mSources[0], phase.get());
        EXPECT_EQ(masked.mSources[GpuScene::sMaskSlot], circle.get());
        EXPECT_EQ(plain.mSources[GpuScene::sMaskSlot], nullptr);

        value.mRing->begin(0);
        device.setMaterial(masked);
        device.setMaterial(plain);
        value.mSet->update();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        EXPECT_EQ(device.mSlots.size(), 2u);
        EXPECT_NE(masked.mRecord.mMaps[0], 0u);
        EXPECT_NE(masked.mRecord.mMaps[GpuScene::sMaskSlot], 0u);
        EXPECT_NE(masked.mRecord.mMaps[GpuScene::sMaskSlot], masked.mRecord.mMaps[0]);
        EXPECT_EQ(plain.mRecord.mMaps[0], masked.mRecord.mMaps[0]);
        EXPECT_EQ(plain.mRecord.mMaps[GpuScene::sMaskSlot], 0u);
    }

    TEST_F(MWRenderGpuSceneVk, retains_authored_fallback_maps_beside_automatic_maps)
    {
        Device& value = shared();
        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::array<osg::ref_ptr<osg::Texture2D>, 4> textures;
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        const std::array names{ "normalMap", "specularMap", "fallbackNormalMap", "fallbackSpecularMap" };
        const std::array<std::size_t, 4> slots{ 5, 7, GpuScene::sFallbackNormalSlot, GpuScene::sFallbackSpecularSlot };
        for (std::size_t i = 0; i < textures.size(); ++i)
        {
            textures[i] = new osg::Texture2D(makePixels(1, 1, GL_RGBA,
                { static_cast<unsigned char>(32 + 48 * i), 64, 128, 255 }));
            // ShaderVisitor uses available sampler units; these need not match
            // the semantic slots of the native material record.
            const int unit = static_cast<int>(i + 2);
            state->setTextureAttribute(unit, textures[i]);
            state->addUniform(new osg::Uniform(names[i], unit));
        }
        GpuSceneVkFixture::Pending material = GpuSceneVkFixture::bindlessMaterial(*scene.mScene, *state, 0);
        for (std::size_t i = 0; i < textures.size(); ++i)
            EXPECT_EQ(material.mSources[slots[i]], textures[i].get());

        value.mRing->begin(0);
        device.setMaterial(material);
        value.mSet->update();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_EQ(device.mSlots.size(), textures.size());
        for (std::size_t i = 0; i < slots.size(); ++i)
        {
            EXPECT_NE(material.mRecord.mMaps[slots[i]], 0u);
            for (std::size_t j = 0; j < i; ++j)
                EXPECT_NE(material.mRecord.mMaps[slots[i]], material.mRecord.mMaps[slots[j]]);
        }
        EXPECT_EQ(material.mRecord.mMaps[GpuScene::sMaskSlot], 0u);
    }

    TEST_F(MWRenderGpuSceneVk, location_profile_switches_native_normal_maps_without_rebuilding)
    {
        Device& value = shared();
        Scene scene(value, { { "forcePPL", "0" } });
        auto object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["normalMap"] = "1";
        object.mDefines["autoNormalMap"] = "1";
        object.mDefines["fallbackNormalMap"] = "1";
        object.mDefines["fallbackNormalMapUV"] = "0";
        object.mDefines["locationProfileAvailable"] = "1";
        object.mDefines["disableNormals"] = "1";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 1.f);
        osg::ref_ptr<osg::Vec4Array> tangents = new osg::Vec4Array(4);
        std::fill(tangents->begin(), tangents->end(), osg::Vec4f(1.f, 0.f, 0.f, 1.f));
        surface.mGeometry->setTexCoordArray(7, tangents, osg::Array::BIND_PER_VERTEX);
        osg::StateSet* state = surface.mGeometry->getOrCreateStateSet();
        state->setTextureAttribute(0, makeTexture(makePixels(1, 1, GL_RGBA, { 128, 128, 255, 255 })));
        state->setTextureAttribute(1, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 128, 128, 255 })));
        state->addUniform(new osg::Uniform("normalMap", 0));
        state->addUniform(new osg::Uniform("fallbackNormalMap", 1));
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto light = [&](unsigned int frame, std::uint32_t flags) {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const auto rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight,
                false, false, false, nullptr, [&](Clockwork::DrawPass& pass) {
                    pass.mScene.mLocationProfileFlags = flags;
                    pass.mScene.mSunPosition = { 0.f, 0.f, 1.f, 0.f };
                    pass.mScene.mSunAmbient = { 0.f, 0.f, 0.f, 1.f };
                    pass.mScene.mSunDiffuse = { 0.6f, 0.6f, 0.6f, 1.f };
                    pass.mScene.mSunSpecular = { 0.f, 0.f, 0.f, 1.f };
                    pass.mScene.mFogStart = 1000.f;
                    pass.mScene.mFogEnd = 2000.f;
                });
            EXPECT_GT(rendered.mDraws, 0u);
            expectWorldAlpha(rendered, 0.f, 0.f, 1.f);
            return std::to_integer<int>(rendered.mPixels[(16 * sTransparencyWidth + 56) * 4]);
        };

        // Automatic map faces the sun; its authored fallback faces sideways.
        // Only the frame flags change, as when walking into/out of a location.
        const int ordinary = light(0, 1u << 5);
        const int profiledFallback = light(1, (1u << 5) | 1u);
        const int profiledAutomatic = light(2, (1u << 5) | (1u << 3) | 1u);
        const int ordinaryFallback = light(3, 0u);
        EXPECT_GT(ordinary, profiledFallback + 80);
        EXPECT_NEAR(profiledAutomatic, ordinary, 2);
        EXPECT_NEAR(ordinaryFallback, profiledFallback, 2);
        EXPECT_EQ(scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities), program);
    }

    /// The cold program with a diffuse map.
    osg::ref_ptr<osg::Program> makeDiffuseProgram(Scene& scene)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    TEST_F(MWRenderGpuSceneVk, refreshes_transparency_records)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeDiffuseProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        TransparencySurface first
            = makeSurface(*program, texture, -30.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 0.9f, 0.5f, 0.3f);
        TransparencySurface second
            = makeSurface(*program, texture, 5.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 0.9f, 0.5f, 0.3f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(first.mRoot);
        captured->addChild(second.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        const std::vector<GpuSceneVkFixture::Dynamic> equal = GpuSceneVkFixture::dynamics(*scene.mScene, 1);
        ASSERT_EQ(equal.size(), 2u);
        EXPECT_NE(equal[0].mMaterial, equal[1].mMaterial);
        EXPECT_EQ(equal[0].mBucket, equal[1].mBucket);
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), 1u);
        const GpuSceneVkFixture::Pending firstBefore = GpuSceneVkFixture::material(*scene.mScene, equal[0].mMaterial);
        const GpuSceneVkFixture::Pending secondBefore = GpuSceneVkFixture::material(*scene.mScene, equal[1].mMaterial);
        EXPECT_FLOAT_EQ(firstBefore.mRecord.mAlpha, 0.9f);
        EXPECT_FLOAT_EQ(firstBefore.mRecord.mActorFade, 0.5f);
        EXPECT_FLOAT_EQ(secondBefore.mRecord.mAlpha, 0.9f);
        EXPECT_FLOAT_EQ(secondBefore.mRecord.mActorFade, 0.5f);
        const std::size_t pending = GpuSceneVkFixture::pendingCount(*scene.mScene);

        second.mUpdater->setValues(0.5f, 0.25f);
        cullFrame(*root, *view, 2);
        cullFrame(*root, *view, 3);
        const std::vector<GpuSceneVkFixture::Dynamic> changed = GpuSceneVkFixture::dynamics(*scene.mScene, 3);
        ASSERT_EQ(changed.size(), 2u);
        EXPECT_EQ(changed[0].mMaterial, equal[0].mMaterial);
        EXPECT_EQ(changed[1].mMaterial, equal[1].mMaterial);
        EXPECT_EQ(changed[0].mBucket, changed[1].mBucket);
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), 1u);
        const GpuSceneVkFixture::Pending firstAfter = GpuSceneVkFixture::material(*scene.mScene, equal[0].mMaterial);
        const GpuSceneVkFixture::Pending secondAfter = GpuSceneVkFixture::material(*scene.mScene, equal[1].mMaterial);
        EXPECT_FLOAT_EQ(firstAfter.mRecord.mAlpha, 0.9f);
        EXPECT_FLOAT_EQ(firstAfter.mRecord.mActorFade, 0.5f);
        EXPECT_FLOAT_EQ(secondAfter.mRecord.mAlpha, 0.5f);
        EXPECT_FLOAT_EQ(secondAfter.mRecord.mActorFade, 0.25f);
        EXPECT_EQ(std::memcmp(&firstBefore.mRecord, &firstAfter.mRecord, sizeof(firstAfter.mRecord)), 0);
        EXPECT_NE(std::memcmp(&secondBefore.mRecord, &secondAfter.mRecord, sizeof(secondAfter.mRecord)), 0);

        const std::vector<GpuSceneVkFixture::Pending> updates = GpuSceneVkFixture::pending(*scene.mScene, pending);
        EXPECT_EQ(std::count_if(updates.begin(), updates.end(),
                      [&](const auto& material) { return material.mIndex == equal[0].mMaterial; }),
            0);
        EXPECT_EQ(std::count_if(updates.begin(), updates.end(),
                      [&](const auto& material) { return material.mIndex == equal[1].mMaterial; }),
            1);
    }

    TEST_F(MWRenderGpuSceneVk, batches_material_frames)
    {
        Device& value = shared();

        Scene scene(value);
        ASSERT_EQ(scene.mScene->getPendingWork(), 0u);
        const GpuSceneVkFixture::Bytes baseline = GpuSceneVkFixture::viewBytes(*scene.mScene);
        ASSERT_EQ(baseline.mMaterial, 0u);

        std::array<osg::ref_ptr<osg::Texture2D>, 4> textures{
            new osg::Texture2D(makeImage()),
            new osg::Texture2D(makeImage()),
            new osg::Texture2D(makeImage()),
            new osg::Texture2D(makeImage()),
        };
        std::array<osg::ref_ptr<osg::Sampler>, 4> samplers{
            new osg::Sampler,
            new osg::Sampler,
            new osg::Sampler,
            new osg::Sampler,
        };
        const auto makeMaterial = [](GpuScene::Id index, float alpha, osg::Texture2D& texture, osg::Sampler& sampler) {
            GpuSceneVkFixture::Pending result{};
            result.mIndex = index;
            result.mRecord.mAlpha = alpha;
            result.mSources[0] = &texture;
            result.mTextures[0] = &texture;
            result.mSamplers[0] = &sampler;
            result.mProxies.fill(GpuScene::sInvalid);
            return result;
        };
        const auto expectMaterial
            = [](const GpuSceneVkFixture::Pending& actual, const GpuSceneVkFixture::Pending& expected) {
                  EXPECT_EQ(actual.mIndex, expected.mIndex);
                  EXPECT_EQ(std::memcmp(&actual.mRecord, &expected.mRecord, sizeof(actual.mRecord)), 0);
                  EXPECT_EQ(actual.mComposite, expected.mComposite);
                  for (std::size_t i = 0; i < GpuScene::sSlotCount; ++i)
                  {
                      EXPECT_EQ(actual.mSources[i], expected.mSources[i]);
                      EXPECT_EQ(actual.mTextures[i], expected.mTextures[i]);
                      EXPECT_EQ(actual.mSamplers[i], expected.mSamplers[i]);
                      EXPECT_EQ(actual.mProxies[i], expected.mProxies[i]);
                  }
              };

        const GpuSceneVkFixture::Pending old = makeMaterial(7, 0.1f, *textures[0], *samplers[0]);
        const GpuSceneVkFixture::Pending replacement = makeMaterial(7, 0.2f, *textures[1], *samplers[1]);
        const GpuSceneVkFixture::Pending future = makeMaterial(7, 0.3f, *textures[2], *samplers[2]);
        GpuSceneVkFixture::Retire ticket{};
        ticket.mMaterial = makeMaterial(11, 0.4f, *textures[3], *samplers[3]);
        ticket.mFinal = true;
        ticket.mProxy = GpuScene::sInvalid;

        GpuSceneVkFixture::queueMaterial(*scene.mScene, old);
        const std::size_t firstPayload = GpuSceneVkFixture::pendingMaterialBytes(*scene.mScene);
        scene.mScene->sealFrame(2);
        EXPECT_EQ(scene.mScene->getPendingWork(), 1u);
        const GpuSceneVkFixture::Bytes firstHeld = GpuSceneVkFixture::viewBytes(*scene.mScene);
        EXPECT_EQ(firstHeld.mMaterial, sizeof(GpuSceneVkFixture::FrameUpdates) + firstPayload);
        EXPECT_GT(firstHeld.mMaterial, 0u);
        EXPECT_EQ(firstHeld.mSealed, baseline.mSealed + firstHeld.mMaterial);
        EXPECT_EQ(firstHeld.mTotal, baseline.mTotal + firstHeld.mMaterial);

        GpuSceneVkFixture::queueMaterial(*scene.mScene, replacement);
        GpuSceneVkFixture::queueRetire(*scene.mScene, ticket);
        const std::size_t secondPayload = GpuSceneVkFixture::pendingMaterialBytes(*scene.mScene);
        scene.mScene->sealFrame(4);
        GpuSceneVkFixture::queueMaterial(*scene.mScene, future);
        EXPECT_EQ(scene.mScene->getPendingWork(), 4u);
        const GpuSceneVkFixture::Bytes allHeld = GpuSceneVkFixture::viewBytes(*scene.mScene);
        EXPECT_EQ(allHeld.mMaterial, 2 * sizeof(GpuSceneVkFixture::FrameUpdates) + firstPayload + secondPayload);
        EXPECT_GT(allHeld.mMaterial, firstHeld.mMaterial);
        EXPECT_EQ(allHeld.mSealed, baseline.mSealed + allHeld.mMaterial);
        EXPECT_EQ(allHeld.mTotal, baseline.mTotal + allHeld.mMaterial);

        const GpuSceneVkFixture::Work early = GpuSceneVkFixture::takeWork(*scene.mScene, 1);
        EXPECT_TRUE(early.mMaterials.empty());
        EXPECT_TRUE(early.mRetired.empty());
        EXPECT_EQ(scene.mScene->getPendingWork(), 4u);
        EXPECT_EQ(GpuSceneVkFixture::viewBytes(*scene.mScene).mMaterial, allHeld.mMaterial);

        const GpuSceneVkFixture::Work later = GpuSceneVkFixture::takeWork(*scene.mScene, 4);
        ASSERT_EQ(later.mMaterials.size(), 2u);
        ASSERT_EQ(later.mRetired.size(), 1u);
        expectMaterial(later.mMaterials[0], old);
        expectMaterial(later.mMaterials[1], replacement);
        expectMaterial(later.mRetired[0].mMaterial, ticket.mMaterial);
        EXPECT_EQ(later.mRetired[0].mFinal, ticket.mFinal);
        EXPECT_EQ(later.mRetired[0].mBytes, ticket.mBytes);
        EXPECT_EQ(later.mRetired[0].mProxy, ticket.mProxy);
        EXPECT_EQ(scene.mScene->getPendingWork(), 1u);
        const GpuSceneVkFixture::Bytes unsealed = GpuSceneVkFixture::viewBytes(*scene.mScene);
        EXPECT_EQ(unsealed.mMaterial, 0u);
        EXPECT_EQ(unsealed.mSealed, baseline.mSealed);
        EXPECT_EQ(unsealed.mTotal, baseline.mTotal);

        const GpuSceneVkFixture::Work untouched = GpuSceneVkFixture::takeWork(*scene.mScene, 5);
        EXPECT_TRUE(untouched.mMaterials.empty());
        EXPECT_TRUE(untouched.mRetired.empty());
        EXPECT_EQ(scene.mScene->getPendingWork(), 1u);

        const std::size_t finalPayload = GpuSceneVkFixture::pendingMaterialBytes(*scene.mScene);
        scene.mScene->sealFrame(6);
        const GpuSceneVkFixture::Bytes finalHeld = GpuSceneVkFixture::viewBytes(*scene.mScene);
        EXPECT_EQ(finalHeld.mMaterial, sizeof(GpuSceneVkFixture::FrameUpdates) + finalPayload);
        EXPECT_GT(finalHeld.mMaterial, 0u);
        const GpuSceneVkFixture::Work final = GpuSceneVkFixture::takeWork(*scene.mScene, 6);
        ASSERT_EQ(final.mMaterials.size(), 1u);
        EXPECT_TRUE(final.mRetired.empty());
        expectMaterial(final.mMaterials[0], future);
        EXPECT_EQ(scene.mScene->getPendingWork(), 0u);
        const GpuSceneVkFixture::Bytes drained = GpuSceneVkFixture::viewBytes(*scene.mScene);
        EXPECT_EQ(drained.mMaterial, 0u);
        EXPECT_EQ(drained.mSealed, baseline.mSealed);
        EXPECT_EQ(drained.mTotal, baseline.mTotal);
    }

    /// Surfaces captured beside a control chunk on top.
    struct ObjectScene
    {
        SurfaceChunk mChunk;
        osg::Group* mRoot = nullptr;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    /// @param control Moves to the top strip at full alpha.
    ObjectScene captureObjects(
        Scene& scene, std::span<const TransparencySurface> surfaces, TransparencySurface& control)
    {
        auto& controlVertices = *static_cast<osg::Vec3Array*>(control.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : controlVertices)
            vertex.y() = vertex.y() < 0.f ? 82.f : 98.f;
        controlVertices.dirty();
        control.mGeometry->dirtyBound();
        setTransparency(*control.mGeometry->getOrCreateStateSet(), 1.f, 1.f, osg::StateAttribute::ON);

        ObjectScene result;
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (const TransparencySurface& surface : surfaces)
            captured->addChild(surface.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        result.mRoot = scene.mScene->getNode();
        result.mRoot->addChild(captured);
        result.mChunk = makeSurfaceChunk(scene, control);
        if (result.mChunk.mNode != nullptr)
            result.mRoot->addChild(result.mChunk.mNode);
        result.mView = makeCullView(*result.mRoot);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, renders_object_transparency)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeDiffuseProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));

        std::array<TransparencySurface, 7> surfaces{
            makeSurface(
                *program, texture, -96.f, 0.25f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.9f, 0.5f, 0.3f),
            makeSurface(
                *program, texture, -68.f, 0.25f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.9f, 0.5f, 0.3f),
            makeSurface(*program, texture, -40.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.3f, false),
            makeSurface(*program, texture, -12.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 0.8f, 0.25f, 0.3f),
            makeSurface(*program, texture, 16.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 0.8f, 0.25f, 0.3f),
            makeSurface(*program, texture, 44.f, 0.25f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.3f),
            makeSurface(*program, texture, 72.f, 0.9f, SceneUtil::VertexColorModes::None, 0.5f, 0.25f, 0.3f),
        };
        TransparencySurface control
            = makeSurface(*program, texture, -96.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.3f, false);
        setTransparency(*surfaces[3].mRoot->getOrCreateStateSet(), 0.8f, 0.5f,
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        setTransparency(*surfaces[4].mRoot->getOrCreateStateSet(), 0.4f, 0.5f,
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        setTransparency(*surfaces[4].mGeometry->getOrCreateStateSet(), 0.6f, 0.7f,
            osg::StateAttribute::ON | osg::StateAttribute::PROTECTED);

        const ObjectScene objects = captureObjects(scene, surfaces, control);
        ASSERT_EQ(objects.mChunk.mInstances, 1u);
        ASSERT_NE(objects.mChunk.mNode, nullptr);
        osg::Group* root = objects.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = objects.mView;
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        surfaces[1].mUpdater->setValues(0.5f, 0.25f);
        cullFrame(*root, *view, 2);
        cullFrame(*root, *view, 3);
        scene.mScene->sealFrame(3);
        const RenderedScene rendered = renderScene(value, scene, *view, 3, 1);

        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 9, 1, 0.8f);
        expectAlpha(rendered, 9, 16, 0.36f);
        expectAlpha(rendered, 25, 16, 0.73f);
        expectAlpha(rendered, 40, 16, 0.8f);
        expectAlpha(rendered, 56, 16, 0.32f);
        expectAlpha(rendered, 72, 16, 0.336f);
        expectAlpha(rendered, 87, 16, 0.73f);
        expectAlpha(rendered, 103, 16, 0.73f);
        EXPECT_EQ(rendered.mDraws, 2u);
    }

    TEST_F(MWRenderGpuSceneVk, retains_queued_material_values)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeDiffuseProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));

        std::array<TransparencySurface, 2> surfaces{
            makeSurface(
                *program, texture, -96.f, 0.25f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.9f, 0.5f, 0.3f),
            makeSurface(
                *program, texture, -68.f, 0.25f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.9f, 0.5f, 0.3f),
        };
        TransparencySurface control
            = makeSurface(*program, texture, -96.f, 0.25f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.3f, false);

        const ObjectScene objects = captureObjects(scene, surfaces, control);
        ASSERT_EQ(objects.mChunk.mInstances, 1u);
        ASSERT_NE(objects.mChunk.mNode, nullptr);
        osg::Group* root = objects.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = objects.mView;

        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        expectMaterialFrame(value, scene, *view, 0, 0, 0.36f, 0.36f);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        expectMaterialFrame(value, scene, *view, 1, 1, 0.36f, 0.36f);
        const std::size_t buckets = GpuSceneVkFixture::bucketCount(*scene.mScene);
        ASSERT_GT(buckets, 0u);

        cullFrame(*root, *view, 2);
        scene.mScene->sealFrame(2);
        cullFrame(*root, *view, 3);
        scene.mScene->sealFrame(3);
        surfaces[1].mUpdater->setValues(0.5f, 0.25f);
        cullFrame(*root, *view, 4);
        scene.mScene->sealFrame(4);

        const std::vector<GpuSceneVkFixture::Dynamic> frame2 = GpuSceneVkFixture::dynamics(*scene.mScene, 2);
        const std::vector<GpuSceneVkFixture::Dynamic> frame3 = GpuSceneVkFixture::dynamics(*scene.mScene, 3);
        const std::vector<GpuSceneVkFixture::Dynamic> frame4 = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(frame2.size(), 2u);
        ASSERT_EQ(frame3.size(), frame2.size());
        ASSERT_EQ(frame4.size(), frame2.size());
        EXPECT_NE(frame2[0].mMesh, GpuScene::sInvalid);
        EXPECT_NE(frame2[1].mMesh, GpuScene::sInvalid);
        EXPECT_NE(frame2[0].mMaterial, frame2[1].mMaterial);
        EXPECT_NE(frame3[0].mMaterial, frame3[1].mMaterial);
        for (std::size_t i = 0; i < frame2.size(); ++i)
        {
            EXPECT_EQ(frame2[i].mMesh, frame3[i].mMesh);
            EXPECT_EQ(frame2[i].mMesh, frame4[i].mMesh);
            EXPECT_EQ(frame2[i].mGeneration, frame3[i].mGeneration);
            EXPECT_EQ(frame2[i].mGeneration, frame4[i].mGeneration);
            EXPECT_EQ(frame2[i].mBucket, frame3[i].mBucket);
            EXPECT_EQ(frame2[i].mBucket, frame4[i].mBucket);
            ASSERT_EQ(frame2[i].mMaterial, frame4[i].mMaterial);
        }
        EXPECT_EQ(frame2[0].mBucket, frame2[1].mBucket);
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), buckets);

        expectMaterialFrame(value, scene, *view, 2, 0, 0.36f, 0.36f);
        expectMaterialFrame(value, scene, *view, 3, 1, 0.36f, 0.36f);
        expectMaterialFrame(value, scene, *view, 4, 0, 0.36f, 0.73f);
    }

    TEST_F(MWRenderGpuSceneVk, recycles_material_ids_after_the_final_fence)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto frameAt = [&](unsigned int frame) {
            scene.mScene->sealFrame(frame);
            GpuSceneVkFixture::update(*scene.mScene, frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };

        std::set<GpuScene::Id> taken;
        int reused = 0;
        GpuTemplate firstTemplate;
        unsigned int frame = 0;
        for (int cycle = 0; cycle < 12; ++cycle)
        {
            // Fresh state each time, as a rebuilt chunk brings.
            TransparencySurface surface = makeColdSurface(*program, -72.f, 0.25f);
            scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
            if (cycle == 0)
            {
                const std::unique_ptr<const GpuTemplate> extracted = scene.mScene->extract(*surface.mRoot, ~0u, false);
                ASSERT_NE(extracted, nullptr);
                ASSERT_EQ(extracted->mGeometries.size(), 1u);
                firstTemplate.mGeometries.emplace_back();
                firstTemplate.mGeometries.back().mSurface = extracted->mGeometries[0].mSurface;
            }
            root->addChild(surface.mRoot);
            cullFrame(*root, *view, frame);
            const std::vector<GpuSceneVkFixture::Dynamic> dynamic = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            ASSERT_EQ(dynamic.size(), 1u);
            taken.insert(dynamic[0].mMaterial);
            ASSERT_EQ(firstTemplate.mGeometries.size(), 1u);
            // Reusing the first id must not revive its template.
            if (cycle != 0 && dynamic[0].mMaterial == firstTemplate.mGeometries[0].mSurface.mMaterial)
            {
                ++reused;
                EXPECT_FALSE(scene.mScene->isTemplateLive(firstTemplate));
            }
            frameAt(frame++);
            ASSERT_TRUE(root->removeChild(surface.mRoot));
            surface.mRoot = nullptr;
            surface.mGeometry = nullptr;
            surface.mUpdater = nullptr;
            // Unseen, it queues, publishes and passes its fence.
            for (int idle = 0; idle < 8; ++idle)
            {
                cullFrame(*root, *view, frame);
                frameAt(frame++);
            }
        }

        EXPECT_LE(taken.size(), 2u);
        EXPECT_LE(GpuSceneVkFixture::materialSlots(*scene.mScene), 2u);
        EXPECT_GT(reused, 0);
    }

    /// A per-instance uniform the material strip keeps.
    class LiveOpacity final : public SceneUtil::StateSetUpdater
    {
    public:
        LiveOpacity() = default;

        LiveOpacity(const LiveOpacity& copy, const osg::CopyOp& copyop)
            : SceneUtil::StateSetUpdater(copy, copyop)
        {
        }

        META_Object(MWRenderGpuSceneVkTest, LiveOpacity)

    protected:
        void setDefaults(osg::StateSet* state) override { state->addUniform(new osg::Uniform("opacity", 1.f)); }

        void apply(osg::StateSet* state, osg::NodeVisitor*) override { state->getUniform("opacity")->set(1.f); }
    };

    TEST_F(MWRenderGpuSceneVk, releases_buckets_of_unloaded_cells)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const osg::ref_ptr<LiveOpacity> updater = new LiveOpacity;
        unsigned int frame = 0;
        const auto frameAt = [&] {
            cullFrame(*root, *view, frame);
            const std::size_t drawn = GpuSceneVkFixture::dynamics(*scene.mScene, frame).size();
            scene.mScene->sealFrame(frame);
            GpuSceneVkFixture::update(*scene.mScene, frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ++frame;
            return drawn;
        };

        std::size_t buckets = 0;
        std::size_t batches = 0;
        std::vector<std::vector<GpuScene::Id>> lists;
        for (int cycle = 0; cycle < 10; ++cycle)
        {
            SCOPED_TRACE(cycle);
            // Each load clones the updater and its uniforms.
            TransparencySurface blend = makeColdSurface(*program, -72.f, 0.5f);
            osg::StateSet* state = blend.mGeometry->getOrCreateStateSet();
            state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
            state->setAttributeAndModes(new osg::Depth(osg::Depth::GEQUAL, 0.0, 1.0, false));
            state->setRenderBinDetails(10, "DepthSortedBin");
            blend.mRoot->getChild(0)->setUpdateCallback(osg::clone(updater.get(), osg::CopyOp::DEEP_COPY_ALL));
            scene.mScene->capture(*blend.mRoot, GpuProducer::Animation);
            root->addChild(blend.mRoot);

            // A paged static whose state differs per load.
            TransparencySurface still = makeColdSurface(*program, 56.f, 1.f);
            still.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                new osg::PolygonOffset(1.f, static_cast<float>(cycle + 1)));
            std::unique_ptr<const GpuTemplate> stillTemplate = scene.mScene->extract(*still.mRoot, ~0u, false);
            ASSERT_NE(stillTemplate, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(
                *stillTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            ASSERT_EQ(instances.size(), 1u);
            osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
                std::move(instances), still.mGeometry->getBound(), false, GpuProducer::Animation);
            ASSERT_NE(chunk, nullptr);
            root->addChild(chunk);

            for (int drawn = 0; drawn < 3; ++drawn)
                ASSERT_EQ(frameAt(), 1u);

            ASSERT_TRUE(root->removeChild(blend.mRoot));
            ASSERT_TRUE(root->removeChild(chunk));
            blend = {};
            still = {};
            stillTemplate.reset();
            chunk = nullptr;
            // Past the chunk, material and bucket grace windows.
            for (int idle = 0; idle < 12; ++idle)
                frameAt();
            if (cycle == 0)
            {
                buckets = GpuSceneVkFixture::bucketCount(*scene.mScene);
                batches = GpuSceneVkFixture::batchCount(*scene.mScene);
                lists = GpuSceneVkFixture::dispatcherBuckets(*scene.mScene);
                ASSERT_GT(batches, 0u);
            }
        }

        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), buckets);
        EXPECT_EQ(GpuSceneVkFixture::batchCount(*scene.mScene), batches);
        EXPECT_EQ(GpuSceneVkFixture::dispatcherBuckets(*scene.mScene), lists);
        // The draw walks only the buckets something holds.
        std::size_t listed = 0;
        for (const std::vector<GpuScene::Id>& list : lists)
            listed += list.size();
        EXPECT_EQ(listed + GpuSceneVkFixture::freeBuckets(*scene.mScene), buckets);
    }

    TEST_F(MWRenderGpuSceneVk, releases_batches_of_unloaded_cells)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        unsigned int frame = 0;
        const auto frameAt = [&] {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            GpuSceneVkFixture::update(*scene.mScene, frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ++frame;
        };
        const auto makeChunk = [&](const std::vector<TransparencySurface>& surfaces) {
            std::vector<std::unique_ptr<const GpuTemplate>> templates;
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            for (const TransparencySurface& surface : surfaces)
            {
                templates.push_back(scene.mScene->extract(*surface.mRoot, ~0u, false));
                if (templates.back() == nullptr)
                    return osg::ref_ptr<osg::Node>();
                scene.mScene->appendInstances(
                    *templates.back(), osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            }
            return scene.mScene->createChunk(
                std::move(instances), surfaces.front().mGeometry->getBound(), false, GpuProducer::Animation);
        };

        // Buckets that stay loaded, one per cell.
        constexpr std::size_t cycles = 10;
        std::vector<TransparencySurface> kept;
        for (std::size_t cycle = 0; cycle < cycles; ++cycle)
        {
            kept.push_back(makeColdSurface(*program, 56.f, 1.f));
            kept.back().mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                new osg::PolygonOffset(1.f, static_cast<float>(cycle + 1)));
        }
        osg::ref_ptr<osg::Node> keptChunk = makeChunk(kept);
        ASSERT_NE(keptChunk, nullptr);
        root->addChild(keptChunk);

        std::size_t batches = 0;
        std::uint32_t stride = 0;
        for (std::size_t cycle = 0; cycle < cycles; ++cycle)
        {
            SCOPED_TRACE(cycle);
            // A recycled mesh id in another loaded bucket.
            TransparencySurface still = makeColdSurface(*program, 56.f, 1.f);
            still.mGeometry->setStateSet(kept[cycle].mGeometry->getStateSet());
            osg::ref_ptr<osg::Node> chunk = makeChunk({ still });
            ASSERT_NE(chunk, nullptr);
            root->addChild(chunk);
            for (int drawn = 0; drawn < 3; ++drawn)
                frameAt();
            ASSERT_TRUE(root->removeChild(chunk));
            chunk = nullptr;
            // Past the chunk and batch grace windows.
            for (int idle = 0; idle < 12; ++idle)
                frameAt();
            if (cycle == 0)
            {
                batches = GpuSceneVkFixture::batchCount(*scene.mScene);
                stride = GpuSceneVkFixture::device(*scene.mScene).mBatchCount;
                ASSERT_GT(batches, cycles);
            }
        }

        EXPECT_EQ(GpuSceneVkFixture::batchCount(*scene.mScene), batches);
        // The counts layout spans every batch slot.
        EXPECT_EQ(GpuSceneVkFixture::device(*scene.mScene).mBatchCount, stride);
        EXPECT_EQ(GpuSceneVkFixture::liveBatches(*scene.mScene), cycles);
        EXPECT_EQ(GpuSceneVkFixture::listedBatches(*scene.mScene), cycles);
    }

    TEST_F(MWRenderGpuSceneVk, renders_shadow_transparency)
    {
        Device& value = shared();

        Scene scene(value);
        const auto found
            = std::find_if(TestingOpenMW::shaderTemplates().begin(), TestingOpenMW::shaderTemplates().end(),
                [](const TestingOpenMW::ShaderTemplate& entry) { return entry.mVertex == "shadowcasting.vert"; });
        ASSERT_NE(found, TestingOpenMW::shaderTemplates().end());
        TestingOpenMW::ShaderTemplate shadow = *found;
        shadow.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("shadowcasting", shadow.mDefines, nullptr, {}, shadow.mCapabilities);
        ASSERT_NE(program, nullptr);
        std::array<TransparencySurface, 3> surfaces{
            makeSurface(
                *program, nullptr, -80.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.5f, 0.25f, 0.3f),
            makeSurface(*program, nullptr, -12.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 0.5f, 1.f, 0.f),
            makeSurface(*program, nullptr, 56.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 1.f, 0.75f, 0.f),
        };
        TransparencySurface control = makeSurface(
            *program, nullptr, -80.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 1.f, 1.f, 0.f, false);
        osg::StateSet* controlState = control.mGeometry->getOrCreateStateSet();
        controlState->addUniform(new osg::Uniform("useDiffuseMapForShadowAlpha", false));
        controlState->addUniform(new osg::Uniform("alphaTestShadows", true));
        for (std::size_t i = 0; i < surfaces.size(); ++i)
        {
            osg::StateSet* state = surfaces[i].mGeometry->getOrCreateStateSet();
            state->addUniform(new osg::Uniform("useDiffuseMapForShadowAlpha", false));
            state->addUniform(new osg::Uniform("alphaTestShadows", i != 0));
        }
        const ObjectScene objects = captureObjects(scene, surfaces, control);
        ASSERT_EQ(objects.mChunk.mInstances, 1u);
        ASSERT_NE(objects.mChunk.mNode, nullptr);
        osg::Group* root = objects.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = objects.mView;
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        std::vector<std::byte> depthPixels;
        const RenderedScene rendered = renderScene(value, scene, *view, 1, 0, true, false, false, &depthPixels);

        ASSERT_EQ(depthPixels.size(), sTransparencyWidth * sTransparencyHeight * sizeof(float));
        const auto depth = [&](std::size_t column, std::size_t row) {
            float result = 0.f;
            std::memcpy(
                &result, depthPixels.data() + (row * sTransparencyWidth + column) * sizeof(float), sizeof(result));
            return result;
        };
        EXPECT_GT(depth(18, 1), 0.f);
        EXPECT_EQ(depth(18, 16), 0.f);
        EXPECT_EQ(depth(56, 16), 0.f);
        EXPECT_GT(depth(94, 16), 0.f);
        EXPECT_EQ(rendered.mDraws, 4u);
    }

    TEST_F(MWRenderGpuSceneVk, reuses_prepared_terrain_composites)
    {
        Device& value = shared();

        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& table = *device.mGraphics;
        const Clockwork::CompileProgress before = table.progress();
        scene.mScene->prepareComposites();
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        const Clockwork::CompileProgress prepared = table.progress();
        EXPECT_EQ(prepared.mQueued - before.mQueued, 3u);
        EXPECT_EQ(prepared.mBuilt - before.mBuilt, 3u);
        const std::size_t blocks = table.blocks();
        const auto programs = device.mCompositePrograms;
        ASSERT_NE(programs[0], nullptr);
        ASSERT_NE(programs[1], nullptr);
        EXPECT_TRUE(device.mSlots.empty());

        const VFS::Manager vfs;
        const ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(&vfs, 1.0, &encoder.getStatelessEncoder());
        Resource::SceneManager& manager = *resources.getSceneManager();
        manager.setShaderPath(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders");
        auto defines = scene.mShaders.getGlobalDefines();
        manager.getShaderManager().setGlobalDefines(defines);
        osg::ref_ptr<osg::Texture2D> base = makeTexture(makePixels(1, 1, GL_RGB, { 120, 60, 20 }));
        osg::ref_ptr<osg::Texture2D> overlay = makeTexture(makePixels(1, 1, GL_RGB, { 20, 100, 220 }));
        osg::ref_ptr<osg::Texture2D> baseWeight = makeTexture(makePixels(1, 1, GL_ALPHA, { 128 }));
        osg::ref_ptr<osg::Texture2D> overlayWeight = makeTexture(makePixels(1, 1, GL_ALPHA, { 64 }));
        for (const bool blended : { false, true })
        {
            SCOPED_TRACE(blended);
            std::vector<Terrain::TextureLayer> layers{ { base, nullptr, false, false } };
            std::vector<osg::ref_ptr<osg::Texture2D>> weights;
            if (blended)
            {
                layers.push_back({ overlay, nullptr, false, false });
                weights = { baseWeight, overlayWeight };
            }
            // The production factory supplies every warmed terrain state.
            const auto passes = Terrain::createPasses(&manager, layers, weights, 1, 2.f, true);
            ASSERT_EQ(passes.size(), blended ? 2u : 1u);
            auto composite = std::make_shared<Terrain::CompositeMap>();
            composite->mTexture = new osg::Texture2D;
            composite->mTexture->setTextureWidth(4);
            composite->mTexture->setTextureHeight(4);
            composite->mTexture->setInternalFormat(GL_RGB);
            composite->mTexture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
            for (const auto& state : passes)
            {
                osg::ref_ptr<osg::Geometry> geometry
                    = osg::createTexturedQuadGeometry(osg::Vec3(-1, -1, 0), osg::Vec3(2, 0, 0), osg::Vec3(0, 2, 0));
                geometry->setStateSet(state);
                composite->mDrawables.push_back(geometry);
            }
            osg::ref_ptr<osg::StateSet> surface = new osg::StateSet;
            surface->setTextureAttribute(0, composite->mTexture);
            auto materials = GpuSceneVkFixture::materials(*scene.mScene, composite, *surface);
            auto material = std::move(materials[1]);
            value.mRing->begin(0);
            device.setMaterial(material);
            device.renderComposites(*scene.mScene);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            EXPECT_EQ(device.mCompositeSkipped, 0u);
            ASSERT_EQ(device.mSlots.size(), 1u);
            const Vulkan::ImageHandle output = device.mSlots.begin()->second.mHandle;
            const auto pixels = readLevel(value, 1, output, 0, 4 * 4 * 4);
            ASSERT_EQ(pixels.size(), 4u * 4 * 4);
            const std::array<int, 3> expected
                = blended ? std::array<int, 3>{ 65, 55, 65 } : std::array<int, 3>{ 120, 60, 20 };
            for (std::size_t pixel = 0; pixel < pixels.size(); pixel += 4)
            {
                for (std::size_t channel = 0; channel < expected.size(); ++channel)
                    EXPECT_NEAR(std::to_integer<int>(pixels[pixel + channel]), expected[channel], 1);
                EXPECT_EQ(pixels[pixel + 3], std::byte{ 255 });
            }
            EXPECT_EQ(table.blocks(), blocks);
            EXPECT_EQ(table.progress().mQueued, prepared.mQueued);
            EXPECT_EQ(table.progress().mBuilt, prepared.mBuilt);
            EXPECT_EQ(device.mCompositePrograms, programs);
            value.mRing->begin(2);
            GpuSceneVkFixture::Retire retired;
            retired.mMaterial = std::move(material);
            retired.mFinal = true;
            device.retireMaterial(std::move(retired));
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            device.pollRetired(*scene.mScene);
            EXPECT_TRUE(device.mSlots.empty());
        }
    }

    TEST_F(MWRenderGpuSceneVk, renders_composite_maps)
    {
        Device& value = shared();

        for (const Shader::SpirvTarget target :
            { Shader::SpirvTarget::Vulkan14, Shader::SpirvTarget::Vulkan13, Shader::SpirvTarget::Vulkan12 })
        {
            if (target < deviceTarget(value))
                continue;
            SCOPED_TRACE(target == Shader::SpirvTarget::Vulkan14 ? "Vulkan 1.4"
                    : target == Shader::SpirvTarget::Vulkan13    ? "Vulkan 1.3"
                                                                 : "Vulkan 1.2");
            Scene scene(value, target);
            GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            const std::vector<unsigned char> basePixels{
                10,
                20,
                30,
                50,
                60,
                70,
                90,
                100,
                110,
                130,
                140,
                150,
            };
            const std::vector<unsigned char> blendPixels{ 0, 64, 128, 255 };
            osg::ref_ptr<osg::Texture2D> base = makeTexture(makePixels(2, 2, GL_RGB, basePixels));
            osg::ref_ptr<osg::Texture2D> overlay = makeTexture(makePixels(1, 1, GL_RGB, { 20, 40, 60 }));
            osg::ref_ptr<osg::Texture2D> blend = makeTexture(makePixels(2, 2, GL_ALPHA, blendPixels));

            auto composite = std::make_shared<Terrain::CompositeMap>();
            composite->mTexture = new osg::Texture2D;
            composite->mTexture->setTextureWidth(4);
            composite->mTexture->setTextureHeight(4);
            composite->mTexture->setInternalFormat(GL_RGB);
            composite->mTexture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
            composite->mTexture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::LINEAR);
            composite->mTexture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
            composite->mTexture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
            const osg::Matrixf identity;
            composite->mDrawables.push_back(
                makePass(*base, nullptr, osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ZERO, flipMatrix(), identity));
            composite->mDrawables.push_back(
                makePass(*overlay, blend, osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE, identity, flipMatrix()));

            osg::ref_ptr<osg::StateSet> surface = new osg::StateSet;
            surface->setTextureAttribute(0, composite->mTexture);
            std::array<GpuSceneVkFixture::Pending, 2> materials
                = GpuSceneVkFixture::materials(*scene.mScene, composite, *surface);
            EXPECT_EQ(materials[0].mComposite, composite);
            EXPECT_EQ(materials[1].mComposite, composite);
            EXPECT_EQ(materials[1].mTextures[0], composite->mTexture);
            EXPECT_NE(materials[0].mSamplers[0], materials[1].mSamplers[0]);
            GpuSceneVkFixture::Pending material = std::move(materials[1]);

            value.mRing->begin(0);
            device.setMaterial(material);
            device.setMaterial(material);
            EXPECT_EQ(device.mSlots.size(), 1u);
            EXPECT_EQ(device.mComposites.size(), 1u);
            device.renderComposites(*scene.mScene);
            EXPECT_TRUE(device.mComposites.empty());
            EXPECT_EQ(device.mCompositeSkipped, 0u);
            EXPECT_EQ(device.mSkippedProgram, 0u);
            ASSERT_EQ(device.mSlots.size(), 1u);
            const Vulkan::ImageHandle output = device.mSlots.begin()->second.mHandle;
            EXPECT_EQ(output.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            EXPECT_EQ(output.mLevels, 3u);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            const std::vector<std::byte> pixels = readLevel(value, 1, output, 0, 4 * 4 * 4);
            ASSERT_EQ(pixels.size(), 4u * 4 * 4);
            const std::array<int, 3> addition{ 20, 40, 60 };
            for (std::size_t y = 0; y < 4; ++y)
            {
                for (std::size_t x = 0; x < 4; ++x)
                {
                    const std::size_t sourceX = x < 2 ? 1 : 0;
                    const std::size_t sourceY = y < 2 ? 0 : 1;
                    const std::size_t source = sourceY * 2 + sourceX;
                    const std::size_t pixel = (y * 4 + x) * 4;
                    for (std::size_t channel = 0; channel < addition.size(); ++channel)
                    {
                        const int expected
                            = basePixels[source * 3 + channel] + (addition[channel] * blendPixels[source] + 127) / 255;
                        EXPECT_NEAR(std::to_integer<int>(pixels[pixel + channel]), expected, 1);
                    }
                    EXPECT_EQ(pixels[pixel + 3], std::byte{ 255 });
                }
            }

            const std::vector<std::byte> mip = readLevel(value, 2, output, 2, 4);
            ASSERT_EQ(mip.size(), 4u);
            EXPECT_NEAR(std::to_integer<int>(mip[0]), 79, 2);
            EXPECT_NEAR(std::to_integer<int>(mip[1]), 98, 2);
            EXPECT_NEAR(std::to_integer<int>(mip[2]), 116, 2);
            EXPECT_EQ(mip[3], std::byte{ 255 });

            value.mRing->begin(3);
            const std::uint32_t slots = value.mSet->inUse();
            GpuSceneVkFixture::Retire retired;
            retired.mMaterial = std::move(material);
            retired.mFinal = true;
            device.retireMaterial(std::move(retired));
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            device.pollRetired(*scene.mScene);
            EXPECT_TRUE(device.mSlots.empty());
            EXPECT_EQ(value.mSet->inUse(), slots - 1);
        }
    }

    TEST_F(MWRenderGpuSceneVk, reuses_a_slot_after_the_timeline)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(makeImage());
        osg::ref_ptr<osg::Sampler> sampler = new osg::Sampler;

        GpuSceneVkFixture::Pending material{};
        material.mIndex = 0;
        material.mTextures[0] = texture;
        material.mSamplers[0] = sampler;
        // A host-released wait holds the frame short of its value.
        VkSemaphoreTypeCreateInfo type{};
        type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        info.pNext = &type;
        VkSemaphore gate = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateSemaphore(value.mDevice->handle(), &info, nullptr, &gate), VK_SUCCESS);
        VkSemaphoreSubmitInfo wait{};
        wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait.semaphore = gate;
        wait.value = 1;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

        value.mRing->begin(0);
        device.setMaterial(material);
        value.mSet->update();
        const std::uint32_t slot = device.mSlots.begin()->second.mHandle.mSlot;
        GpuSceneVkFixture::Retire retired;
        retired.mMaterial = material;
        retired.mFinal = true;
        device.retireMaterial(std::move(retired));
        value.mRing->submit({ &wait, 1 }, {});

        EXPECT_TRUE(device.mSlots.empty());
        // The slot waits for its frame's value.
        EXPECT_NE(value.mSet->acquire(), slot);
        VkSemaphoreSignalInfo release{};
        release.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        release.semaphore = gate;
        release.value = 1;
        EXPECT_EQ(vkSignalSemaphore(value.mDevice->handle(), &release), VK_SUCCESS);
        value.mDevice->waitIdle();
        vkDestroySemaphore(value.mDevice->handle(), gate, nullptr);
        // Free slots come back before reclaimed ones.
        bool reused = false;
        for (int attempt = 0; attempt < 64 && !reused; ++attempt)
            reused = value.mSet->acquire() == slot;
        EXPECT_TRUE(reused);
    }

    TEST_F(MWRenderGpuSceneVk, retires_a_material_when_its_value_passes)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);

        value.mRing->begin(0);
        GpuSceneVkFixture::Retire retired;
        retired.mMaterial.mIndex = 0;
        device.retireMaterial(std::move(retired));
        ASSERT_EQ(device.mRetired.size(), 1u);
        device.pollRetired(*scene.mScene);
        EXPECT_EQ(device.mRetired.size(), 1u);

        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        device.pollRetired(*scene.mScene);
        EXPECT_TRUE(device.mRetired.empty());
    }

    osg::ref_ptr<osg::Texture2D> makeTexels(
        const std::array<unsigned char, 4>& left, const std::array<unsigned char, 4>& right)
    {
        std::vector<unsigned char> pixels(left.begin(), left.end());
        pixels.insert(pixels.end(), right.begin(), right.end());
        return makeTexture(makePixels(2, 1, GL_RGBA, pixels));
    }

    /// Diffuse, dark and detail maps read sets 0, 1, 2.
    TransparencySurface makeUvSetSurface(osg::Program& program, float left)
    {
        TransparencySurface result
            = makeSurface(program, makeTexels({ 255, 255, 255, 255 }, { 255, 255, 128, 255 }).get(), left, 1.f,
                SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        osg::Geometry& geometry = *result.mGeometry;
        const auto& first = static_cast<const osg::Vec2Array&>(*geometry.getTexCoordArray(0));
        osg::ref_ptr<osg::Vec2Array> mirrored = new osg::Vec2Array;
        osg::ref_ptr<osg::Vec2Array> fixed = new osg::Vec2Array;
        for (const osg::Vec2f& uv : first)
        {
            mirrored->push_back({ 1.f - uv.x(), uv.y() });
            fixed->push_back({ 0.75f, 0.5f });
        }
        geometry.setTexCoordArray(1, mirrored, osg::Array::BIND_PER_VERTEX);
        geometry.setTexCoordArray(2, fixed, osg::Array::BIND_PER_VERTEX);
        geometry.setTexCoordArray(3, geometry.getTexCoordArray(0), osg::Array::BIND_PER_VERTEX);

        osg::StateSet& state = *geometry.getStateSet();
        state.setTextureAttributeAndModes(3, makeTexels({ 255, 255, 255, 255 }, { 128, 255, 255, 255 }));
        state.setTextureAttributeAndModes(2, makeTexels({ 128, 128, 128, 255 }, { 128, 64, 128, 255 }));
        auto& material = static_cast<SceneUtil::Material&>(*state.getAttribute(osg::StateAttribute::MATERIAL));
        material.setAmbient({ 0.f, 0.f, 0.f, 1.f });
        material.setDiffuse({ 0.f, 0.f, 0.f, 1.f });
        material.setSpecular({ 0.f, 0.f, 0.f, 1.f });
        material.setEmission({ 1.f, 1.f, 1.f, 1.f });
        material.setEmissiveMultiplier(1.f);
        material.updateStateSet(&state);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, samples_own_uv_sets)
    {
        Device& value = shared();

        Scene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["darkMap"] = "1";
        object.mDefines["darkMapUV"] = "1";
        object.mDefines["detailMap"] = "1";
        object.mDefines["detailMapUV"] = "2";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram("objects", object.mDefines, nullptr,
            { { "diffuseMap", 0 }, { "darkMap", 3 }, { "detailMap", 2 } }, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        // One instanced and one captured copy.
        TransparencySurface placed = makeUvSetSurface(*program, -48.f);
        TransparencySurface captured = makeUvSetSurface(*program, 24.f);
        const SurfaceChunk chunk = makeSurfaceChunk(scene, placed);
        ASSERT_EQ(chunk.mInstances, 1u);
        ASSERT_NE(chunk.mNode, nullptr);
        scene.mScene->capture(*captured.mRoot, GpuProducer::Animation);
        // Another copy joins an actor's batch.
        TransparencySurface worn = makeUvSetSurface(*program, 60.f);
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
        // The skin path ends at the rig's own name.
        rig->setName("rig");
        skeleton->addChild(rig);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        actor->addChild(worn.mRoot);
        scene.mScene->captureActor(*actor, *actor);
        EXPECT_TRUE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *worn.mGeometry));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk.mNode);
        root->addChild(captured.mRoot);
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto render = [&](unsigned int frame) {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        // Red tests the dark map, green detail, blue diffuse.
        const auto expectSets = [&](const RenderedScene& rendered) {
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            // The chunk, the rig, one range for the other two.
            EXPECT_EQ(rendered.mDraws, 3u);
            for (const unsigned int column : { 32u, 72u, 92u })
            {
                SCOPED_TRACE(column);
                expectRgb(rendered, column, 16, { 128, 128, 255 });
            }
            for (const unsigned int column : { 39u, 80u, 100u })
            {
                SCOPED_TRACE(column);
                expectRgb(rendered, column, 16, { 255, 128, 128 });
            }
        };
        expectSets(render(0));

        // The rebuilt twins keep the sets too.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        unsigned int frame = 1;
        while (!scene.mScene->twinsCurrent() && frame < 40)
        {
            scene.mScene->pipelines()->waitDone(std::chrono::seconds(1));
            render(frame++);
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());
        expectSets(render(frame));
    }

    TEST_F(MWRenderGpuSceneVk, widens_shared_sets_for_programs_reading_them)
    {
        Device& value = shared();
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        for (const char* map : { "diffuseMap", "darkMap", "detailMap", "disableNormals" })
            object.mDefines[map] = "1";
        object.mDefines["darkMapUV"] = "1";
        object.mDefines["detailMapUV"] = "2";
        for (const char* off :
            { "alphaToCoverage", "exponentialFog", "radialFog", "skyBlending", "softParticles", "useTreeAnim" })
            object.mDefines[off] = "0";
        // Plain twins of shared sets still read units 1-2.
        const auto plain = static_cast<Shader::ProgramCapability>(static_cast<unsigned int>(object.mCapabilities)
            & ~static_cast<unsigned int>(Shader::ProgramCapability::UberMaterial));
        const auto render = [&](bool shared) {
            Scene scene(value);
            osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram("objects", object.mDefines, nullptr,
                { { "diffuseMap", 0 }, { "darkMap", 3 }, { "detailMap", 2 } }, plain);
            EXPECT_NE(program, nullptr);
            TransparencySurface captured = makeUvSetSurface(*program, 24.f);
            osg::Geometry& geometry = *captured.mGeometry;
            const auto& first = static_cast<const osg::Vec2Array&>(*geometry.getTexCoordArray(0));
            for (unsigned int unit = 1; unit < 3; ++unit)
                geometry.setTexCoordArray(unit, new osg::Vec2Array(first), osg::Array::BIND_PER_VERTEX);
            // A distinct unused set 3 packs wide.
            if (!shared)
            {
                osg::ref_ptr<osg::Vec2Array> fixed = new osg::Vec2Array;
                fixed->resize(first.size(), osg::Vec2f(0.5f, 0.5f));
                geometry.setTexCoordArray(3, fixed, osg::Array::BIND_PER_VERTEX);
            }
            EXPECT_EQ(SceneUtil::sharesFirstUv(geometry), shared);
            scene.mScene->capture(*captured.mRoot, GpuProducer::Animation);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(captured.mRoot);
            osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
            cullFrame(*root, *view, 0);
            scene.mScene->sealFrame(0);
            // Shared sets draw from a wide variant only.
            const GpuScene::Id mesh = GpuSceneVkFixture::meshOf(*scene.mScene, geometry, true);
            EXPECT_NE(mesh, GpuScene::sInvalid);
            if (mesh != GpuScene::sInvalid)
            {
                EXPECT_TRUE(GpuSceneVkFixture::meshWide(*scene.mScene, mesh));
            }
            EXPECT_EQ(GpuSceneVkFixture::meshOf(*scene.mScene, geometry, false) == GpuScene::sInvalid, shared);
            return renderScene(value, scene, *view, 0, 0).mPixels;
        };
        const std::vector<std::byte> variant = render(true);
        const std::vector<std::byte> own = render(false);
        ASSERT_EQ(variant.size(), own.size());
        std::size_t differing = 0;
        for (std::size_t i = 0; i < variant.size(); ++i)
            if (variant[i] != own[i] && differing++ < 4)
                ADD_FAILURE() << "byte " << i << ": " << std::to_integer<int>(variant[i]) << " vs "
                              << std::to_integer<int>(own[i]);
        EXPECT_EQ(differing, 0u);
    }
}
