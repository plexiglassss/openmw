#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/debug/debuglog.hpp>
#include <components/sceneutil/material.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/GraphicsContext>
#include <osg/Group>
#include <osg/Image>
#include <osg/Matrixf>
#include <osg/Program>
#include <osg/State>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgUtil/UpdateVisitor>

namespace MWRender::GpuSceneVkTest
{
    /// No static destructor outlives the validation layer.
    class Teardown : public testing::Environment
    {
    public:
        void TearDown() override;
    };

    Device& shared()
    {
        static Device value;
        static bool tried = false;
        if (tried)
            return value;
        tried = true;
        testing::AddGlobalTestEnvironment(new Teardown);
        try
        {
            Vulkan::InstanceOptions options;
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            bool selected = false;
            if (const char* entry = std::getenv("OPENMW_TEST_VULKAN_ENTRY"))
            {
                const std::string_view name(entry);
                if (name == "1.2" || name == "vulkan 1.2")
                    options.mEntry = Vulkan::Entry::Vulkan12;
                else if (name == "1.3" || name == "vulkan 1.3")
                    options.mEntry = Vulkan::Entry::Vulkan13;
                else if (name == "1.4" || name == "vulkan 1.4")
                    options.mEntry = Vulkan::Entry::Vulkan14;
                else
                    throw std::runtime_error("Invalid Vulkan test entry");
                selected = true;
            }
            if (const char* profile = std::getenv("OPENMW_TEST_VULKAN_PROFILE"))
            {
                options.mProfile = profile;
                if (!selected)
                    options.mEntry = Vulkan::Entry::Vulkan13;
            }
            value.mInstance = std::make_unique<Vulkan::Instance>(options);
            value.mDevice = std::make_unique<Vulkan::Device>(*value.mInstance);
            Vulkan::FrameOptions frameOptions;
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
            if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
            {
                // The retained Windows CPU trace completes a submission in 7.14s,
                // and other successful idle waits exceed 10s. Keep these functional
                // integration tests bounded without using the game's 5s hang budget.
                frameOptions.mWaitNanoseconds = 30'000'000'000ull;
                Log(Debug::Info) << "CPU Vulkan integration frame wait: " << frameOptions.mWaitNanoseconds << " ns";
            }
            value.mRing = std::make_unique<Vulkan::FrameRing>(*value.mDevice, frameOptions);
            value.mCache = std::make_unique<Vulkan::PipelineCache>(
                *value.mDevice, std::filesystem::temp_directory_path() / "openmw-test-cache");
            value.mLayouts = std::make_unique<Vulkan::Layouts>(*value.mDevice);
            value.mSet = std::make_unique<Vulkan::Set1>(*value.mDevice, *value.mLayouts, *value.mRing);
            value.mImages = std::make_unique<Vulkan::Images>(*value.mDevice, *value.mSet, *value.mRing);
        }
        catch (const std::exception& error)
        {
            value.mDevice.reset();
            value.mError = error.what();
        }
        return value;
    }

    namespace
    {
        // These tests check host logic alone.
        bool runsWithoutDevice()
        {
            static const std::set<std::string_view> names = {
                "bloom_gives_way_to_fog",
                "bounds_shared_texture_budgets",
                "caps_the_reflection_at_the_main_view",
                "confirms_a_winning_hi_z_switch",
                "confirms_cheaper_unsettled_trials",
                "copies_list_arrays_as_their_elements",
                "counts_the_sun_shadow_pass",
                "culls_a_deferred_camera_once_after_the_root_moves",
                "culls_a_deferred_camera_with_its_scene_after_its_node_dies",
                "describes_the_reflection_camera",
                "draws_opaque_debug_geometry_first",
                "fits_the_reflection_screen_to_its_texels",
                "gives_the_game_frame_after_loading_frames_its_own_number",
                "ignores_single_slow_samples",
                "ignores_warm_up_frames",
                "keeps_each_mode_while_turning",
                "keeps_hi_z_for_hidden_casters",
                "keeps_hi_z_off_without_statistics",
                "keeps_hi_z_through_cost_ties",
                "keeps_hi_z_where_it_hides_most",
                "keeps_queued_colour_format",
                "keeps_queued_occlusion_policy",
                "names_light_depth_slices",
                "names_the_shadow_cascades",
                "picks_a_cascade_by_its_unwarped_box",
                "predicts_each_hi_z_mode_from_the_other",
                "prepares_present_without_scene",
                "preserves_bomb_clone_force",
                "preserves_early_depth_consumers",
                "pulls_navigation_meshes_toward_the_eye",
                "rejects_stale_and_invalid_samples",
                "rejects_unknown_particle_operators",
                "retries_lost_hi_z_probes",
                "reverts_a_losing_hi_z_switch",
                "selects_classic_colour_precision",
                "settles_trials_on_shadowed_totals",
                "stores_a_view_pass_depth",
                "switches_off_where_hi_z_hides_little",
                "switches_within_frames_of_view_jumps",
                "takes_a_view_s_values_from_its_root_and_camera",
                "turns_into_another_scene_once",
                "updates_rigs_before_a_probe_frame_culls_them",
            };
            return names.contains(testing::UnitTest::GetInstance()->current_test_info()->name());
        }
    }

    void MWRenderGpuSceneVk::SetUp()
    {
        const Device& value = shared();
        if (value.mInstance != nullptr)
        {
            mErrors = vuidMessages(*value.mInstance);
            mHazards = syncHazards(*value.mInstance);
        }
        if (value.mDevice == nullptr && !runsWithoutDevice())
            GTEST_SKIP() << value.mError;
    }

    void MWRenderGpuSceneVk::TearDown()
    {
        const Device& value = shared();
        if (value.mInstance == nullptr)
            return;
        EXPECT_EQ(vuidMessages(*value.mInstance), mErrors);
        EXPECT_EQ(syncHazards(*value.mInstance), mHazards);
    }

    void Teardown::TearDown()
    {
        Device& value = shared();
        value.mImages.reset();
        value.mSet.reset();
        value.mLayouts.reset();
        value.mCache.reset();
        value.mRing.reset();
        value.mDevice.reset();
        value.mInstance.reset();
    }

    Shader::SpirvTarget deviceTarget(const Device& value)
    {
        switch (value.mDevice->caps().mEntry)
        {
            case Vulkan::Entry::Vulkan14:
                return Shader::SpirvTarget::Vulkan14;
            case Vulkan::Entry::Vulkan13:
                return Shader::SpirvTarget::Vulkan13;
            case Vulkan::Entry::Vulkan12:
                return Shader::SpirvTarget::Vulkan12;
        }
        return Shader::SpirvTarget::Vulkan14;
    }

    Clockwork::SceneDevice sceneDevice(Device& value)
    {
        return sceneDevice(value, deviceTarget(value));
    }

    Clockwork::SceneDevice sceneDevice(Device& value, Shader::SpirvTarget target)
    {
        Clockwork::SceneDevice device;
        device.mDevice = value.mDevice.get();
        device.mRing = value.mRing.get();
        device.mLayouts = value.mLayouts.get();
        device.mImages = value.mImages.get();
        device.mSet = value.mSet.get();
        device.mCache = value.mCache.get();
        device.mCachePath = std::filesystem::temp_directory_path() / "openmw-test-cache";
        device.mTarget = target;
        return device;
    }

    void setTransparency(osg::StateSet& state, float alpha, float fade, osg::StateAttribute::OverrideValue mode)
    {
        state.addUniform(new osg::Uniform("alpha", alpha), mode);
        state.addUniform(new osg::Uniform("actorFade", fade), mode);
    }

    TransparencySurface makeSurface(osg::Program& program, osg::Texture2D* texture, float left, float materialAlpha,
        SceneUtil::VertexColorModes mode, float alpha, float fade, float alphaRef, bool live)
    {
        TransparencySurface result;
        result.mRoot = new osg::Group;
        osg::ref_ptr<osg::Group> liveRoot = new osg::Group;
        result.mGeometry = osg::createTexturedQuadGeometry(
            osg::Vec3(left, -80.f, 0.f), osg::Vec3(24.f, 0.f, 0.f), osg::Vec3(0.f, 160.f, 0.f));
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse({ 1.f, 1.f, 1.f, materialAlpha });
        material->setVertexColorMode(mode);

        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(result.mGeometry->getVertexArray()->getNumElements());
        std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, 0.8f));
        result.mGeometry->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        osg::StateSet* state = result.mGeometry->getOrCreateStateSet();
        state->setAttributeAndModes(&program, osg::StateAttribute::ON);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->addUniform(new osg::Uniform("alphaRef", alphaRef));
        state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        if (texture != nullptr)
        {
            state->setTextureAttributeAndModes(0, texture, osg::StateAttribute::ON);
            state->addUniform(new osg::Uniform("diffuseMap", 0));
        }
        if (live)
        {
            result.mUpdater = new TestTransparencyUpdater(alpha, fade);
            liveRoot->setUpdateCallback(result.mUpdater);
        }
        liveRoot->addChild(result.mGeometry);
        result.mRoot->addChild(liveRoot);
        return result;
    }

    void cullFrame(osg::Node& root, osgUtil::SceneView& view, unsigned int frame, double simulationTime)
    {
        view.getFrameStamp()->setFrameNumber(frame);
        view.getFrameStamp()->setSimulationTime(simulationTime);
        osgUtil::UpdateVisitor update;
        update.setFrameStamp(view.getFrameStamp());
        update.setTraversalNumber(frame);
        root.accept(update);
        view.cull();
    }

    RenderedScene renderScene(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, bool withDepth, bool firstPerson, bool wireframe, std::vector<std::byte>* depthPixels,
        const std::function<void(Clockwork::DrawPass&)>& adjust, VkFormat format)
    {
        withDepth = withDepth || firstPerson || depthPixels != nullptr;
        constexpr float clearAlpha = 0.73f;
        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sTransparencyWidth;
        options.mHeight = sTransparencyHeight;
        const Vulkan::ImageHandle target = Vulkan::createTarget(*value.mDevice, options, "transparency test");
        Vulkan::ImageHandle depthTarget;
        if (withDepth)
        {
            Vulkan::TargetOptions depthOptions;
            depthOptions.mFormat = VK_FORMAT_D32_SFLOAT;
            depthOptions.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            if (depthPixels != nullptr)
                depthOptions.mUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            depthOptions.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            depthOptions.mWidth = sTransparencyWidth;
            depthOptions.mHeight = sTransparencyHeight;
            depthTarget = Vulkan::createTarget(*value.mDevice, depthOptions, "depth state test");
        }

        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (withDepth)
            imageBarrier(commands, depthTarget.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

        VkRenderingAttachmentInfo colour{};
        colour.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colour.imageView = target.mView;
        colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colour.clearValue.color.float32[3] = clearAlpha;
        VkRenderingAttachmentInfo depth{};
        depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth.imageView = depthTarget.mView;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = depthPixels != nullptr ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.clearValue.depthStencil.depth = 0;
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea = { { 0, 0 }, { sTransparencyWidth, sTransparencyHeight } };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colour;
        rendering.pDepthAttachment = withDepth ? &depth : nullptr;
        value.mDevice->commands().beginRendering(commands, &rendering);
        const VkViewport viewport{ 0, static_cast<float>(sTransparencyHeight), static_cast<float>(sTransparencyWidth),
            -static_cast<float>(sTransparencyHeight), 0, 1 };
        const VkRect2D scissor{ { 0, 0 }, { sTransparencyWidth, sTransparencyHeight } };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);

        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 10.f;
        pass.mScene.mFogEnd = 100.f;
        pass.mScene.mUnderwaterFogStart = 10.f;
        pass.mScene.mUnderwaterFogEnd = 100.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        pass.mScene.mWireframe = wireframe;
        pass.mScene.mPipelines = scene.mPipelines;
        pass.mColourFormat = options.mFormat;
        pass.mDepthFormat = withDepth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
        pass.mWidth = sTransparencyWidth;
        pass.mHeight = sTransparencyHeight;
        if (adjust)
            adjust(pass);
        scene.mScene->draw(pass);
        value.mDevice->commands().endRendering(commands);
        Vulkan::ImageHandle armsTarget;
        if (firstPerson)
        {
            Vulkan::TargetOptions armsOptions;
            armsOptions.mFormat = VK_FORMAT_D32_SFLOAT;
            armsOptions.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            armsOptions.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            armsOptions.mWidth = sTransparencyWidth;
            armsOptions.mHeight = sTransparencyHeight;
            armsTarget = Vulkan::createTarget(*value.mDevice, armsOptions, "first person test");
            drawFirstPerson(value.mDevice->commands(), commands, *scene.mScene, target, armsTarget,
                { sTransparencyWidth, sTransparencyHeight }, pass);
        }
        const std::uint32_t draws = GpuSceneVkFixture::drawCount(*scene.mScene);
        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mDevice->waitIdle();

        RenderedScene result;
        const std::uint32_t texel = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        result.mPixels = readLevel(
            value, (slot + 1) % Vulkan::sFramesInFlight, target, 0, sTransparencyWidth * sTransparencyHeight * texel);
        if (depthPixels != nullptr)
            *depthPixels = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, depthTarget, 0,
                sTransparencyWidth * sTransparencyHeight * sizeof(float), VK_IMAGE_ASPECT_DEPTH_BIT, 0,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        result.mDraws = draws;
        Vulkan::destroyTarget(*value.mDevice, target);
        Vulkan::destroyTarget(*value.mDevice, depthTarget);
        Vulkan::destroyTarget(*value.mDevice, armsTarget);
        return result;
    }

    void expectAlpha(const RenderedScene& scene, std::size_t column, std::size_t row, float expected)
    {
        const int actual = std::to_integer<int>(scene.mPixels[(row * sTransparencyWidth + column) * 4 + 3]);
        EXPECT_NEAR(actual, std::lround(expected * 255.f), 1);
    }

    void expectRgb(
        const RenderedScene& scene, std::size_t column, std::size_t row, const std::array<unsigned char, 3>& expected)
    {
        for (std::size_t channel = 0; channel < expected.size(); ++channel)
        {
            const int actual = std::to_integer<int>(scene.mPixels[(row * sTransparencyWidth + column) * 4 + channel]);
            EXPECT_NEAR(actual, static_cast<int>(expected[channel]), 1);
        }
    }

    void expectWorldAlpha(const RenderedScene& scene, float x, float y, float expected)
    {
        const float u = (x + 100.f) / 200.f;
        const float v = (100.f - y) / 200.f;
        const std::size_t column
            = std::min<std::size_t>(sTransparencyWidth - 1, static_cast<std::size_t>(u * sTransparencyWidth));
        const std::size_t row
            = std::min<std::size_t>(sTransparencyHeight - 1, static_cast<std::size_t>(v * sTransparencyHeight));
        expectAlpha(scene, column, row, expected);
    }

    osg::ref_ptr<osg::Geometry> makeBound(float x)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back(osg::Vec3f(x - 1.f, -1.f, -1.f));
        vertices->push_back(osg::Vec3f(x + 1.f, 1.f, 1.f));
        geometry->setVertexArray(vertices);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_LINES, 0, 2));
        return geometry;
    }

    osg::ref_ptr<osg::Geometry> makeTriangles(std::size_t count, float first)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        for (std::size_t i = 0; i < count; ++i)
        {
            vertices->push_back({ first + static_cast<float>(i), static_cast<float>(i % 3 == 1), 0.f });
            normals->push_back({ 0.f, 0.f, 1.f });
        }
        geometry->setVertexArray(vertices);
        geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(count)));
        return geometry;
    }

    osg::ref_ptr<SceneUtil::RigGeometry> makeRig(osg::Program& program, bool ordered)
    {
        osg::ref_ptr<osg::Geometry> source = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back({ 0.f, 0.f, 0.f });
        vertices->push_back({ 1.f, 0.f, 0.f });
        vertices->push_back({ 0.f, 1.f, 0.f });
        source->setVertexArray(vertices);
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(3);
        std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
        source->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        source->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));

        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setSourceGeometry(source);
        std::vector<SceneUtil::RigGeometry::BoneInfo> bones(1);
        bones[0].mName = "bone";
        bones[0].mBoundSphere = osg::BoundingSpheref({ 0.5f, 0.5f, 0.f }, 1.f);
        bones[0].mInvBindMatrix.makeIdentity();
        rig->setBoneInfo(std::move(bones));
        rig->setInfluences({ { { 0, 1.f } }, { { 0, 1.f } }, { { 0, 1.f } } });
        rig->getOrCreateStateSet()->setAttributeAndModes(&program, osg::StateAttribute::ON);
        if (ordered)
            rig->getOrCreateStateSet()->setRenderBinDetails(0, "DepthSortedBin");
        return rig;
    }

    osg::ref_ptr<osg::StateSet> makeBin(int number, const std::string& name, bool nested)
    {
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setRenderBinDetails(number, name, osg::StateSet::USE_RENDERBIN_DETAILS);
        state->setNestRenderBins(nested);
        return state;
    }

    osg::ref_ptr<osgUtil::SceneView> makeCullView(osg::Node& root)
    {
        osg::ref_ptr<osgUtil::SceneView> view = new osgUtil::SceneView;
        osg::ref_ptr<osg::State> state = new osg::State;
        state->setContextID(osg::GraphicsContext::createNewContextID());
        view->setDefaults(0);
        view->setState(state);
        view->setFrameStamp(new osg::FrameStamp);
        view->setViewport(0, 0, 640, 640);
        view->setProjectionMatrixAsOrtho(-100.f, 100.f, -100.f, 100.f, -100.f, 100.f);
        view->setViewMatrix(osg::Matrixd::identity());
        view->setSceneData(&root);
        return view;
    }

    std::uint32_t syncHazards(const Vulkan::Instance& instance)
    {
        std::uint32_t result = 0;
        for (const Vulkan::DebugMessage& message : instance.messages())
            if (message.mId.find("SYNC-HAZARD") != std::string::npos)
                result += message.mCount;
        return result;
    }

    std::uint32_t vuidMessages(const Vulkan::Instance& instance)
    {
        std::uint32_t result = 0;
        for (const Vulkan::DebugMessage& message : instance.messages())
            if (message.mId.starts_with("VUID-"))
                result += message.mCount;
        return result;
    }

    osg::ref_ptr<osg::Image> makeImage()
    {
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->allocateImage(4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE);
        std::memset(image->data(), 0x80, std::size_t{ 4 } * 4 * 4);
        return image;
    }

    osg::ref_ptr<osg::Image> makePixels(
        int width, int height, unsigned int format, const std::vector<unsigned char>& pixels)
    {
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->allocateImage(width, height, 1, format, GL_UNSIGNED_BYTE);
        std::memcpy(image->data(), pixels.data(), pixels.size());
        return image;
    }

    osg::ref_ptr<osg::Texture2D> makeTexture(osg::Image* image)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
        texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        return texture;
    }

    int bayerRank(std::size_t column, std::size_t row)
    {
        constexpr std::array<int, 16> ranks{ 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
        return ranks[column % 4 + row % 4 * 4];
    }

    void setUnitAlpha(TransparencySurface& surface)
    {
        auto& colours = *static_cast<osg::Vec4Array*>(surface.mGeometry->getColorArray());
        std::fill(colours.begin(), colours.end(), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        colours.dirty();
        setTransparency(*surface.mGeometry->getOrCreateStateSet(), 1.f, 1.f, osg::StateAttribute::ON);
    }

    DepthTargets makeTargets(Device& value, std::uint32_t width, std::uint32_t height, VkFormat format, VkFormat colour)
    {
        DepthTargets result;
        Vulkan::TargetOptions options;
        options.mFormat = colour;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = width;
        options.mHeight = height;
        result.mColour = Vulkan::createTarget(*value.mDevice, options, "depth test colour");

        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (format == VK_FORMAT_D32_SFLOAT_S8_UINT)
            options.mAspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        result.mDepth = Vulkan::createTarget(*value.mDevice, options, "depth test source");

        options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        result.mOpaque = Vulkan::createTarget(*value.mDevice, options, "depth test snapshot");
        return result;
    }

    void dropTargets(Device& value, const DepthTargets& targets)
    {
        Vulkan::destroyTarget(*value.mDevice, targets.mColour);
        Vulkan::destroyTarget(*value.mDevice, targets.mDepth);
        Vulkan::destroyTarget(*value.mDevice, targets.mOpaque);
    }

    SampledTargets makeSampledTargets(
        Device& value, const DepthTargets& resolved, VkSampleCountFlagBits samples, VkFormat normals)
    {
        SampledTargets result;
        Vulkan::TargetOptions options;
        options.mFormat = resolved.mColour.mFormat;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        options.mWidth = resolved.mColour.mWidth;
        options.mHeight = resolved.mColour.mHeight;
        options.mSamples = samples;
        result.mColour = Vulkan::createTarget(*value.mDevice, options, "sampled test colour");
        if (normals != VK_FORMAT_UNDEFINED)
        {
            options.mFormat = normals;
            result.mNormals = Vulkan::createTarget(*value.mDevice, options, "sampled test normals");
        }
        options.mFormat = resolved.mDepth.mFormat;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mAspect = Vulkan::depthAspects(options.mFormat);
        result.mDepth = Vulkan::createTarget(*value.mDevice, options, "sampled test depth");
        return result;
    }

    void dropSampledTargets(Device& value, const SampledTargets& targets)
    {
        Vulkan::destroyTarget(*value.mDevice, targets.mColour);
        Vulkan::destroyTarget(*value.mDevice, targets.mDepth);
        Vulkan::destroyTarget(*value.mDevice, targets.mNormals);
    }

    DepthFrame renderDepth(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame, std::size_t slot,
        const DepthTargets& targets, bool ready)
    {
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);

        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 10.f;
        pass.mScene.mFogEnd = 100.f;
        pass.mScene.mUnderwaterFogStart = 10.f;
        pass.mScene.mUnderwaterFogEnd = 100.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        pass.mScene.mPipelines = scene.mPipelines;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, clear, pass, ready,
            false);
        const std::uint32_t draws = GpuSceneVkFixture::drawCount(*scene.mScene);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mDevice->waitIdle();

        DepthFrame result;
        result.mPixels = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0,
            targets.mColour.mWidth * targets.mColour.mHeight * 4);
        result.mWidth = targets.mColour.mWidth;
        result.mHeight = targets.mColour.mHeight;
        result.mDraws = draws;
        return result;
    }

    void expectPixel(const DepthFrame& frame, float x, float y, float expected)
    {
        const std::size_t column = std::min<std::size_t>(frame.mWidth - 1, static_cast<std::size_t>(x * frame.mWidth));
        const std::size_t row = std::min<std::size_t>(frame.mHeight - 1, static_cast<std::size_t>(y * frame.mHeight));
        const int actual = std::to_integer<int>(frame.mPixels[(row * frame.mWidth + column) * 4 + 3]);
        EXPECT_NEAR(actual, std::lround(expected * 255.f), 2) << x << ',' << y;
    }

    osg::ref_ptr<osg::Program> makeDepthProgram(Scene& scene, bool soft, bool textured)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = textured ? "1" : "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["particle"] = soft ? "1" : "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = soft ? "1" : "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    osg::ref_ptr<osg::Camera> makeShadowCamera(int cascade, int size)
    {
        osg::ref_ptr<osg::Texture2D> depth = new osg::Texture2D;
        depth->setTextureSize(size, size);
        depth->setInternalFormat(GL_DEPTH_COMPONENT);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setName("ShadowCamera");
        if (cascade >= 0)
            camera->setUserValue("clockworkShadowMap", cascade);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF_INHERIT_VIEWPOINT);
        camera->setNodeMask(Mask_RenderToTexture);
        camera->setCullMask(Mask_Scene | Mask_Object | Mask_Static);
        camera->setViewport(0, 0, size, size);
        camera->attach(osg::Camera::DEPTH_BUFFER, depth);
        return camera;
    }

    void placeSurface(TransparencySurface& surface, float x, float z, float low, float high)
    {
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        const float scale = -z;
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = (vertex.x() < 12.f ? x - 0.12f : x + 0.12f) * scale;
            vertex.y() = (vertex.y() < 0.f ? low : high) * scale;
            vertex.z() = z;
        }
        vertices.dirty();
        surface.mGeometry->dirtyBound();
    }

    osg::ref_ptr<osgUtil::SceneView> makeDepthView(osg::Node& root)
    {
        osg::ref_ptr<osgUtil::SceneView> view = new osgUtil::SceneView;
        osg::ref_ptr<osg::State> state = new osg::State;
        state->setContextID(osg::GraphicsContext::createNewContextID());
        view->setDefaults(0);
        view->setState(state);
        view->setFrameStamp(new osg::FrameStamp);
        view->setViewport(0, 0, 640, 640);
        view->setProjectionMatrixAsFrustum(-1.f, 1.f, -1.f, 1.f, 1.f, 100.f);
        view->setViewMatrix(osg::Matrixd::identity());
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        view->setSceneData(&root);
        return view;
    }

    void setDepthBin(TransparencySurface& surface, int number, bool nested)
    {
        osg::StateSet* state = surface.mGeometry->getOrCreateStateSet();
        state->setRenderBinDetails(number, "TraversalOrderBin", osg::StateSet::USE_RENDERBIN_DETAILS);
        state->setNestRenderBins(nested);
    }

    osg::ref_ptr<osg::Program> makeColdProgram(Scene& scene)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    TransparencySurface makeColdSurface(osg::Program& program, float left, float alpha)
    {
        TransparencySurface result
            = makeSurface(program, nullptr, left, alpha, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        return result;
    }

    SurfaceChunk makeSurfaceChunk(Scene& scene, const TransparencySurface& surface)
    {
        SurfaceChunk result;
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        if (source == nullptr)
            return result;
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        result.mInstances = instances.size();
        result.mNode = scene.mScene->createChunk(
            std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
        return result;
    }

    osg::ref_ptr<osg::Node> makeBornChunk(Scene& scene, const TransparencySurface& surface)
    {
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        if (source == nullptr)
            return nullptr;
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        for (GpuSceneVkFixture::SceneInstance& instance : instances)
            instance.mBorn = scene.mScene->fadeClock();
        return scene.mScene->createChunk(
            std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
    }

    void advanceFadeFrames(GpuScene& scene, float seconds)
    {
        // The clock moves at most 50 ms a frame.
        const int frames = static_cast<int>(std::ceil(seconds / 0.05f));
        for (int i = 0; i < frames; ++i)
            scene.advanceFades(seconds / static_cast<float>(frames));
    }

    void imageBarrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to,
        VkImageAspectFlags aspect, std::uint32_t layer)
    {
        VkImageMemoryBarrier2 barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, layer, 1 };

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        shared().mDevice->commands().pipelineBarrier(commands, &dependency);
    }

    std::vector<std::byte> readLevel(Device& value, std::size_t frame, const Vulkan::ImageHandle& handle,
        std::uint32_t level, std::uint32_t bytes, VkImageAspectFlags aspect, std::uint32_t layer, VkImageLayout layout)
    {
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        Vulkan::check(vmaCreateBuffer(value.mDevice->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped),
            "vmaCreateBuffer");

        value.mRing->begin(frame);
        const VkImageAspectFlags aspects = (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0
            ? Vulkan::depthAspects(handle.mFormat)
            : aspect;
        imageBarrier(
            value.mRing->commands(), handle.mImage, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects, layer);
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.imageSubresource = { aspect, level, layer, 1 };
        region.imageExtent = { std::max(1u, handle.mWidth >> level), std::max(1u, handle.mHeight >> level),
            std::max(1u, handle.mDepth >> level) };
        VkCopyImageToBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
        copy.srcImage = handle.mImage;
        copy.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copy.dstBuffer = buffer;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyImageToBuffer(value.mRing->commands(), &copy);
        imageBarrier(
            value.mRing->commands(), handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, aspects, layer);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        Vulkan::check(vmaInvalidateAllocation(value.mDevice->allocator(), memory, 0, bytes), "vmaInvalidateAllocation");
        std::vector<std::byte> result(bytes);
        std::memcpy(result.data(), mapped.pMappedData, bytes);
        vmaDestroyBuffer(value.mDevice->allocator(), buffer, memory);
        return result;
    }

    std::vector<std::uint32_t> readArena(Device& value, const GpuSceneVkFixture::Arena& arena, VkDeviceSize bytes)
    {
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        Vulkan::check(vmaCreateBuffer(value.mDevice->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped),
            "vmaCreateBuffer");

        value.mRing->begin(0);
        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.size = bytes;
        VkCopyBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        copy.srcBuffer = arena.mBuffer;
        copy.dstBuffer = buffer;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyBuffer(value.mRing->commands(), &copy);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        Vulkan::check(vmaInvalidateAllocation(value.mDevice->allocator(), memory, 0, bytes), "vmaInvalidateAllocation");
        std::vector<std::uint32_t> result(static_cast<std::size_t>(bytes) / sizeof(std::uint32_t));
        std::memcpy(result.data(), mapped.pMappedData, static_cast<std::size_t>(bytes));
        vmaDestroyBuffer(value.mDevice->allocator(), buffer, memory);
        return result;
    }

    Shader::ShaderManager::DefineMap shadowDefines(unsigned int cascades)
    {
        std::string list;
        for (unsigned int cascade = 0; cascade < cascades; ++cascade)
        {
            if (cascade != 0)
                list += ',';
            list += std::to_string(cascade);
        }
        return { { "shadows_enabled", "1" }, { "shadow_texture_unit_list", list }, { "perspectiveShadowMaps", "1" },
            { "useShadowDebugOverlay", "0" }, { "disableNormalOffsetShadows", "1" }, { "shadowNormalOffset", "0.0" },
            { "limitShadowMapDistance", "0" }, { "localShadows", "1" }, { "localWorldShadows", "1" },
            { "localWorldFaceSize", "256" }, { "localWorldFaceTan", "1.032258" }, { "sunShadowSoftness", "1" },
            { "distantShadows", "0" }, { "farShadows", "0" } };
    }

    osg::ref_ptr<osg::Program> makeGroundcoverProgram(Scene& scene)
    {
        for (const TestingOpenMW::ShaderTemplate& entry : TestingOpenMW::shaderTemplates())
        {
            if (entry.mVertex.find("groundcover") == std::string::npos)
                continue;
            Shader::ShaderManager::DefineMap defines = entry.mDefines;
            defines["normalMap"] = "0";
            // Grass is alpha tested, so the prepass runs this fragment.
            defines["alphaFunc"] = std::to_string(osg::AlphaFunc::GREATER);
            defines["groundcoverFadeStart"] = "1800.0";
            defines["groundcoverFadeEnd"] = "2000.0";
            defines["groundcoverStompMode"] = "0";
            defines["groundcoverStompIntensity"] = "0";
            return scene.mShaders.getProgram("groundcover", defines, nullptr, {}, entry.mCapabilities);
        }
        return nullptr;
    }

    std::vector<osg::ref_ptr<osg::Program>> castingPrograms(Scene& scene, bool blocker, bool grass, bool colour)
    {
        std::vector<osg::ref_ptr<osg::Program>> programs;
        for (int function = GL_NEVER; function <= GL_ALWAYS; ++function)
        {
            // Both stages take one define map.
            const Shader::ShaderManager::DefineMap defines{ { "alphaFunc", std::to_string(function) },
                { "alphaToCoverage", "0" }, { "adjustCoverage", "1" }, { "useGPUShader4", "0" },
                { "cascadeBlocker", blocker ? "1" : "0" }, { "groundcoverCaster", grass ? "1" : "0" },
                { "casterColour", colour ? "1" : "0" } };
            programs.push_back(scene.mShaders.getProgram(scene.mShaders.getShader("shadowcasting.vert", defines),
                scene.mShaders.getShader("shadowcasting.frag", defines), nullptr, {},
                Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial));
        }
        return programs;
    }

    SceneUtil::CasterPrograms casterPrograms(Scene& scene, bool blocker, bool grass, bool colour)
    {
        SceneUtil::CasterPrograms programs;
        programs.mCasting = castingPrograms(scene);
        if (blocker)
            programs.mBlocker = castingPrograms(scene, true);
        if (grass)
            programs.mGrass = castingPrograms(scene, false, true);
        if (colour)
        {
            programs.mColour = castingPrograms(scene, false, false, true);
            programs.mGrassColour = castingPrograms(scene, false, true, true);
        }
        return programs;
    }

    CasterScene::CasterScene(
        Device& value, const Shader::ShaderManager::DefineMap& extra, bool blocker, bool grass, bool colour)
        : Scene(value, extra)
    {
        mScene->setCasterPrograms(casterPrograms(*this, blocker, grass, colour));
    }

    osg::ref_ptr<osg::Program> makeReceiverProgram(Scene& scene, bool textured, bool perPixel)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = textured ? "1" : "0";
        if (textured)
            object.mDefines["alphaFunc"] = "516";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = perPixel ? "1" : "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    osg::ref_ptr<osg::Program> makeWaterProgram(Scene& scene, bool refraction)
    {
        Shader::ShaderManager::DefineMap defines;
        defines["waterRefraction"] = refraction ? "1" : "0";
        defines["rainRippleDetail"] = "0";
        defines["rippleMapWorldScale"] = "2.5";
        defines["rippleMapSize"] = "1024.0";
        defines["rippleMapUnit"] = "4";
        defines["sunlightScattering"] = "0";
        defines["wobblyShores"] = "0";
        return scene.mShaders.getProgram("water", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
    }

    osg::ref_ptr<osg::Group> makeQuadNode(osg::Program& program, const osg::Vec3f& corner, const osg::Vec3f& across,
        const osg::Vec3f& along, osg::Texture2D* texture, unsigned int mask)
    {
        osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(corner, across, along);
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(geometry->getVertexArray()->getNumElements());
        std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
        geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse({ 1.f, 1.f, 1.f, 1.f });
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        osg::StateSet* state = geometry->getOrCreateStateSet();
        state->setAttributeAndModes(&program, osg::StateAttribute::ON);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->addUniform(new osg::Uniform("alphaRef", 0.5f));
        if (texture != nullptr)
        {
            state->setTextureAttributeAndModes(0, texture, osg::StateAttribute::ON);
            state->addUniform(new osg::Uniform("diffuseMap", 0));
            state->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.5f), osg::StateAttribute::ON);
        }
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(geometry);
        root->setNodeMask(mask);
        return root;
    }

    osg::ref_ptr<osg::Group> makeShadowQuad(
        osg::Program& program, float height, float extent, osg::Texture2D* texture, unsigned int mask)
    {
        return makeQuadNode(program, osg::Vec3f(-extent, -extent, height), osg::Vec3f(2.f * extent, 0.f, 0.f),
            osg::Vec3f(0.f, 2.f * extent, 0.f), texture, mask);
    }

    osg::Matrixd shadowEye(float height)
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0., 0., 60. + height), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
    }

    ShadowFixture makeShadowFixture(Scene& scene, osg::Texture2D* casterTexture, bool caster, float casterHeight,
        std::uint32_t mainWidth, osg::Program* floorProgram, osg::Texture2D* floorTexture, osg::Texture2D* floorNormals)
    {
        ShadowFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> receiver
            = floorProgram != nullptr ? osg::ref_ptr<osg::Program>(floorProgram) : makeReceiverProgram(scene, false);
        EXPECT_NE(receiver, nullptr);
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*receiver, 0.f, sShadowExtent, floorTexture, Mask_Static);
        if (floorNormals != nullptr)
        {
            osg::StateSet* state = floor->getChild(0)->getOrCreateStateSet();
            state->setTextureAttributeAndModes(1, floorNormals, osg::StateAttribute::ON);
            state->addUniform(new osg::Uniform("normalMap", 1));
        }
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        if (caster)
        {
            osg::ref_ptr<osg::Program> above = makeReceiverProgram(scene, casterTexture != nullptr);
            EXPECT_NE(above, nullptr);
            osg::ref_ptr<osg::Group> node
                = makeShadowQuad(*above, casterHeight, sCasterExtent, casterTexture, Mask_Object);
            scene.mScene->capture(*node, GpuProducer::Animation, Mask_Object);
            shared->addChild(node);
        }

        const float lift = std::max(casterHeight - sCasterHeight, 0.f);
        result.mCascade = makeShadowCamera(0, static_cast<int>(sCascadeWidth));
        result.mCascade->setViewMatrix(shadowEye(lift));
        result.mCascade->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 120. + lift);
        result.mCascade->setCullingMode(result.mCascade->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        result.mCascade->addChild(shared);

        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mRoot->addChild(result.mCascade);

        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(mainWidth), static_cast<int>(mainWidth));
        result.mView->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 120. + lift);
        result.mView->setViewMatrix(shadowEye(lift));
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    std::optional<ShadowViews> captureShadowViews(osgUtil::SceneView& view, const osg::Camera& cascade)
    {
        osgUtil::RenderStage* const main = view.getRenderStage();
        if (main == nullptr)
            return std::nullopt;
        ShadowViews result;
        result.mMain = Clockwork::describeView(*main, view.getProjectionMatrix(), view.getCamera());
        for (const auto& [order, stage] : main->getPreRenderList())
            if (stage->getCamera() == &cascade)
            {
                result.mCascade = Clockwork::describeView(*stage, cascade.getProjectionMatrix(), view.getCamera());
                return result;
            }
        return std::nullopt;
    }

    Vulkan::ImageHandle makeCascadeTarget(Device& value, std::uint32_t width)
    {
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = width;
        options.mHeight = width;
        return Vulkan::createTarget(*value.mDevice, options, "cascade test depth");
    }

    Vulkan::ImageHandle makeBlockerTarget(Device& value, std::optional<bool> colour)
    {
        if (!colour.value_or(value.mDevice->caps().mFloatBlend))
            return makeCascadeTarget(value);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R32_SFLOAT;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = sCascadeWidth;
        options.mHeight = sCascadeWidth;
        return Vulkan::createTarget(*value.mDevice, options, "cascade test blockers");
    }

    Clockwork::DrawPass makeShadowPass(std::uint32_t width, std::uint32_t height)
    {
        Clockwork::DrawPass pass;
        pass.mScene.mSunPosition = { 0.f, 0.f, 1.f, 0.f };
        pass.mScene.mSunAmbient = { 0.2f, 0.2f, 0.2f, 1.f };
        pass.mScene.mSunDiffuse = { 0.6f, 0.6f, 0.6f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 1000.f;
        pass.mScene.mFogEnd = 2000.f;
        pass.mScene.mUnderwaterFogStart = 1000.f;
        pass.mScene.mUnderwaterFogEnd = 2000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 120.f;
        pass.mWidth = width;
        pass.mHeight = height;
        return pass;
    }

    ShadowRender renderShadowFrame(Device& value, Scene& scene, const ShadowViews& views,
        const Vulkan::ImageHandle& cascade, const Clockwork::ShadowCasting& casting, bool bind, std::uint32_t mainWidth,
        float depth, std::vector<std::byte>* cells, std::vector<std::byte>* summed, const HorizonSetup* horizon,
        VkSampleCountFlagBits samples, const std::function<void(Clockwork::DrawPass&)>& adjust,
        const Vulkan::ImageHandle* blockers, std::vector<std::byte>* layer, std::size_t slots, unsigned int frame)
    {
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        const DepthTargets targets = makeTargets(value, mainWidth, mainWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->setPrepassCamera(views.mMain.mCamera);
        // The soft receiver searches this depth.
        const bool far = horizon != nullptr && horizon->mFar;
        Clockwork::SunCascadeState stored;
        if (bind && !far)
            std::fill_n(stored.mDepth.begin(), slots, cascade.mView);
        if (far)
            stored.mFar = cascade.mView;
        const bool colourBlockers = blockers != nullptr && blockers->mFormat == VK_FORMAT_R32_SFLOAT;
        if (blockers != nullptr)
            stored.mBlockers[0] = blockers->mView;
        stored.mBlockerColour = colourBlockers;
        scene.mScene->setSunCascades(stored);
        if (horizon != nullptr)
            scene.mScene->setTerrainHorizon(horizon->mFrame);
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass cast = makeShadowPass(cascade.mWidth, cascade.mHeight);
        cast.mDepthFormat = cascade.mFormat;
        cast.mCamera = views.mCascade.mCamera.get();
        if (far)
            cast.mFarShadow = true;
        else
            cast.mShadowMap = 0;
        cast.mProjection = views.mCascade.mProjection;
        cast.mCasting = casting;
        cast.mScene.mLodEye = scene.mLodEye;
        cast.mScene.mWindSpeed = scene.mWindSpeed;
        cast.mSimulationTime = scene.mSimulationTime;
        if (blockers != nullptr)
            cast.mSunBlockerMargin = 2.f;
        Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), cascade, cast, false, 1.f);
        if (blockers != nullptr)
        {
            // The frame driver keeps the map readable between frames.
            imageBarrier(commands, blockers->mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                colourBlockers ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
            // Loading frames build them; depth blockers skip marked texels.
            if (!colourBlockers)
            {
                EXPECT_TRUE(scene.mScene->prepareBlockerMarks(blockers->mFormat));
            }
            Clockwork::drawBlockerPass(
                value.mDevice->commands(), commands, scene.mScene.get(), cascade, *blockers, cast);
        }
        if (layer != nullptr)
        {
            // As the frame driver runs it, before the fill.
            auto& device = GpuSceneVkFixture::device(*scene.mScene);
            device.mLayersActive = true;
            device.mLayerLightDriven = true;
            device.createLayerLight();
            device.mLayerLightPlanned = true;
            EXPECT_TRUE(scene.mScene->buildLayerLight());
        }
        if (cells != nullptr)
            scene.mScene->buildFog();

        Clockwork::DrawPass main = makeShadowPass(targets.mColour.mWidth, targets.mColour.mHeight);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = views.mMain.mCamera.get();
        main.mShadows[0] = Clockwork::shadowSpace(views.mMain, views.mCascade);
        if (bind && !far)
            main.mShadows[0].mImage = cascade.mView;
        if (far)
        {
            main.mFarSpace = Clockwork::shadowSpace(views.mMain, views.mCascade).mShadowSpace;
            const float texel = 2.f * sShadowExtent / static_cast<float>(cascade.mWidth);
            main.mFarParams = osg::Vec4f(texel, 0.002f, 1.f, 0.f);
        }
        main.mShadowDistance = 1.e6f;
        main.mShadowFade = horizon != nullptr ? horizon->mFadeStart : main.mShadowDistance;
        if (horizon != nullptr)
        {
            main.mScene.mSunPosition = horizon->mSun;
            main.mScene.mWeather = horizon->mWeather;
        }
        main.mScene.mWeather.mSunSoft = scene.mSunSoft;
        main.mScene.mLodEye = scene.mLodEye;
        main.mScene.mWindSpeed = scene.mWindSpeed;
        main.mSimulationTime = scene.mSimulationTime;
        // A lifted camera stands in front of the fog.
        main.mScene.mFar = depth;
        main.mScene.mFogStart = 8.f * depth;
        main.mScene.mFogEnd = 16.f * depth;
        if (adjust)
            adjust(main);
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(value, targets, samples);
        const Clockwork::MainSamples drawn = sampled.samples();
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, clear, main, false,
            false, nullptr, nullptr, samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr);
        ShadowRender result;
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mWidth = mainWidth;
        result.mHeight = mainWidth;
        result.mPixels = readLevel(value, next, targets.mColour, 0, mainWidth * mainWidth * 4);
        result.mDepth
            = readLevel(value, next, cascade, 0, cascade.mWidth * cascade.mHeight * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        if (cells != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mFogScatter;
            *cells = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8,
                VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_GENERAL);
        }
        if (summed != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mFogVolume;
            *summed = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8);
        }
        if (layer != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mLayerLight;
            *layer = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8);
        }
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);
        return result;
    }

    void expectSampleCounts(GpuScene& scene, VkSampleCountFlagBits main)
    {
        std::size_t single = 0;
        std::size_t multiple = 0;
        for (const Clockwork::PipelineKey& key : scene.pipelines()->keys())
        {
            const bool colour = key.mColourFormat != VK_FORMAT_UNDEFINED;
            EXPECT_EQ(key.mSamples, colour ? main : VK_SAMPLE_COUNT_1_BIT);
            ++(colour ? multiple : single);
        }
        EXPECT_GT(single, 0u);
        EXPECT_GT(multiple, 0u);
    }

    float shade(const ShadowRender& frame, float x, float y)
    {
        const std::size_t column = std::min<std::size_t>(frame.mWidth - 1, static_cast<std::size_t>(x * frame.mWidth));
        const std::size_t row = std::min<std::size_t>(frame.mHeight - 1, static_cast<std::size_t>(y * frame.mHeight));
        return std::to_integer<int>(frame.mPixels[(row * frame.mWidth + column) * 4]) / 255.f;
    }

    float halfToFloat(std::uint16_t bits)
    {
        const float sign = (bits & 0x8000u) != 0 ? -1.f : 1.f;
        const int exponent = (bits >> 10) & 0x1f;
        const float mantissa = static_cast<float>(bits & 0x3ffu);
        if (exponent == 0)
            return sign * std::ldexp(mantissa, -24);
        if (exponent == 31)
            return sign * std::numeric_limits<float>::infinity();
        return sign * std::ldexp(1024.f + mantissa, exponent - 25);
    }

    Shader::ShaderManager& guiShaders()
    {
        static Shader::ShaderManager shaders;
        static bool ready = false;
        if (!ready)
        {
            ready = true;
            const std::filesystem::path path = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
            shaders.setShaderPath(path);
            Shader::ShaderManager::DefineMap defines = TestingOpenMW::collectVulkanDefaults(path);
            shaders.setGlobalDefines(defines);
            shaders.setSpirvCache(std::filesystem::temp_directory_path() / "openmw-test-cache");
        }
        return shaders;
    }
}
