#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/device/renderer.hpp>
#include <apps/openmw/mwrender/clockwork/frame/blitpass.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/guipass.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/viewtargets.hpp>

#include <components/debug/debuglog.hpp>
#include <components/sceneutil/fog.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/frame.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <numeric>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Camera>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgViewer/Viewer>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::uint32_t sViewSize = 32;

    /// One frame: the main cull, then the camera's view drawn.
    /// @param blocks Receives the slice's sun and fog blocks.
    std::vector<std::byte> renderOnDemand(Device& value, Scene& scene, osgUtil::SceneView& view,
        const osg::Camera& camera, Clockwork::ViewTargets& targets, const osg::Texture& texture, unsigned int frame,
        std::size_t slot, bool mirrored, std::span<const Clockwork::ViewUniform> uniforms = {},
        std::vector<std::byte>* blocks = nullptr, Clockwork::PipelineMode pipelines = Clockwork::PipelineMode::Build,
        bool* complete = nullptr, const Clockwork::SceneState* sceneState = nullptr, bool prepare = false)
    {
        cullFrame(*view.getSceneData(), view, frame);
        scene.mScene->sealFrame(frame);
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const std::optional<unsigned> index = scene.mScene->viewSlice(&camera);
        EXPECT_TRUE(index.has_value());
        EXPECT_EQ(scene.mScene->viewSlice(view.getCamera()), std::nullopt);

        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        if (sceneState != nullptr)
            pass.mScene = *sceneState;
        pass.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        pass.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        pass.mCamera = &camera;
        pass.mViewSlice = index.value_or(0);
        pass.mMirrored = mirrored;
        pass.mUniforms = uniforms;
        pass.mScene.mPipelines = pipelines;
        if (prepare)
        {
            targets.request(texture, camera, false);
            if (!Clockwork::prepareView(*scene.mScene, pass))
            {
                if (complete != nullptr)
                    *complete = false;
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
                return {};
            }
        }
        const Clockwork::ViewTarget& target
            = targets.acquire(texture, sViewSize, sViewSize, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
        Clockwork::drawViewPass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, target, pass,
            VkClearColorValue{}, complete);
        if (prepare && complete != nullptr && *complete)
            targets.finish(texture, camera);
        value.mRing->submit({}, {});
        targets.submitted();
        value.mDevice->waitIdle();
        if (blocks != nullptr)
        {
            const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            const std::byte* const slice = static_cast<const std::byte*>(device.mUniform.mMapped)
                + device.uniformBase(Clockwork::sOnDemandViewBase + index.value_or(0));
            blocks->assign(slice + GpuSceneVkFixture::Device::sSunOffset,
                slice + GpuSceneVkFixture::Device::sFogOffset + GpuSceneVkFixture::Device::sBlockBytes);
        }
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        return readLevel(value, next, target.mColour, 0, sViewSize * sViewSize * 4);
    }

    int alphaAt(const std::vector<std::byte>& pixels, float x, float y)
    {
        const std::size_t column = static_cast<std::size_t>(x * sViewSize);
        const std::size_t row = static_cast<std::size_t>(y * sViewSize);
        return std::to_integer<int>(pixels[(row * sViewSize + column) * 4 + 3]);
    }

    /// A texture camera looking down negative z at its child.
    osg::ref_ptr<osg::Camera> makeViewCamera(osg::Node& child, osg::Texture2D& texture)
    {
        texture.setTextureSize(sViewSize, sViewSize);
        texture.setInternalFormat(GL_RGBA);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setViewport(0, 0, sViewSize, sViewSize);
        camera->setViewMatrix(osg::Matrixd::identity());
        camera->setProjectionMatrixAsFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 100.0);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->attach(osg::Camera::COLOR_BUFFER, &texture);
        camera->addChild(&child);
        return camera;
    }

    /// One frame through the main camera, then the view camera.
    std::array<std::vector<std::byte>, 2> renderMainAndView(Device& value, Scene& scene, osgUtil::SceneView& view,
        const osg::Camera& camera, Clockwork::ViewTargets& targets, const osg::Texture& mainTexture,
        const osg::Texture& viewTexture, const Clockwork::SceneState& state, unsigned int frame)
    {
        cullFrame(*view.getSceneData(), view, frame);
        scene.mScene->sealFrame(frame);
        scene.mScene->setPrepassCamera(view.getCamera());
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const std::optional<unsigned> index = scene.mScene->viewSlice(&camera);
        EXPECT_TRUE(index.has_value());
        Clockwork::DrawPass pass;
        pass.mScene = state;
        pass.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        pass.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        // An open roof map: only the view's slice decides.
        pass.mDepthSpace = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
        pass.mHasDepthSpace = true;
        std::array<const Clockwork::ViewTarget*, 2> drawn{};
        for (std::size_t which = 0; which < drawn.size(); ++which)
        {
            const bool main = which == 0;
            drawn[which] = &targets.acquire(
                main ? mainTexture : viewTexture, sViewSize, sViewSize, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
            pass.mCamera = main ? view.getCamera() : &camera;
            pass.mViewSlice = main ? std::nullopt : index;
            pass.mMirrored = !main;
            Clockwork::drawViewPass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, *drawn[which],
                pass, VkClearColorValue{});
        }
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        return { readLevel(value, next, drawn[0]->mColour, 0, sViewSize * sViewSize * 4),
            readLevel(value, next, drawn[1]->mColour, 0, sViewSize * sViewSize * 4) };
    }

    int redAt(const std::vector<std::byte>& pixels, float x, float y)
    {
        const std::size_t column = static_cast<std::size_t>(x * sViewSize);
        const std::size_t row = static_cast<std::size_t>(y * sViewSize);
        return std::to_integer<int>(pixels[(row * sViewSize + column) * 4]);
    }

    /// A captured cold quad under a texture camera.
    struct ColdView
    {
        Device& mValue;
        Scene& mScene;
        osg::ref_ptr<osg::Program> mProgram;
        TransparencySurface mSurface;
        /// The node the scene captures.
        osg::ref_ptr<osg::Group> mCaptured;
        osg::ref_ptr<osg::Texture2D> mTexture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<osgUtil::SceneView> mView;
        Clockwork::ViewTargets mTargets;

        /// @param cell Captures the quad under its own group.
        ColdView(Device& value, Scene& scene, bool cell = false)
            : mValue(value)
            , mScene(scene)
            , mProgram(makeColdProgram(scene))
            , mTargets(sceneDevice(value))
        {
            if (mProgram == nullptr)
                return;
            mSurface = makeColdSurface(*mProgram, 0.f, 1.f);
            placeSurface(mSurface, -0.4f, -10.f, 0.1f, 0.8f);
            mCaptured = mSurface.mRoot;
            if (cell)
            {
                mCaptured = new osg::Group;
                mCaptured->addChild(mSurface.mRoot);
            }
            scene.mScene->capture(*mCaptured, GpuProducer::Animation);
            osg::Group* const world = scene.mScene->getNode();
            world->addChild(mCaptured);
            mCamera = makeViewCamera(*world, *mTexture);
            mRoot->addChild(mCamera);
            mRoot->addChild(world);
            mView = makeDepthView(*mRoot);
        }

        bool ready() const { return mProgram != nullptr; }

        /// One frame of the camera's mirrored view.
        std::vector<std::byte> draw(unsigned int frame, std::size_t slot,
            Clockwork::PipelineMode pipelines = Clockwork::PipelineMode::Build, bool* complete = nullptr,
            bool prepare = false)
        {
            return renderOnDemand(mValue, mScene, *mView, *mCamera, mTargets, *mTexture, frame, slot, true, {}, nullptr,
                pipelines, complete, nullptr, prepare);
        }
    };

    TEST_F(MWRenderGpuSceneVk, draws_an_untagged_camera_into_its_target)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // One quad in the upper half, culled by winding.
        TransparencySurface upper = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(upper, -0.4f, -10.f, 0.1f, 0.8f);
        upper.mGeometry->getOrCreateStateSet()->setMode(
            GL_CULL_FACE, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(upper.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* const world = scene.mScene->getNode();
        world->addChild(captured);

        // A texture camera over the world, as the local map's.
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        texture->setTextureSize(sViewSize, sViewSize);
        texture->setInternalFormat(GL_RGB);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setViewport(0, 0, sViewSize, sViewSize);
        camera->setViewMatrix(osg::Matrixd::identity());
        camera->setProjectionMatrixAsFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 100.0);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->attach(osg::Camera::COLOR_BUFFER, texture);
        camera->addChild(world);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(camera);
        root->addChild(world);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        Clockwork::ViewTargets targets(sceneDevice(value));
        // The view's sun and fog land in its slice verbatim.
        std::array<Clockwork::ViewUniform, 2> uniforms;
        uniforms[0].mName = "sun.position";
        uniforms[0].mBytes = 16;
        const osg::Vec4f sun(-0.3f, -0.3f, 0.7f, 0.f);
        std::memcpy(uniforms[0].mValue.data(), sun.ptr(), 16);
        uniforms[1].mName = "fog.start";
        uniforms[1].mBytes = 4;
        const float fogStart = 1e7f;
        std::memcpy(uniforms[1].mValue.data(), &fogStart, 4);
        bool complete = true;
        renderOnDemand(value, scene, *view, *camera, targets, *texture, 0, 0, true, {}, nullptr,
            Clockwork::PipelineMode::Defer, &complete);
        EXPECT_FALSE(complete);
        ASSERT_TRUE(scene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
        std::vector<std::byte> blocks;
        const std::vector<std::byte> drawn = renderOnDemand(value, scene, *view, *camera, targets, *texture, 1, 1, true,
            uniforms, &blocks, Clockwork::PipelineMode::Async, &complete);
        EXPECT_TRUE(complete);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.75f), 255);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.25f), 0);
        // GL rows flip the winding: unflagged faces turn away.
        const std::vector<std::byte> flipped
            = renderOnDemand(value, scene, *view, *camera, targets, *texture, 2, 0, false);
        EXPECT_EQ(alphaAt(flipped, 0.3f, 0.75f), 0);
        osg::Vec4f position;
        std::memcpy(position.ptr(), blocks.data(), 16);
        EXPECT_EQ(position, sun);
        float start = 0.f;
        constexpr std::size_t fogStartOffset
            = GpuSceneVkFixture::Device::sFogOffset - GpuSceneVkFixture::Device::sSunOffset + 48;
        std::memcpy(&start, blocks.data() + fogStartOffset, 4);
        EXPECT_FLOAT_EQ(start, fogStart);

        // The resolver hands the GUI the target's slot.
        const Clockwork::ViewTarget* const target = targets.find(texture.get());
        ASSERT_NE(target, nullptr);
        Clockwork::GuiPass gui(sceneDevice(value));
        // One frame gives the placeholder its slot.
        value.mRing->begin(0);
        gui.prepare(Clockwork::GuiFrame{});
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        osg::ref_ptr<osg::Texture2D> unknown = new osg::Texture2D;
        gui.registerTarget(texture.get(), target->mColour);
        EXPECT_EQ(gui.slot(texture.get()), target->mColour.mSlot);
        EXPECT_NE(gui.slot(texture.get()), gui.slot(unknown.get()));
        gui.forgetTarget(texture.get());
        EXPECT_EQ(gui.slot(texture.get()), gui.slot(unknown.get()));
    }

    TEST_F(MWRenderGpuSceneVk, respects_camera_disabled_haze)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" } });
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> quad
            = makeQuadNode(*program, { -5.f, -5.f, -10.f }, { 10.f, 0.f, 0.f }, { 0.f, 10.f, 0.f }, nullptr, ~0u);
        scene.mScene->capture(*quad, GpuProducer::Animation);
        osg::Group* const world = scene.mScene->getNode();
        world->addChild(quad);
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> camera = makeViewCamera(*world, *texture);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(camera);
        root->addChild(world);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        Clockwork::ViewTargets targets(sceneDevice(value));
        Clockwork::SceneState state;
        state.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        state.mFogColour = { 0.1f, 0.3f, 0.8f, 1.f };
        state.mFogEnd = 100.f;
        state.mNear = 1.f;
        state.mFar = 100.f;
        state.mVisibility = 1000.f;
        unsigned int frame = 0;
        for (const bool disabled : { false, true })
        {
            SCOPED_TRACE(disabled);
            if (disabled)
                SceneUtil::disableFog(*camera->getOrCreateStateSet());
            cullFrame(*root, *view, frame);
            const auto& stages = view->getRenderStage()->getPreRenderList();
            ASSERT_EQ(stages.size(), 1u);
            const Clockwork::ViewDesc desc
                = Clockwork::describeView(*stages.front().second, camera->getProjectionMatrix(), view->getCamera());
            std::array<std::vector<std::byte>, 2> pixels;
            for (unsigned int enabled = 0; enabled < pixels.size(); ++enabled)
            {
                state.mAerial = { 0.f, 0.f, 0.f, enabled != 0 ? 1.f : -1.f };
                pixels[enabled] = renderOnDemand(value, scene, *view, *camera, targets, *texture, frame,
                    frame % Vulkan::sFramesInFlight, true, desc.mUniforms, nullptr, Clockwork::PipelineMode::Build,
                    nullptr, &state);
                ++frame;
                EXPECT_EQ(alphaAt(pixels[enabled], 0.5f, 0.5f), 255);
            }
            if (disabled)
                EXPECT_EQ(pixels[0], pixels[1]);
            else
                EXPECT_NE(pixels[0], pixels[1]);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_view_cameras_bare)
    {
        Device& value = shared();

        Scene scene(value, { { "surfaceWeather", "1" } });
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        // Level white ground under both cameras, as a map's.
        osg::ref_ptr<osg::Group> quad
            = makeQuadNode(*program, { -5.f, -5.f, -10.f }, { 10.f, 0.f, 0.f }, { 0.f, 10.f, 0.f }, nullptr, ~0u);
        scene.mScene->capture(*quad, GpuProducer::Animation);
        osg::Group* const world = scene.mScene->getNode();
        world->addChild(quad);
        osg::ref_ptr<osg::Texture2D> viewTexture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> camera = makeViewCamera(*world, *viewTexture);
        osg::ref_ptr<osg::Texture2D> mainTexture = new osg::Texture2D;
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(camera);
        root->addChild(world);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        Clockwork::ViewTargets targets(sceneDevice(value));

        Clockwork::SceneState state;
        state.mSunPosition = { 0.f, 0.f, 1.f, 0.f };
        state.mSunDiffuse = { 0.5f, 0.5f, 0.5f, 1.f };
        state.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        state.mNear = 1.f;
        state.mFar = 100.f;
        state.mFogStart = 1.e6f;
        state.mFogEnd = 2.e6f;
        const auto bare
            = renderMainAndView(value, scene, *view, *camera, targets, *mainTexture, *viewTexture, state, 0);
        // Deep snow, as after a long blizzard.
        state.mWeather.mSurfaceStrength = 1.f;
        state.mWeather.mSurface.mSnow = 1.f;
        const auto snowy
            = renderMainAndView(value, scene, *view, *camera, targets, *mainTexture, *viewTexture, state, 1);
        EXPECT_EQ(alphaAt(bare[1], 0.5f, 0.5f), 255);
        EXPECT_NEAR(redAt(bare[1], 0.5f, 0.5f), redAt(bare[0], 0.5f, 0.5f), 2);
        // The main view takes snow; the view camera stays bare.
        EXPECT_LT(redAt(snowy[0], 0.5f, 0.5f), redAt(bare[0], 0.5f, 0.5f) - 10);
        EXPECT_EQ(redAt(snowy[1], 0.5f, 0.5f), redAt(bare[1], 0.5f, 0.5f));
        const auto changed = std::inner_product(
            snowy[1].begin(), snowy[1].end(), bare[1].begin(), std::size_t{ 0 }, std::plus<>(), std::not_equal_to<>());
        EXPECT_EQ(changed, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_a_discovery_frame_s_view_before_its_cell_unloads)
    {
        Device& value = shared();

        Scene scene(value);
        ColdView probe(value, scene, true);
        ASSERT_TRUE(probe.ready());
        Clockwork::ViewTargets& targets = probe.mTargets;
        const osg::Texture2D* const texture = probe.mTexture;

        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t blocks = table.blocks();
        targets.request(*texture, *probe.mCamera, false);
        bool complete = true;
        probe.draw(0, 0, Clockwork::PipelineMode::Async, &complete, true);
        EXPECT_FALSE(complete);
        EXPECT_TRUE(targets.pending());
        EXPECT_EQ(targets.ready(texture), nullptr);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        EXPECT_TRUE(targets.pending());
        const std::vector<std::byte> pixels = probe.draw(1, 1, Clockwork::PipelineMode::Async, &complete, true);
        ASSERT_TRUE(complete);
        ASSERT_FALSE(targets.pending());
        ASSERT_NE(targets.ready(texture), nullptr);
        scene.mScene->getNode()->removeChild(probe.mCaptured);
        EXPECT_EQ(alphaAt(pixels, 0.3f, 0.75f), 255);
        EXPECT_EQ(alphaAt(pixels, 0.3f, 0.25f), 0);
        EXPECT_EQ(readLevel(value, 0, targets.ready(texture)->mColour, 0, sViewSize * sViewSize * 4), pixels);
        EXPECT_EQ(table.blocks(), blocks);
    }

    TEST_F(MWRenderGpuSceneVk, builds_a_probed_view_s_pipelines_on_the_workers)
    {
        Device& value = shared();

        Scene scene(value, shadowDefines(1));
        ColdView probe(value, scene);
        ASSERT_TRUE(probe.ready());
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();

        // The probe after a load only queues the view's pipelines.
        const std::size_t queued = table.progress().mQueued;
        bool complete = true;
        probe.draw(0, 0, Clockwork::PipelineMode::Defer, &complete);
        EXPECT_FALSE(complete);
        EXPECT_EQ(table.progress().mQueued, queued + 1);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));

        // The discovery frame after the wait builds nothing itself.
        const std::size_t blocks = table.blocks();
        const std::vector<std::byte> pixels = probe.draw(1, 1, Clockwork::PipelineMode::Async, &complete);
        EXPECT_TRUE(complete);
        EXPECT_EQ(table.blocks(), blocks);
        EXPECT_EQ(alphaAt(pixels, 0.3f, 0.75f), 255);
        const std::vector<Clockwork::PipelineKey> keys = table.keys();
        ASSERT_EQ(keys.size(), 1u);
        EXPECT_TRUE(keys.front().mLocalSlots);
    }

    TEST_F(MWRenderGpuSceneVk, posts_a_hidden_frame_s_twins_to_the_workers)
    {
        Device& value = shared();

        Scene scene(value);
        ColdView probe(value, scene);
        ASSERT_TRUE(probe.ready());
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();

        // A loading frame leaves the twin compile to a worker.
        scene.mScene->postTwins(true);
        const std::size_t tasks = table.progress().mTasks;
        bool complete = true;
        probe.draw(0, 0, Clockwork::PipelineMode::Defer, &complete);
        EXPECT_FALSE(complete);
        EXPECT_GT(table.progress().mTasks, tasks);
        EXPECT_GT(scene.mScene->takeTwinWaits(), 0u);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));

        // The next hidden frame queues the compiled twin's pipelines.
        const std::size_t queued = table.progress().mQueued;
        probe.draw(1, 1, Clockwork::PipelineMode::Defer, &complete);
        EXPECT_EQ(scene.mScene->takeTwinWaits(), 0u);
        EXPECT_GT(table.progress().mQueued, queued);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));

        const std::size_t blocks = table.blocks();
        const std::vector<std::byte> pixels = probe.draw(2, 0, Clockwork::PipelineMode::Async, &complete);
        EXPECT_TRUE(complete);
        EXPECT_EQ(table.blocks(), blocks);
        EXPECT_EQ(alphaAt(pixels, 0.3f, 0.75f), 255);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_split_reload_twins)
    {
        Device& value = shared();

        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        const std::filesystem::path vertex = root / "lib/rekey.vert";
        std::ofstream(vertex) << "#version 450\nvoid main() { gl_Position = vec4(0.25, 0.0, 0.0, 1.0); }\n";
        std::ofstream(root / "lib/control.vert")
            << "#version 450\nvoid main() { gl_Position = vec4(0.75, 0.0, 0.0, 1.0); }\n";
        for (const char* name : { "rekey.frag", "control.frag" })
            std::ofstream(root / "lib" / name) << "#version 450\nlayout(location=0) out vec4 colour;\n"
                                                  "void main() { colour = vec4(1.0); }\n";

        Scene scene(value);
        scene.mShaders.setShaderPath(root);
        scene.mShaders.setSpirvCache(root / "cache");
        constexpr auto capabilities = Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial;
        std::array<osg::ref_ptr<osg::Program>, 4> programs{
            scene.mShaders.getProgram("lib/rekey", { { "choice", "0.0" } }, nullptr, {}, capabilities),
            scene.mShaders.getProgram("lib/rekey", { { "choice", "1.0" } }, nullptr, {}, capabilities),
            scene.mShaders.getProgram(
                "lib/rekey", { { "choice", "0.0" }, { "unused", "1" } }, nullptr, {}, capabilities),
            scene.mShaders.getProgram("lib/control", {}, nullptr, {}, capabilities),
        };
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& table = *device.mGraphics;
        std::array<std::shared_ptr<const Shader::SpirvProgram>, 4> old;
        for (std::size_t i = 0; i < programs.size(); ++i)
        {
            ASSERT_NE(programs[i], nullptr);
            old[i] = device.twin(*scene.mScene, *programs[i]);
            ASSERT_NE(old[i], nullptr);
        }
        ASSERT_EQ(old[0]->mVertexHash, old[1]->mVertexHash);
        ASSERT_EQ(old[0]->mVertexHash, old[2]->mVertexHash);
        ASSERT_EQ(old[0]->mFragmentHash, old[1]->mFragmentHash);
        ASSERT_NE(old[0]->mVertexHash, old[3]->mVertexHash);

        const auto keyFor = [](const Shader::SpirvProgram& program, bool depth) {
            Clockwork::PipelineKey key;
            key.mVertex = program.mVertexHash;
            key.mFragment = depth ? 0 : program.mFragmentHash;
            key.mColourFormat = depth ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8B8A8_UNORM;
            key.mDepthFormat = VK_FORMAT_D32_SFLOAT;
            key.mDepthOnly = depth;
            return key;
        };
        for (const auto& program : old)
            for (const bool depth : { false, true })
                ASSERT_NE(table.get(keyFor(*program, depth), program), VK_NULL_HANDLE);

        const auto generation = scene.mShaders.getDefineGeneration();
        std::ofstream(vertex) << "#version 450\nvoid main() { gl_Position = vec4(@choice, 0.0, 0.0, 1.0); }\n";
        std::filesystem::last_write_time(
            vertex, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));
        osgViewer::Viewer viewer;
        scene.mShaders.triggerShaderReload();
        scene.mShaders.update(viewer);
        ASSERT_GT(scene.mShaders.getDefineGeneration(), generation);
        scene.mScene->postTwins(true);
        for (unsigned int step = 0; step < 4; ++step)
        {
            device.rebuildTwins(*scene.mScene, scene.mShaders.getDefineGeneration());
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
            if (scene.mScene->twinsCurrent())
                break;
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());

        std::array<std::shared_ptr<const Shader::SpirvProgram>, 4> rebuilt;
        for (std::size_t i = 0; i < programs.size(); ++i)
        {
            rebuilt[i] = device.twin(*scene.mScene, *programs[i]);
            ASSERT_NE(rebuilt[i], nullptr);
        }
        ASSERT_NE(rebuilt[0]->mVertexHash, rebuilt[1]->mVertexHash);
        ASSERT_EQ(rebuilt[0]->mVertexHash, rebuilt[2]->mVertexHash);
        ASSERT_EQ(old[3]->mVertexHash, rebuilt[3]->mVertexHash);
        ASSERT_EQ(old[3]->mFragmentHash, rebuilt[3]->mFragmentHash);

        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        const auto blocks = table.blocks();
        {
            Clockwork::CompileScope reported(Clockwork::Compiles::Reported);
            for (const auto& program : rebuilt)
                for (const bool depth : { false, true })
                    EXPECT_NE(table.get(keyFor(*program, depth), program), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        EXPECT_EQ(table.blocks(), blocks);
    }

    TEST_F(MWRenderGpuSceneVk, retries_failed_twin_generations)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {},
            Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        ASSERT_NE(program, nullptr);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& table = *device.mGraphics;
        ASSERT_NE(device.twin(*scene.mScene, *program), nullptr);
        auto original = scene.mShaders.getGlobalDefines();
        auto broken = original;
        broken["forcePPL"] = "(";
        scene.mShaders.setGlobalDefines(broken);
        scene.mScene->postTwins(true);
        const std::size_t tasks = table.progress().mTasks;
        const std::uint64_t failed = scene.mShaders.getDefineGeneration();
        device.rebuildTwins(*scene.mScene, failed);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        EXPECT_EQ(table.progress().mTasks, tasks + 1);
        EXPECT_EQ(table.progress().pending(), 0u);
        EXPECT_THROW(device.rebuildTwins(*scene.mScene, failed), Clockwork::PreparationError);

        scene.mShaders.setGlobalDefines(original);
        const std::uint64_t current = scene.mShaders.getDefineGeneration();
        EXPECT_GT(current, failed);
        EXPECT_NO_THROW(device.rebuildTwins(*scene.mScene, current));
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        EXPECT_EQ(table.progress().mTasks, tasks + 2);
        EXPECT_NO_THROW(device.rebuildTwins(*scene.mScene, current));
        EXPECT_TRUE(scene.mScene->twinsCurrent());
        EXPECT_NE(device.twin(*scene.mScene, *program), nullptr);
    }

    TEST_F(MWRenderGpuSceneVk, reports_failed_preparation_twins)
    {
        Device& value = shared();

        Scene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["forcePPL"] = "(";
        osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {},
            Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        ASSERT_NE(program, nullptr);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& table = *device.mGraphics;
        const std::size_t blocks = table.blocks();
        const Clockwork::CompileProgress before = table.progress();
        scene.mScene->postTwins(true);
        EXPECT_EQ(device.twin(*scene.mScene, *program), nullptr);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        const Clockwork::CompileProgress failed = table.progress();
        EXPECT_EQ(failed.mTasks - before.mTasks, 1u);
        EXPECT_EQ(failed.mBuilt - before.mBuilt, 1u);
        EXPECT_EQ(failed.pending(), 0u);
        EXPECT_THROW(device.twin(*scene.mScene, *program), Clockwork::PreparationError);
        EXPECT_THROW(device.twin(*scene.mScene, *program), Clockwork::PreparationError);
        EXPECT_EQ(table.progress().mQueued, failed.mQueued);
        EXPECT_EQ(table.blocks(), blocks);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_pending_view_pixels)
    {
        Device& value = shared();

        Scene scene(value);
        ColdView probe(value, scene);
        ASSERT_TRUE(probe.ready());
        const auto original = probe.draw(0, 0);
        ASSERT_EQ(alphaAt(original, 0.3f, 0.75f), 255);
        const Clockwork::ViewTarget* target = probe.mTargets.find(probe.mTexture);
        ASSERT_NE(target, nullptr);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        const std::size_t blocks = table.blocks();

        cullFrame(*probe.mRoot, *probe.mView, 1);
        scene.mScene->sealFrame(1);
        value.mRing->begin(1);
        scene.mScene->recordFrame(1, 1);
        Clockwork::DrawPass pass;
        pass.mColourFormat = target->mColour.mFormat;
        pass.mDepthFormat = target->mDepth.mFormat;
        pass.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        pass.mCamera = probe.mCamera;
        pass.mViewSlice = scene.mScene->viewSlice(probe.mCamera);
        pass.mMirrored = true;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        pass.mScene.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        ASSERT_TRUE(pass.mViewSlice.has_value());
        {
            HeldWorkers workers(table);
            const std::size_t queued = table.progress().mQueued;
            EXPECT_FALSE(Clockwork::prepareView(*scene.mScene, pass));
            EXPECT_GT(table.progress().mQueued, queued);
            EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 0u);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            EXPECT_EQ(readLevel(value, 0, target->mColour, 0, static_cast<std::uint32_t>(original.size())), original);
            workers.release();
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        }
        cullFrame(*probe.mRoot, *probe.mView, 2);
        scene.mScene->sealFrame(2);
        value.mRing->begin(1);
        scene.mScene->recordFrame(2, 1);
        pass.mViewSlice = scene.mScene->viewSlice(probe.mCamera);
        ASSERT_TRUE(pass.mViewSlice.has_value());
        EXPECT_TRUE(Clockwork::prepareView(*scene.mScene, pass));
        EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 0u);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_EQ(readLevel(value, 0, target->mColour, 0, static_cast<std::uint32_t>(original.size())), original);
        EXPECT_EQ(table.blocks(), blocks);
    }

    TEST_F(MWRenderGpuSceneVk, probes_pending_game_twins)
    {
        Device& value = shared();

        Scene scene(value);
        ColdView probe(value, scene);
        ASSERT_TRUE(probe.ready());
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t blocks = table.blocks();
        bool complete = true;
        scene.mScene->postTwins(true);

        {
            HeldWorkers workers(table);
            const std::size_t tasks = table.progress().mTasks;
            probe.draw(0, 0, Clockwork::PipelineMode::Async, &complete);
            EXPECT_FALSE(complete);
            EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 0u);
            EXPECT_GT(table.progress().mTasks, tasks);
            EXPECT_GT(scene.mScene->takeTwinWaits(), 0u);
            EXPECT_GT(table.progress().pending(), 0u);
            EXPECT_EQ(table.blocks(), blocks);
            workers.release();
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        }

        {
            HeldWorkers workers(table);
            const std::size_t queued = table.progress().mQueued;
            probe.draw(1, 1, Clockwork::PipelineMode::Probe, &complete);
            EXPECT_FALSE(complete);
            EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 0u);
            EXPECT_EQ(scene.mScene->takeTwinWaits(), 0u);
            EXPECT_GT(table.progress().mQueued, queued);
            EXPECT_GT(table.progress().pending(), 0u);
            EXPECT_EQ(table.blocks(), blocks);
            workers.release();
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
        }

        const std::vector<std::byte> probed = probe.draw(2, 0, Clockwork::PipelineMode::Probe, &complete);
        EXPECT_TRUE(complete);
        EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 0u);
        EXPECT_EQ(alphaAt(probed, 0.3f, 0.75f), 0);

        const std::vector<std::byte> drawn = probe.draw(3, 1, Clockwork::PipelineMode::Async, &complete);
        EXPECT_TRUE(complete);
        EXPECT_EQ(GpuSceneVkFixture::drawCount(*scene.mScene), 1u);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.75f), 255);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.25f), 0);
        EXPECT_EQ(table.blocks(), blocks);
    }

    TEST_F(MWRenderGpuSceneVk, draws_a_root_s_captures_in_its_own_view)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // A preview's shape: its quad captured under its own root.
        osg::Group* const root = scene.mScene->addRoot();
        EXPECT_EQ(scene.mScene->rootOf(*root), 1u);
        TransparencySurface upper = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(upper, -0.4f, -10.f, 0.1f, 0.8f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(upper.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation, ~0u, 1);
        root->addChild(captured);

        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        texture->setTextureSize(sViewSize, sViewSize);
        texture->setInternalFormat(GL_RGBA);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setViewport(0, 0, sViewSize, sViewSize);
        camera->setViewMatrix(osg::Matrixd::identity());
        camera->setProjectionMatrixAsFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 100.0);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->attach(osg::Camera::COLOR_BUFFER, texture);
        camera->addChild(root);
        osg::Group* const world = scene.mScene->getNode();
        osg::ref_ptr<osg::Group> top = new osg::Group;
        top->addChild(camera);
        top->addChild(world);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*top);

        Clockwork::ViewTargets targets(sceneDevice(value));
        const std::vector<std::byte> drawn
            = renderOnDemand(value, scene, *view, *camera, targets, *texture, 0, 0, true);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.75f), 255);
        EXPECT_EQ(alphaAt(drawn, 0.3f, 0.25f), 0);

        // A released slot serves the next root.
        scene.mScene->releaseRoot(*root);
        EXPECT_EQ(scene.mScene->rootOf(*root), 0u);
        osg::Group* const next = scene.mScene->addRoot();
        EXPECT_EQ(scene.mScene->rootOf(*next), 1u);
        scene.mScene->releaseRoot(*next);
    }

    TEST_F(MWRenderGpuSceneVk, preview_profile_override_reaches_native_scene_block)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);

        osg::ref_ptr<SceneUtil::LightManager> lights = new SceneUtil::LightManager(SceneUtil::LightSettings{}, nullptr);
        lights->getOrCreateStateSet()->addUniform(new osg::Uniform("locationRenderingProfileActive", false),
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        osg::Group* const preview = scene.mScene->addRoot(lights);
        TransparencySurface upper = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(upper, -0.4f, -10.f, 0.1f, 0.8f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(upper.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation, ~0u, scene.mScene->rootOf(*preview));
        preview->addChild(captured);

        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> camera = makeViewCamera(*preview, *texture);
        osg::ref_ptr<osg::Group> top = new osg::Group;
        top->addChild(camera);
        top->addChild(scene.mScene->getNode());
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*top);
        Clockwork::ViewTargets targets(sceneDevice(value));
        Clockwork::SceneState state;
        state.mNear = 1.f;
        state.mFar = 100.f;
        state.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        state.mLocationProfileFlags = 0x7fu;

        const auto drawFlags = [&](unsigned int frame) {
            const auto drawn = renderOnDemand(value, scene, *view, *camera, targets, *texture, frame,
                frame % Vulkan::sFramesInFlight, true, {}, nullptr, Clockwork::PipelineMode::Build, nullptr, &state);
            EXPECT_EQ(alphaAt(drawn, 0.3f, 0.75f), 255);
            const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            const unsigned int index = scene.mScene->viewSlice(camera).value();
            // SceneParams' std140 uint occupies the last word after lodEye.
            const auto offset = device.uniformBase(Clockwork::sOnDemandViewBase + index)
                + GpuSceneVkFixture::Device::sSceneOffset + 316;
            std::uint32_t flags = 0;
            std::memcpy(&flags, static_cast<const std::byte*>(device.mUniform.mMapped) + offset, sizeof(flags));
            return flags;
        };

        // The preview disables only profile activation, keeping the ordinary
        // automatic-map settings and the selected location's other values intact.
        EXPECT_EQ(drawFlags(0), 0x7eu);
        lights->getOrCreateStateSet()->removeUniform("locationRenderingProfileActive");
        EXPECT_EQ(drawFlags(1), 0x7fu);
        scene.mScene->releaseRoot(*preview);
    }

    TEST_F(MWRenderGpuSceneVk, draws_a_drawable_shared_by_two_roots_in_both)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // One quad shared by a preview and the world.
        TransparencySurface upper = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(upper, -0.4f, -10.f, 0.1f, 0.8f);
        osg::Group* const preview = scene.mScene->addRoot();
        osg::ref_ptr<osg::Group> previewPart = new osg::Group;
        previewPart->addChild(upper.mRoot);
        // The preview captures first, as at a load.
        scene.mScene->capture(*previewPart, GpuProducer::Animation, ~0u, scene.mScene->rootOf(*preview));
        preview->addChild(previewPart);
        osg::ref_ptr<osg::Group> worldPart = new osg::Group;
        worldPart->addChild(upper.mRoot);
        scene.mScene->capture(*worldPart, GpuProducer::Animation);
        osg::Group* const world = scene.mScene->getNode();
        world->addChild(worldPart);

        osg::ref_ptr<osg::Texture2D> previewTexture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> previewCamera = makeViewCamera(*preview, *previewTexture);
        osg::ref_ptr<osg::Texture2D> worldTexture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> worldCamera = makeViewCamera(*world, *worldTexture);
        osg::ref_ptr<osg::Group> top = new osg::Group;
        top->addChild(previewCamera);
        top->addChild(worldCamera);
        top->addChild(world);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*top);

        Clockwork::ViewTargets targets(sceneDevice(value));
        const std::vector<std::byte> inPreview
            = renderOnDemand(value, scene, *view, *previewCamera, targets, *previewTexture, 0, 0, true);
        EXPECT_EQ(alphaAt(inPreview, 0.3f, 0.75f), 255);
        const std::vector<std::byte> inWorld
            = renderOnDemand(value, scene, *view, *worldCamera, targets, *worldTexture, 1, 1, true);
        EXPECT_EQ(alphaAt(inWorld, 0.3f, 0.75f), 255);
        scene.mScene->releaseRoot(*preview);
    }

    TEST_F(MWRenderGpuSceneVk, takes_a_view_s_values_from_its_root_and_camera)
    {
        // A preview's shape: the camera, a group, the light manager.
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setViewMatrix(osg::Matrixd::rotate(osg::PI_2, osg::Vec3d(1, 0, 0)));
        camera->setViewport(0, 0, 8, 8);
        camera->attach(osg::Camera::COLOR_BUFFER, new osg::Texture2D);
        osg::ref_ptr<osg::Group> group = new osg::Group;
        osg::ref_ptr<SceneUtil::LightManager> lights = new SceneUtil::LightManager(SceneUtil::LightSettings{}, nullptr);
        auto sun = std::make_shared<SceneUtil::Light>();
        sun->setPosition(osg::Vec4f(0.f, 0.f, 1.f, 0.f));
        sun->setDiffuse(osg::Vec4f(0.5f, 0.25f, 0.125f, 1.f));
        lights->setSunlight(sun);
        lights->getOrCreateStateSet()->addUniform(new osg::Uniform("far", 1e7f));
        group->addChild(lights);
        camera->addChild(group);
        // The camera's own values win over the root's.
        camera->getOrCreateStateSet()->addUniform(new osg::Uniform("fog.start", 5.f));
        camera->getOrCreateStateSet()->addUniform(new osg::Uniform("sun.diffuse", osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(camera);

        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        const osgUtil::RenderStage::RenderStageList& stages = view->getRenderStage()->getPreRenderList();
        ASSERT_EQ(stages.size(), 1u);
        const Clockwork::ViewDesc desc
            = Clockwork::describeView(*stages.front().second, camera->getProjectionMatrix(), view->getCamera());
        EXPECT_TRUE(desc.mOnDemand);

        const auto last = [&](std::string_view name) {
            const auto found = std::find_if(desc.mUniforms.rbegin(), desc.mUniforms.rend(),
                [&](const Clockwork::ViewUniform& uniform) { return uniform.mName == name; });
            return found == desc.mUniforms.rend() ? nullptr : &*found;
        };
        const auto vector = [](const Clockwork::ViewUniform* uniform) {
            osg::Vec4f result;
            if (uniform != nullptr)
                std::memcpy(result.ptr(), uniform->mValue.data(), sizeof(result));
            return result;
        };
        const auto scalar = [](const Clockwork::ViewUniform* uniform) {
            float result = 0.f;
            if (uniform != nullptr)
                std::memcpy(&result, uniform->mValue.data(), sizeof(result));
            return result;
        };
        // The sun turns into the camera's view space.
        const osg::Vec4f position = vector(last("sun.position"));
        EXPECT_NEAR(std::abs(position.y()), 1.f, 1e-5f);
        EXPECT_NEAR(position.z(), 0.f, 1e-5f);
        EXPECT_NEAR(position.x(), 0.f, 1e-5f);
        EXPECT_EQ(vector(last("sun.diffuse")), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        EXPECT_FLOAT_EQ(scalar(last("far")), 1e7f);
        EXPECT_FLOAT_EQ(scalar(last("fog.start")), 5.f);
    }

    TEST_F(MWRenderGpuSceneVk, culls_a_deferred_camera_once_after_the_root_moves)
    {
        osg::ref_ptr<osg::Group> requests = new osg::Group;
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setViewport(0, 0, 8, 8);
        camera->attach(osg::Camera::COLOR_BUFFER, new osg::Texture2D);
        // The cull skips subgraphs without a bound.
        osg::ref_ptr<osg::Group> scene = new osg::Group;
        scene->setInitialBound(osg::BoundingSphere(osg::Vec3f(), 1.f));
        camera->addChild(scene);
        requests->addChild(camera);
        // Startup frames cull the engine's root.
        osg::ref_ptr<osg::Group> engineRoot = new osg::Group;
        Clockwork::attachRequests(*requests, *engineRoot);
        // The post processor then holds that root.
        osg::ref_ptr<osg::Group> processor = new osg::Group;
        processor->addChild(engineRoot);
        Clockwork::attachRequests(*requests, *processor);

        EXPECT_EQ(requests->getNumParents(), 1u);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*processor);
        cullFrame(*processor, *view, 0);
        // A second path would defer the camera twice.
        EXPECT_EQ(view->getRenderStage()->getPreRenderList().size(), 1u);
    }

    TEST_F(MWRenderGpuSceneVk, gives_the_game_frame_after_loading_frames_its_own_number)
    {
        // A cell load's upload loop, as in RenderingManager::prepareGpuScene.
        osgViewer::Viewer viewer;
        unsigned int pending = 3;
        std::vector<unsigned int> numbers;
        Clockwork::drawLoadingFrames(
            viewer, 64, [&] { return pending; },
            [&](unsigned int left) {
                EXPECT_EQ(left, pending);
                numbers.push_back(viewer.getFrameStamp()->getFrameNumber());
                --pending;
            });
        ASSERT_EQ(numbers.size(), 3u);
        // The driver drops a game frame repeating a queued number.
        EXPECT_GT(viewer.getFrameStamp()->getFrameNumber(), numbers.back());

        // Nothing waiting draws nothing and keeps the number.
        const unsigned int before = viewer.getFrameStamp()->getFrameNumber();
        Clockwork::drawLoadingFrames(
            viewer, 64, [] { return 0u; }, [&](unsigned int) { ADD_FAILURE(); });
        EXPECT_EQ(viewer.getFrameStamp()->getFrameNumber(), before);
    }

    TEST_F(MWRenderGpuSceneVk, updates_rigs_before_a_probe_frame_culls_them)
    {
        // A load's probe, as in RenderingManager::compilePipelines.
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        skeleton->addChild(bone);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
        rig->setName("shape");
        // A NIF shape's transform carries the shape's name.
        osg::ref_ptr<osg::MatrixTransform> shape = new osg::MatrixTransform;
        shape->setName("shape");
        shape->addChild(rig);
        skeleton->addChild(shape);
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform(osg::Matrix::translate(0.f, 0.f, -10.f));
        root->addChild(skeleton);
        osgViewer::Viewer viewer;
        viewer.setSceneData(root);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        std::ostringstream out;
        std::streambuf* const console = std::cout.rdbuf(out.rdbuf());
        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Error;
        Clockwork::drawProbeFrame(viewer, [&] {
            view->getFrameStamp()->setFrameNumber(viewer.getFrameStamp()->getFrameNumber());
            view->cull();
        });
        Log::sMinDebugLevel = level;
        std::cout.rdbuf(console);
        EXPECT_EQ(out.str(), "");
        // The game frame after the probe gets its own number.
        EXPECT_GT(viewer.getFrameStamp()->getFrameNumber(), view->getFrameStamp()->getFrameNumber());
    }

    TEST_F(MWRenderGpuSceneVk, queues_every_upload_frame_until_nothing_is_pending)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        TransparencySurface surface = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(surface, -0.4f, -10.f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(surface.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* const world = scene.mScene->getNode();
        world->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*world);
        // The cull before the load registers the mesh.
        cullFrame(*world, *view, 0);
        ASSERT_GT(scene.mScene->getPendingWork(), 0u);

        // FrameDriver::frame drops a repeated number; records take uploads.
        osgViewer::Viewer viewer;
        unsigned int passes = 0;
        std::vector<unsigned int> queued;
        Clockwork::drawLoadingFrames(
            viewer, 64, [&] { return scene.mScene->getPendingWork(); },
            [&](unsigned int) {
                ++passes;
                const unsigned int frame = viewer.getFrameStamp()->getFrameNumber();
                if (!queued.empty() && queued.back() == frame)
                    return;
                queued.push_back(frame);
                const std::size_t slot = frame % Vulkan::sFramesInFlight;
                scene.mScene->sealFrame(frame);
                value.mRing->begin(slot);
                scene.mScene->recordFrame(frame, slot);
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
            });
        EXPECT_EQ(queued.size(), passes);
        EXPECT_EQ(scene.mScene->getPendingWork(), 0u);
        EXPECT_LT(passes, 64u);

        // Work that never drains stops at the limit.
        std::vector<unsigned int> numbers;
        Clockwork::drawLoadingFrames(
            viewer, 4, [] { return 1u; },
            [&](unsigned int) { numbers.push_back(viewer.getFrameStamp()->getFrameNumber()); });
        ASSERT_EQ(numbers.size(), 4u);
        for (std::size_t i = 1; i < numbers.size(); ++i)
            EXPECT_GT(numbers[i], numbers[i - 1]);
        EXPECT_GT(viewer.getFrameStamp()->getFrameNumber(), numbers.back());
    }

    struct CountCulls : osg::NodeCallback
    {
        int mCount = 0;

        void operator()(osg::Node* node, osg::NodeVisitor* nv) override
        {
            ++mCount;
            traverse(node, nv);
        }
    };

    TEST_F(MWRenderGpuSceneVk, culls_a_deferred_camera_with_its_scene_after_its_node_dies)
    {
        // A local map camera over its scene.
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setViewport(0, 0, 8, 8);
        camera->attach(osg::Camera::COLOR_BUFFER, new osg::Texture2D);
        osg::ref_ptr<osg::Group> scene = new osg::Group;
        scene->setInitialBound(osg::BoundingSphere(osg::Vec3f(), 1.f));
        osg::ref_ptr<CountCulls> culls = new CountCulls;
        scene->addCullCallback(culls);
        camera->addChild(scene);

        // A discovery frame deferred it; the next frame queues it.
        Clockwork::ViewRequests requests;
        requests.add({ camera, { scene }, 1 });
        EXPECT_TRUE(requests.pending());
        requests.restore();
        osg::ref_ptr<osg::Group> root = new osg::Group;
        Clockwork::attachRequests(requests.group(), *root);
        // The owner disables and strips the pending camera.
        camera->setNodeMask(0);
        camera->removeChildren(0, camera->getNumChildren());

        requests.restore();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        ASSERT_EQ(view->getRenderStage()->getPreRenderList().size(), 1u);
        // The GPU scene is reached through the camera's scene.
        EXPECT_EQ(culls->mCount, 1);

        // The cull took it, so later culls do not.
        EXPECT_EQ(requests.take(camera.get()), std::optional<unsigned int>(1));
        EXPECT_FALSE(requests.pending());
        EXPECT_EQ(requests.group().getNumChildren(), 0u);
        EXPECT_EQ(requests.take(camera.get()), std::nullopt);

        // A slow compile keeps its request and scene.
        requests.add({ camera, { scene }, 601 });
        requests.restore();
        EXPECT_EQ(requests.group().getNumChildren(), 1u);
        EXPECT_EQ(requests.take(camera.get()), std::optional<unsigned int>(601));
    }

    std::array<int, 4> pixelAt(const std::vector<std::byte>& pixels, std::uint32_t width, int x, int y)
    {
        std::array<int, 4> result{};
        for (int channel = 0; channel < 4; ++channel)
            result[channel] = std::to_integer<int>(pixels[(static_cast<std::size_t>(y) * width + x) * 4 + channel]);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, blits_rectangles_into_a_kept_target)
    {
        Device& value = shared();

        Scene scene(value);
        Clockwork::GuiPass gui(sceneDevice(value));
        Clockwork::BlitPass blit(sceneDevice(value));
        ASSERT_TRUE(blit.preparePipelines(scene.mShaders, VK_FORMAT_R8G8B8A8_UNORM));
        const auto builds = value.mCache->stats().mCreated;
        Clockwork::ViewTargets targets(sceneDevice(value));

        // Two by two: red, green over blue, white.
        osg::ref_ptr<osg::Image> pixels = new osg::Image;
        pixels->allocateImage(2, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE);
        const std::array<unsigned char, 16> colours{ 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255,
            255 };
        std::copy(colours.begin(), colours.end(), pixels->data());
        osg::ref_ptr<osg::Texture2D> source = new osg::Texture2D(pixels);
        source->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        source->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
        Clockwork::GuiFrame frame;
        gui.stage(source, frame);
        ASSERT_EQ(frame.mUploads.size(), 1u);
        value.mRing->begin(0);
        gui.prepare(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        ASSERT_TRUE(gui.hasImage(source));

        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const Clockwork::ViewTarget& target
            = targets.acquire(*texture, 8, 8, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED);
        Clockwork::ViewDesc view;
        view.mBlit = true;
        view.mX = 2;
        view.mY = 2;
        view.mWidth = 4;
        view.mHeight = 4;
        Clockwork::BlitDesc rectangle;
        rectangle.mSource = source;
        rectangle.mSourceRect = osg::Vec4f(0.f, 0.f, 1.f, 1.f);
        view.mBlits.push_back(rectangle);
        osg::ref_ptr<osg::Camera> first = new osg::Camera;
        targets.request(*texture, *first, false);
        value.mRing->begin(1);
        EXPECT_TRUE(blit.draw(view, target, !targets.initialized(texture), gui, scene.mShaders));
        targets.finish(*texture, *first);
        EXPECT_TRUE(targets.initialized(texture));
        targets.discard();
        EXPECT_FALSE(targets.initialized(texture));
        value.mRing->begin(1);
        EXPECT_TRUE(blit.draw(view, target, !targets.initialized(texture), gui, scene.mShaders));
        targets.finish(*texture, *first);
        value.mRing->submit({}, {});
        targets.submitted();
        value.mDevice->waitIdle();
        std::vector<std::byte> drawn = readLevel(value, 0, target.mColour, 0, 8 * 8 * 4);
        // The lower-left texel lands at the rectangle's lower-left.
        EXPECT_EQ(pixelAt(drawn, 8, 2, 2), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pixelAt(drawn, 8, 5, 5), (std::array<int, 4>{ 255, 255, 255, 255 }));
        EXPECT_EQ(pixelAt(drawn, 8, 0, 0)[3], 0);

        osg::ref_ptr<osg::Camera> second = new osg::Camera;
        targets.request(*texture, *first, false);
        targets.finish(*texture, *first);
        gui.registerTarget(texture, target.mColour);
        Clockwork::ViewDesc copied = view;
        copied.mBlits.front().mSource = texture;
        EXPECT_TRUE(Clockwork::readyBlits(copied, targets, gui));

        // Pending snapshots withhold pixels until all writes complete.
        targets.request(*texture, *second, false);
        EXPECT_FALSE(Clockwork::readyBlits(copied, targets, gui));
        targets.request(*texture, *first, false);
        EXPECT_FALSE(targets.next(*texture, *first));
        EXPECT_TRUE(targets.next(*texture, *second));
        EXPECT_EQ(readLevel(value, 0, target.mColour, 0, 8 * 8 * 4), drawn);
        targets.finish(*texture, *second);
        EXPECT_TRUE(Clockwork::readyBlits(copied, targets, gui));
        targets.submitted();

        // Pending masks block copies, including uploaded images.
        copied.mBlits.front().mMask = source;
        targets.request(*source, *first, false);
        EXPECT_FALSE(Clockwork::readyBlits(copied, targets, gui));
        copied.mBlits.front().mMask = nullptr;
        EXPECT_TRUE(Clockwork::readyBlits(copied, targets, gui));

        targets.request(*texture, *first, true);
        targets.request(*texture, *second, true);
        EXPECT_TRUE(targets.next(*texture, *first));
        EXPECT_FALSE(targets.next(*texture, *second));
        targets.finish(*texture, *first);
        EXPECT_FALSE(Clockwork::readyBlits(copied, targets, gui));
        EXPECT_TRUE(targets.next(*texture, *second));
        targets.finish(*texture, *second);
        EXPECT_TRUE(Clockwork::readyBlits(copied, targets, gui));

        // A kept target loads; the read returns the rectangle.
        view.mX = 0;
        view.mY = 0;
        view.mWidth = 2;
        view.mHeight = 2;
        osg::ref_ptr<osg::Image> image = new osg::Image;
        value.mRing->begin(1);
        EXPECT_TRUE(blit.draw(view, target, !targets.initialized(texture), gui, scene.mShaders));
        blit.read(view, target, *image);
        blit.submitted(value.mRing->submit({}, {}));
        value.mDevice->waitIdle();
        osg::ref_ptr<osg::Image> dropped = new osg::Image;
        value.mRing->begin(0);
        blit.read(view, target, *dropped);
        blit.discard();
        value.mRing->begin(0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        std::vector<Clockwork::ImageRead> finished;
        blit.poll(finished);
        ASSERT_EQ(finished.size(), 1u);
        EXPECT_EQ(finished[0].mImage, image);
        EXPECT_EQ(finished[0].mWidth, 2u);
        EXPECT_EQ(pixelAt(finished[0].mBytes, 2, 0, 0), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pixelAt(finished[0].mBytes, 2, 1, 1), (std::array<int, 4>{ 255, 255, 255, 255 }));
        drawn = readLevel(value, 0, target.mColour, 0, 8 * 8 * 4);
        EXPECT_EQ(pixelAt(drawn, 8, 0, 0), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pixelAt(drawn, 8, 2, 2), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pixelAt(drawn, 8, 5, 5), (std::array<int, 4>{ 255, 255, 255, 255 }));
        EXPECT_EQ(value.mCache->stats().mCreated, builds);
    }

    TEST_F(MWRenderGpuSceneVk, retries_unsubmitted_view_writes)
    {
        Device& value = shared();
        Clockwork::ViewTargets targets(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        osg::ref_ptr<osg::Camera> first = new osg::Camera;
        osg::ref_ptr<osg::Camera> second = new osg::Camera;
        targets.acquire(*texture, 8, 8, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED);
        targets.request(*texture, *first, false);
        targets.finish(*texture, *first);
        EXPECT_TRUE(targets.pending());
        EXPECT_FALSE(targets.pending(texture));
        EXPECT_NE(targets.ready(texture), nullptr);
        targets.discard();
        EXPECT_TRUE(targets.next(*texture, *first));
        EXPECT_EQ(targets.ready(texture), nullptr);
        targets.finish(*texture, *first);
        targets.submitted();
        EXPECT_FALSE(targets.pending());
        targets.discard();
        targets.request(*texture, *first, true);
        targets.request(*texture, *first, false);
        EXPECT_TRUE(targets.pending());
        EXPECT_TRUE(targets.next(*texture, *first));
        EXPECT_TRUE(targets.initialized(texture));
        EXPECT_EQ(targets.ready(texture), nullptr);
        targets.finish(*texture, *first);
        targets.submitted();
        EXPECT_FALSE(targets.pending());
        targets.request(*texture, *second, false);
        targets.finish(*texture, *second);
        targets.discard();
        EXPECT_TRUE(targets.pending());
        EXPECT_FALSE(targets.next(*texture, *first));
        EXPECT_TRUE(targets.next(*texture, *second));
        EXPECT_EQ(targets.ready(texture), nullptr);
        targets.finish(*texture, *second);
        targets.submitted();
        targets.discard();
        EXPECT_FALSE(targets.pending());
        EXPECT_NE(targets.ready(texture), nullptr);
        osg::ref_ptr<osg::Camera> expired = new osg::Camera;
        targets.request(*texture, *expired, false);
        EXPECT_TRUE(targets.pending());
        expired = nullptr;
        targets.request(*texture, *first, false);
        EXPECT_FALSE(targets.pending());
        osg::ref_ptr<osg::Texture2D> dead = new osg::Texture2D;
        targets.request(*dead, *first, false);
        targets.finish(*dead, *first);
        EXPECT_TRUE(targets.pending());
        dead = nullptr;
        targets.sweep();
        EXPECT_FALSE(targets.pending());
        targets.submitted();
        EXPECT_FALSE(targets.pending());
    }

    TEST_F(MWRenderGpuSceneVk, releases_unsubmitted_view_targets)
    {
        Device& value = shared();
        const auto slots = value.mSet->inUse();
        {
            Clockwork::ViewTargets targets(sceneDevice(value));
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
            osg::ref_ptr<osg::Texture2D> waiting = new osg::Texture2D;
            osg::ref_ptr<osg::Camera> camera = new osg::Camera;
            targets.request(*waiting, *camera, false);
            targets.acquire(*texture, 8, 8, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED);
            EXPECT_EQ(value.mSet->inUse(), slots + 1);
        }
        EXPECT_EQ(value.mSet->inUse(), slots);
        value.mSet->update();
    }

    TEST_F(MWRenderGpuSceneVk, keeps_a_colour_only_view_target)
    {
        Device& value = shared();

        Clockwork::ViewTargets targets(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const Clockwork::ViewTarget& frozen
            = targets.acquire(*texture, 16, 8, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED);
        ASSERT_NE(frozen.mColour.mImage, VK_NULL_HANDLE);
        EXPECT_EQ(frozen.mDepth.mImage, VK_NULL_HANDLE);
        const VkImage first = frozen.mColour.mImage;
        EXPECT_EQ(
            targets.acquire(*texture, 16, 8, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED).mColour.mImage, first);
        // Asking for depth replaces the target.
        const Clockwork::ViewTarget& drawn
            = targets.acquire(*texture, 16, 8, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_NE(drawn.mColour.mImage, first);
        EXPECT_NE(drawn.mDepth.mImage, VK_NULL_HANDLE);
        // The writes must flush while the views live.
        value.mSet->update();
    }

    TEST_F(MWRenderGpuSceneVk, stores_a_view_pass_depth)
    {
        EXPECT_EQ(Clockwork::viewDepthAttachment(Vulkan::ImageHandle{}).storeOp, VK_ATTACHMENT_STORE_OP_STORE);
    }
}
