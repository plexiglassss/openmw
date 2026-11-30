#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/clockwork/scene/foggloom.hpp>
#include <apps/openmw/mwrender/clockwork/scene/weatherlight.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>
#include <apps/openmw/mwrender/skyutil.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/resource/imagemanager.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/shadervisitor.hpp>
#include <components/vfs/manager.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Program>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// The haze is measured over these units.
    constexpr float sHazeReach = 24000.f;
    constexpr std::uint32_t sHazeWidth = 64;

    osg::Matrixd hazeEye()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0., -sHazeReach, 0.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 0., 1.));
    }

    /// A wall at a height.
    osg::ref_ptr<osg::Group> hazeWall(osg::Program& program, float height, float left, float right)
    {
        return makeQuadNode(program, osg::Vec3f(left, 0.f, height - 1600.f), osg::Vec3f(right - left, 0.f, 0.f),
            osg::Vec3f(0.f, 0.f, 3200.f), nullptr, Mask_Static);
    }

    struct HazeFixture
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osgUtil::SceneView> mView;
        unsigned int mFrame = 0;
    };

    HazeFixture makeHazeFixture(Scene& scene, bool stacked)
    {
        HazeFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        EXPECT_NE(program, nullptr);
        // Stacked walls differ in height.
        if (stacked)
        {
            shared->addChild(hazeWall(*program, 4000.f, -6000.f, 6000.f));
            shared->addChild(hazeWall(*program, -4000.f, -6000.f, 6000.f));
        }
        else
        {
            shared->addChild(hazeWall(*program, 0.f, -9000.f, -1000.f));
            shared->addChild(hazeWall(*program, 0.f, 1000.f, 9000.f));
        }
        for (unsigned int index = 0; index < shared->getNumChildren(); ++index)
            scene.mScene->capture(*shared->getChild(index), GpuProducer::Animation, Mask_Static);

        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sHazeWidth, sHazeWidth);
        result.mView->setProjectionMatrixAsOrtho(-9000.f, 9000.f, -9000.f, 9000.f, 1.f, 2.f * sHazeReach);
        result.mView->setViewMatrix(hazeEye());
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    Clockwork::DrawPass makeHazePass(const osg::Vec4f& aerial, float waterHeight = 0.f)
    {
        Clockwork::DrawPass pass;
        // Ambient alone lights the walls white.
        pass.mScene.mSunPosition = { 9000.f, sHazeReach, 0.f, 0.f };
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mFogColour = { 0.5f, 0.5f, 0.5f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 0.f;
        pass.mScene.mFogEnd = 48000.f;
        pass.mScene.mUnderwaterFogStart = 0.f;
        pass.mScene.mUnderwaterFogEnd = 48000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 2.f * sHazeReach;
        pass.mScene.mAerial = aerial;
        pass.mScene.mWaterEnabled = waterHeight > 0.f;
        pass.mScene.mWaterHeight = waterHeight;
        pass.mScene.mUnderwaterFogColour = { 0.f, 0.f, 0.2f, 1.f };
        pass.mWidth = sHazeWidth;
        pass.mHeight = sHazeWidth;
        return pass;
    }

    /// With volume the fog passes run; arms draw last.
    ShadowRender renderHazeFrame(Device& value, Scene& scene, HazeFixture& fixture, const osg::Vec4f& aerial,
        float waterHeight = 0.f, std::vector<std::byte>* volume = nullptr,
        const std::function<void(Clockwork::DrawPass&)>& adjust = {}, std::vector<std::byte>* light = nullptr,
        const GpuSceneVkFixture::Cluster* cluster = nullptr, std::vector<std::byte>* cells = nullptr,
        const osg::Vec4f& clearColour = {}, bool firstPerson = false, const std::function<void()>& beforeFog = {})
    {
        const unsigned int frame = ++fixture.mFrame;
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        cullFrame(*fixture.mRoot, *fixture.mView, frame - 1);
        cullFrame(*fixture.mRoot, *fixture.mView, frame);
        scene.mScene->sealFrame(frame);
        if (cluster != nullptr)
        {
            EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, fixture.mView->getCamera(), *cluster));
        }

        const DepthTargets targets = makeTargets(value, sHazeWidth, sHazeWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->setPrepassCamera(fixture.mView->getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        if (beforeFog)
            beforeFog();
        if (volume != nullptr)
            scene.mScene->buildFog();
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass main = makeHazePass(aerial, waterHeight);
        if (adjust)
            adjust(main);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = fixture.mView->getCamera();
        VkClearColorValue clear{};
        for (int channel = 0; channel < 4; ++channel)
            clear.float32[channel] = clearColour[channel];
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sHazeWidth, sHazeWidth }, clear, main, false, false);
        Vulkan::ImageHandle arms;
        if (firstPerson)
        {
            Vulkan::TargetOptions options;
            options.mFormat = VK_FORMAT_D32_SFLOAT;
            options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            options.mWidth = sHazeWidth;
            options.mHeight = sHazeWidth;
            arms = Vulkan::createTarget(*value.mDevice, options, "haze first person");
            Clockwork::drawFirstPerson(value.mDevice->commands(), commands, *scene.mScene, targets.mColour, arms,
                { sHazeWidth, sHazeWidth }, main);
        }
        ShadowRender result;
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mWidth = sHazeWidth;
        result.mHeight = sHazeWidth;
        result.mPixels = readLevel(value, next, targets.mColour, 0, sHazeWidth * sHazeWidth * 4);
        if (volume != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mFogVolume;
            *volume = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8);
        }
        if (light != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mFogLight;
            *light = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8);
        }
        if (cells != nullptr)
        {
            const Vulkan::ImageHandle& image = GpuSceneVkFixture::device(*scene.mScene).mFogScatter;
            *cells = readLevel(value, next, image, 0, image.mWidth * image.mHeight * image.mDepth * 8,
                VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_GENERAL);
        }
        Vulkan::destroyTarget(*value.mDevice, arms);
        dropTargets(value, targets);
        return result;
    }

    /// One cell of a fog image: rgb, then alpha.
    osg::Vec4f fogCell(const std::vector<std::byte>& cells, const std::array<std::uint32_t, 3>& size,
        std::uint32_t column, std::uint32_t row, std::uint32_t slice)
    {
        const std::size_t first = ((std::size_t{ slice } * size[1] + row) * size[0] + column) * 8;
        std::array<std::uint16_t, 4> halves{};
        std::memcpy(halves.data(), cells.data() + first, sizeof(halves));
        return { halfToFloat(halves[0]), halfToFloat(halves[1]), halfToFloat(halves[2]), halfToFloat(halves[3]) };
    }

    TEST_F(MWRenderGpuSceneVk, keeps_classic_sky_range)
    {
        Device& value = shared();

        for (const bool classic : { false, true })
        {
            SCOPED_TRACE(classic);
            for (const int skyPass : { 0, 2 })
            {
                SCOPED_TRACE(skyPass);
                for (const bool overrange : { false, true })
                {
                    SCOPED_TRACE(overrange);
                    for (const VkFormat format : { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT })
                    {
                        SCOPED_TRACE(format);
                        Scene scene(value, { { "classicWeather", classic ? "1" : "0" } });
                        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit",
                            std::to_string(sSkyMaskMapUnit) } };
                        osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram(
                            "sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
                        ASSERT_NE(program, nullptr);
                        osg::ref_ptr<osg::Geometry> sky = osg::createTexturedQuadGeometry(
                            osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
                        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(4);
                        std::fill(
                            colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, skyPass == 2 ? 0.5f : 1.f));
                        sky->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
                        osg::StateSet* state = sky->getOrCreateStateSet();
                        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
                        state->setAttributeAndModes(program, osg::StateAttribute::ON);
                        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
                        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
                        state->setMode(GL_BLEND, osg::StateAttribute::ON);
                        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
                        const osg::Vec4f input
                            = overrange ? osg::Vec4f(2.f, -0.5f, 0.5f, 0.5f) : osg::Vec4f(0.5f, 0.25f, 0.125f, 0.5f);
                        state->addUniform(new osg::Uniform("pass", skyPass));
                        state->addUniform(new osg::Uniform("diffuseColor", input));
                        state->addUniform(new osg::Uniform("opacity", 1.f));
                        state->addUniform(new osg::Uniform("diffuseMap", 0));
                        state->setTextureAttributeAndModes(
                            0, makeTexture(makePixels(1, 1, GL_RGBA, { 0, 0, 0, 255 })), osg::StateAttribute::ON);
                        scene.mScene->capture(*sky, GpuProducer::Sky);
                        osg::Group* root = scene.mScene->getNode();
                        root->addChild(sky);
                        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
                        cullFrame(*root, *view, 0);
                        scene.mScene->sealFrame(0);
                        const RenderedScene rendered = renderScene(
                            value, scene, *view, 0, 0, false, false, false, nullptr,
                            [&](Clockwork::DrawPass& pass) { pass.mScene.mFogColour = input * 2.f; }, format);
                        ASSERT_EQ(rendered.mDraws, 1u);
                        const bool clamped = classic || format == VK_FORMAT_R8G8B8A8_UNORM;
                        for (unsigned int channel = 0; channel < 3; ++channel)
                        {
                            SCOPED_TRACE(channel);
                            const float expected
                                = (clamped ? std::clamp(input[channel], 0.f, 1.f) : input[channel]) * 0.5f;
                            const float actual = format == VK_FORMAT_R16G16B16A16_SFLOAT
                                ? fogCell(rendered.mPixels, { sTransparencyWidth, sTransparencyHeight, 1 },
                                    sTransparencyWidth / 2, sTransparencyHeight / 2, 0)[channel]
                                : std::to_integer<int>(
                                      rendered.mPixels[((static_cast<std::size_t>(sTransparencyHeight) / 2)
                                                               * sTransparencyWidth
                                                           + sTransparencyWidth / 2)
                                              * 4
                                          + channel])
                                    / 255.f;
                            EXPECT_NEAR(actual, expected, 1.f / 255.f);
                        }
                    }
                }
            }
        }
    }

    int largestDifference(const std::vector<std::byte>& first, const std::vector<std::byte>& second)
    {
        int largest = 0;
        for (std::size_t index = 0; index < std::min(first.size(), second.size()); ++index)
            largest
                = std::max(largest, std::abs(std::to_integer<int>(first[index]) - std::to_integer<int>(second[index])));
        return largest;
    }

    /// The fill's rays need a perspective eye.
    void lookThroughPerspective(osgUtil::SceneView& view, double far)
    {
        view.setProjectionMatrixAsPerspective(60.0, 1.0, 1.0, far);
    }

    osg::Vec3f hazePixel(const ShadowRender& frame, float x, float y)
    {
        const std::size_t column = std::min<std::size_t>(frame.mWidth - 1, static_cast<std::size_t>(x * frame.mWidth));
        const std::size_t row = std::min<std::size_t>(frame.mHeight - 1, static_cast<std::size_t>(y * frame.mHeight));
        const std::size_t first = (row * frame.mWidth + column) * 4;
        return { std::to_integer<int>(frame.mPixels[first]) / 255.f,
            std::to_integer<int>(frame.mPixels[first + 1]) / 255.f,
            std::to_integer<int>(frame.mPixels[first + 2]) / 255.f };
    }

    TEST_F(MWRenderGpuSceneVk, keeps_black_blend_borders)
    {
        Device& value = shared();

        const std::array<std::pair<GLenum, GLenum>, 3> modes{ {
            { GL_ONE_MINUS_DST_COLOR, GL_ONE },
            { GL_SRC_ALPHA, GL_ONE },
            { GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA },
        } };
        for (const auto& [source, destination] : modes)
        {
            SCOPED_TRACE(::testing::Message() << source << ',' << destination);
            Scene scene(value,
                { { "clamp", "0" }, { "aerialPerspective", "0" }, { "volumetricFog", "0" }, { "fogLights", "0" },
                    { "exponentialFog", "0" }, { "radialFog", "0" }, { "skyBlending", "0" }, { "forcePPL", "0" } });
            HazeFixture fixture;
            fixture.mRoot = new osg::Group;
            fixture.mRoot->addChild(scene.mScene->getNode());
            fixture.mView = makeCullView(*fixture.mRoot);
            fixture.mView->setViewport(0, 0, sHazeWidth, sHazeWidth);
            fixture.mView->setProjectionMatrixAsOrtho(-9000.f, 9000.f, -9000.f, 9000.f, 1.f, 2.f * sHazeReach);
            fixture.mView->setViewMatrix(hazeEye());
            fixture.mView->setCullMask(Mask_Scene | Mask_Static);
            fixture.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
            const osg::Vec4f background(0.1f, 0.15f, 0.2f, 1.f);
            const auto draw = [&](bool fog) {
                return renderHazeFrame(
                    value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, nullptr,
                    [fog](Clockwork::DrawPass& pass) {
                        pass.mScene.mSunAmbient = { 0.f, 0.f, 0.f, 1.f };
                        pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
                        pass.mScene.mFogColour = { 0.2f, 0.4f, 0.6f, 1.f };
                        pass.mScene.mFogStart = fog ? 0.f : 100000.f;
                        pass.mScene.mFogEnd = fog ? 48000.f : 200000.f;
                    },
                    nullptr, nullptr, nullptr, background);
            };
            const ShadowRender empty = draw(false);

            std::vector<unsigned char> pixels(64, 0);
            for (int row = 1; row < 3; ++row)
                for (int column = 1; column < 3; ++column)
                {
                    const int at = (row * 4 + column) * 4;
                    pixels[at] = 192;
                    pixels[at + 1] = 32;
                    pixels[at + 3] = 128;
                }
            osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(4, 4, GL_RGBA, pixels));
            texture->setName("diffuseMap");
            osg::ref_ptr<osg::Geometry> quad = osg::createTexturedQuadGeometry(
                osg::Vec3f(-6000.f, 0.f, -6000.f), osg::Vec3f(12000.f, 0.f, 0.f), osg::Vec3f(0.f, 0.f, 12000.f));
            quad->setNodeMask(Mask_Static);
            osg::StateSet* state = quad->getOrCreateStateSet();
            osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
            material->setDiffuse({ 0.f, 0.f, 0.f, 1.f });
            material->setAmbient({ 0.f, 0.f, 0.f, 1.f });
            material->setEmission({ 0.8f, 0.8f, 0.8f, 1.f });
            material->setVertexColorMode(SceneUtil::VertexColorModes::None);
            state->setAttributeAndModes(material, osg::StateAttribute::ON);
            state->setTextureAttributeAndModes(0, texture, osg::StateAttribute::ON);
            state->setAttributeAndModes(new osg::BlendFunc(source, destination), osg::StateAttribute::ON);
            state->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false), osg::StateAttribute::ON);
            state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            state->setRenderBinDetails(RenderBin_DepthSorted, "DepthSortedBin");
            VFS::Manager vfs;
            Resource::ImageManager images(&vfs, 0);
            Shader::ShaderVisitor visitor(scene.mShaders, images, "objects");
            quad->accept(visitor);
            ASSERT_NE(quad->getStateSet()->getAttribute(osg::StateAttribute::PROGRAM), nullptr);
            scene.mScene->getNode()->addChild(quad);
            scene.mScene->capture(*quad, GpuProducer::Animation, Mask_Static);
            draw(false);
            const ShadowRender clear = draw(false);
            const ShadowRender fogged = draw(true);
            const auto& device = GpuSceneVkFixture::device(*scene.mScene);
            ASSERT_FALSE(device.mTwins.empty());
            for (const auto& twin : device.mTwins)
                if (twin.second != nullptr)
                {
                    EXPECT_EQ(twin.second->mDefines.at("alphaFunc"), "519");
                }
            if (source == GL_ONE_MINUS_DST_COLOR)
            {
                ASSERT_FALSE(device.mLayerKinds.empty());
                EXPECT_TRUE(std::all_of(device.mLayerKinds.begin(), device.mLayerKinds.end(),
                    [](std::uint16_t kind) { return kind == 0; }));
            }

            for (const float x : { 0.2f, 0.8f })
            {
                const osg::Vec3f reference = hazePixel(empty, x, 0.5f);
                const osg::Vec3f before = hazePixel(clear, x, 0.5f);
                const osg::Vec3f after = hazePixel(fogged, x, 0.5f);
                for (int channel = 0; channel < 3; ++channel)
                {
                    EXPECT_NEAR(before[channel], reference[channel], 0.01f) << x << ',' << channel;
                    EXPECT_NEAR(after[channel], reference[channel], 0.01f) << x << ',' << channel;
                }
            }
            const osg::Vec3f centre = hazePixel(clear, 0.5f, 0.5f);
            const osg::Vec3f hazy = hazePixel(fogged, 0.5f, 0.5f);
            EXPECT_GT(centre.x(), hazePixel(empty, 0.5f, 0.5f).x() + 0.08f);
            if (destination == GL_ONE)
            {
                EXPECT_GT(hazy.x(), background.x() + 0.04f);
                EXPECT_LT(hazy.x(), centre.x() - 0.04f);
            }
            else
                EXPECT_GT(hazy.z(), centre.z() + 0.1f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, warms_the_haze_toward_the_sun)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" } });
        HazeFixture fixture = makeHazeFixture(scene, false);
        // The sun stands over the right wall.
        const ShadowRender rendered = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f });

        const osg::Vec3f toward = hazePixel(rendered, 0.8f, 0.5f);
        const osg::Vec3f away = hazePixel(rendered, 0.2f, 0.5f);
        EXPECT_GT(toward.x(), away.x() + 0.05f);
        EXPECT_GT(toward.x() - toward.z(), away.x() - away.z() + 0.05f);
    }

    TEST_F(MWRenderGpuSceneVk, holds_more_haze_below)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" } });
        HazeFixture fixture = makeHazeFixture(scene, true);
        // Hazy air alone, over a sea below both walls.
        const auto air = [](Clockwork::DrawPass& pass) {
            pass.mScene.mFogStart = 0.f;
            pass.mScene.mFogEnd = 1e12f;
            pass.mScene.mWaterHeight = -6000.f;
            pass.mScene.mVisibility = 10000.f;
        };
        const ShadowRender rendered = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 1.f }, 0.f, nullptr, air);

        // The lower wall keeps less colour.
        const osg::Vec3f above = hazePixel(rendered, 0.5f, 0.2f);
        const osg::Vec3f below = hazePixel(rendered, 0.5f, 0.8f);
        EXPECT_LT(below.y(), above.y() - 0.02f);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_frame_without_haze)
    {
        Device& value = shared();

        std::vector<std::byte> plain;
        {
            Scene scene(value);
            HazeFixture fixture = makeHazeFixture(scene, true);
            plain = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" } });
        HazeFixture fixture = makeHazeFixture(scene, true);
        // A negative strength is off.
        const ShadowRender off = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, -1.f });
        EXPECT_EQ(off.mPixels, plain);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_an_underwater_frame)
    {
        Device& value = shared();

        constexpr float line = 1000.f;
        std::vector<std::byte> plain;
        {
            Scene scene(value, { { "aerialPerspective", "1" } });
            HazeFixture fixture = makeHazeFixture(scene, true);
            plain = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, line).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" } });
        HazeFixture fixture = makeHazeFixture(scene, true);
        // The camera sits under the water line.
        const ShadowRender sunk = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }, line);
        EXPECT_EQ(sunk.mPixels, plain);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_haze_off_a_reflection)
    {
        Device& value = shared();

        const std::array<Clockwork::ViewUniform, 1> flag = [] {
            std::array<Clockwork::ViewUniform, 1> result;
            result[0].mName = "isReflection";
            result[0].mBytes = 4;
            result[0].mValue[0] = std::byte{ 1 };
            return result;
        }();
        const auto reflect = [&](Clockwork::DrawPass& pass) { pass.mUniforms = flag; };
        std::vector<std::byte> plain;
        {
            Scene scene(value, { { "aerialPerspective", "1" } });
            HazeFixture fixture = makeHazeFixture(scene, true);
            plain = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, nullptr, reflect).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" } });
        HazeFixture fixture = makeHazeFixture(scene, true);
        // The water hazes the reflection at its surface.
        const ShadowRender reflected
            = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }, 0.f, nullptr, reflect);
        EXPECT_EQ(reflected.mPixels, plain);
    }

    TEST_F(MWRenderGpuSceneVk, dims_the_water_colour_in_the_haze)
    {
        Device& value = shared();

        // Black fog leaves the water colour alone.
        const auto sunken = [](Clockwork::DrawPass& pass) {
            pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
            pass.mScene.mFogStart = 12000.f;
            pass.mScene.mFogEnd = 1e12f;
            pass.mScene.mWaterEnabled = true;
            pass.mScene.mWaterHeight = -2500.f;
        };
        const auto render = [&](const osg::Vec4f& aerial) {
            Scene scene(value, { { "aerialPerspective", "1" } });
            HazeFixture fixture = makeHazeFixture(scene, true);
            return hazePixel(renderHazeFrame(value, scene, fixture, aerial, 0.f, nullptr, sunken), 0.5f, 0.8f);
        };
        const osg::Vec3f clear = render({ 0.f, 0.f, 0.f, -1.f });
        const osg::Vec3f hazed = render({ 0.f, 0.f, 0.f, 1.f });
        // Negligible weather leaves only the air's tint.
        EXPECT_GT(clear.y(), 0.1f);
        EXPECT_LT(hazed.y(), clear.y() * 0.93f);
        EXPECT_GT(hazed.y(), clear.y() * 0.8f);
    }

    const osg::Vec3f sHazeRayleigh(5.8e-6f, 13.5e-6f, 33.1e-6f);
    const osg::Vec3f sHazeLuminance(0.2126f, 0.7152f, 0.0722f);

    /// Clear air's aerosols per metre, as lib/light/aerial.glsl.
    float hazeAerosols()
    {
        return 2.9957f / 40000.f - sHazeRayleigh * sHazeLuminance;
    }

    /// Haze depth at a view depth, eye at sea level.
    float hazeDepthAt(float dist, float stretch)
    {
        constexpr float end = 48000.f;
        const float air = dist * stretch * 0.1f * (sHazeRayleigh * sHazeLuminance + hazeAerosols());
        const float path = dist * stretch;
        const float ramp = std::clamp((path - 4000.f) / 12000.f, 0.f, 1.f);
        const float added = 24000.f * ramp * ramp * ramp * (1.f - 0.5f * ramp) + 2.f * std::max(path - 16000.f, 0.f);
        const float weather = (path + added) / end;
        return std::pow(std::pow(air, 4.f) + std::pow(weather, 4.f), 0.25f);
    }

    /// Luminance of the split transmittance.
    float hazeTransmitted(float depth)
    {
        const float luminance = sHazeRayleigh * sHazeLuminance + hazeAerosols();
        float sum = 0.f;
        for (int channel = 0; channel < 3; ++channel)
            sum += sHazeLuminance[channel] * std::exp(-depth * (sHazeRayleigh[channel] + hazeAerosols()) / luminance);
        return sum;
    }

    TEST_F(MWRenderGpuSceneVk, sums_the_fog_volume_in_closed_form)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        std::vector<std::byte> volume;
        const ShadowRender lit = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 1.f }, 0.f, &volume);
        const std::array<std::uint32_t, 3> size = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
        ASSERT_EQ(volume.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);

        // Nothing shades: every slice sums the closed form.
        const float reach = 8192.f;
        const float slope = static_cast<float>(std::tan(osg::DegreesToRadians(30.0))) / static_cast<float>(size[1]);
        float previous = 0.f;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
        {
            const float back
                = 64.f * std::pow(reach / 64.f, static_cast<float>(slice + 1) / static_cast<float>(size[2]));
            const float depth = hazeDepthAt(back, std::sqrt(1.f + 2.f * slope * slope));
            const osg::Vec4f cell = fogCell(volume, size, size[0] / 2, size[1] / 2, slice);
            EXPECT_NEAR(cell.w(), depth, 2e-3f) << slice;
            EXPECT_NEAR(cell.y(), 1.f - hazeTransmitted(depth), 2e-3f) << slice;
            EXPECT_GT(cell.y(), previous) << slice;
            previous = cell.y();
        }

        // The frame is the closed form's, to rounding.
        Scene plain(value, { { "aerialPerspective", "1" } });
        HazeFixture closed = makeHazeFixture(plain, true);
        lookThroughPerspective(*closed.mView, 2.0 * sHazeReach);
        const ShadowRender expected = renderHazeFrame(value, plain, closed, { 0.f, 0.f, 0.f, 1.f });
        EXPECT_LE(largestDifference(lit.mPixels, expected.mPixels), 2);
    }

    /// A shaded cell: ambient and the scattered sun.
    float shadedFogCell(float cosine)
    {
        constexpr float g = 0.2f;
        const float phase = (1.f - g * g) / std::pow(1.f + g * g - 2.f * g * cosine, 1.5f);
        return (0.2f + 0.6f * 0.5f) / (0.2f + 0.6f * (0.5f + 0.5f * phase));
    }

    /// The caster column: 400 units tall, fog from 160.
    struct FogColumn
    {
        std::vector<std::byte> mCells;
        std::vector<std::byte> mSummed;
        std::vector<std::byte> mLayer;
        std::array<std::uint32_t, 3> mSize{};
        bool mValid = false;
    };

    /// @param adjust Changes the main pass before it draws.
    /// @param layer The layer light sweeps the cascades first.
    FogColumn renderFogColumn(Device& value, const osg::Vec3d& eye, double cascadeFar = 500.,
        const std::function<void(Clockwork::DrawPass&)>& adjust = {}, bool shafts = false, bool layer = false)
    {
        FogColumn result;
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["aerialPerspective"] = "1";
        defines["volumetricFog"] = "1";
        defines["underwaterShafts"] = shafts ? "1" : "0";
        Scene scene(value, defines);
        scene.mScene->setCasterPrograms(casterPrograms(scene));
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true, 400.f);
        fixture.mCascade->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., cascadeFar);
        fixture.mView->setViewMatrix(
            osg::Matrixd::lookAt(eye, osg::Vec3d(eye.x(), eye.y(), 0.), osg::Vec3d(0., 1., 0.)));
        fixture.mView->setProjectionMatrixAsPerspective(20.0, 1.0, 1.0, 2000.0);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        const std::optional<ShadowViews> views = captureShadowViews(*fixture.mView, *fixture.mCascade);
        if (!views.has_value())
            return result;
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        // Fog from 480 to 960.
        renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
            sShadowWidth, 60.f, &result.mCells, &result.mSummed, nullptr, VK_SAMPLE_COUNT_1_BIT, adjust, nullptr,
            layer ? &result.mLayer : nullptr);
        result.mSize = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
        Vulkan::destroyTarget(*value.mDevice, cascade);
        const std::size_t bytes = std::size_t{ result.mSize[0] } * result.mSize[1] * result.mSize[2] * 8;
        result.mValid = result.mCells.size() == bytes && result.mSummed.size() == bytes;
        return result;
    }

    /// The low volume's slice middles, 64 to 960.
    float fogMiddle(std::uint32_t slice, std::uint32_t slices)
    {
        return 64.f * std::pow(960.f / 64.f, (static_cast<float>(slice) + 0.5f) / static_cast<float>(slices));
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_fog_behind_a_caster)
    {
        Device& value = shared();

        const FogColumn column = renderFogColumn(value, osg::Vec3d(0., 0., 800.));
        ASSERT_TRUE(column.mValid);
        const std::array<std::uint32_t, 3>& size = column.mSize;
        // The caster is 400 down, the floor 800.
        int front = 0;
        int behind = 0;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
        {
            const float middle = fogMiddle(slice, size[2]);
            const osg::Vec4f cell = fogCell(column.mCells, size, size[0] / 2, size[1] / 2, slice);
            if (middle > 200.f && middle < 360.f)
            {
                EXPECT_NEAR(cell.x(), 1.f, 0.01f) << slice;
                ++front;
            }
            // The sun stands behind the eye.
            else if (middle > 500.f && middle < 740.f)
            {
                EXPECT_NEAR(cell.x(), shadedFogCell(-1.f), 0.02f) << slice;
                ++behind;
            }
        }
        EXPECT_GE(front, 4);
        EXPECT_GE(behind, 4);
    }

    TEST_F(MWRenderGpuSceneVk, shares_the_layer_sun_with_the_fog)
    {
        Device& value = shared();

        const FogColumn column = renderFogColumn(value, osg::Vec3d(0., 0., 800.), 500., {}, false, true);
        ASSERT_TRUE(column.mValid);
        // gpuscenevk.cpp's sLayerLightSize, 64 slices to the fog's end.
        const std::array<std::uint32_t, 3> layers{ 160, 90, 80 };
        ASSERT_EQ(column.mLayer.size(), std::size_t{ layers[0] } * layers[1] * layers[2] * 8);
        // The caster is 400 down, the floor 800.
        const auto check = [](const std::vector<std::byte>& cells, const std::array<std::uint32_t, 3>& size,
                               std::uint32_t slices, float lit, float shaded, int channel) {
            int front = 0;
            int behind = 0;
            for (std::uint32_t slice = 0; slice < slices; ++slice)
            {
                const float middle = fogMiddle(slice, slices);
                const float share = fogCell(cells, size, size[0] / 2, size[1] / 2, slice)[channel];
                if (middle > 200.f && middle < 360.f)
                {
                    EXPECT_NEAR(share, lit, 0.01f) << slice;
                    ++front;
                }
                else if (middle > 500.f && middle < 740.f)
                {
                    EXPECT_NEAR(share, shaded, 0.02f) << slice;
                    ++behind;
                }
            }
            EXPECT_GE(front, 4);
            EXPECT_GE(behind, 4);
        };
        // The layer light's cascade share, then the fill's.
        check(column.mLayer, layers, 64, 1.f, 0.f, 2);
        check(column.mCells, column.mSize, column.mSize[2], 1.f, shadedFogCell(-1.f), 0);
    }

    /// Layer cells; shift moves cascade 1's view of the map.
    std::vector<std::byte> renderBandLayer(Device& value, float shift)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["aerialPerspective"] = "1";
        defines["volumetricFog"] = "1";
        Scene scene(value, defines);
        scene.mScene->setCasterPrograms(casterPrograms(scene));
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true, 400.f);
        // Cascade 0's band starts at x 0.
        fixture.mCascade->setProjectionMatrixAsOrtho(-380., 20., -sShadowExtent, sShadowExtent, 1., 500.);
        fixture.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 800.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        fixture.mView->setProjectionMatrixAsPerspective(20.0, 1.0, 1.0, 2000.0);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        const std::optional<ShadowViews> views = captureShadowViews(*fixture.mView, *fixture.mCascade);
        if (!views.has_value())
            return {};
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        const auto second = [shift](Clockwork::DrawPass& pass) {
            pass.mShadows[1] = pass.mShadows[0];
            pass.mShadows[1].mShadowSpace.postMultTranslate(osg::Vec3f(shift, 0.f, 0.f));
        };
        std::vector<std::byte> layer;
        renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
            sShadowWidth, 60.f, nullptr, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT, second, nullptr, &layer, 2);
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return layer;
    }

    TEST_F(MWRenderGpuSceneVk, band_takes_darker_cascade)
    {
        Device& value = shared();

        const std::array<std::uint32_t, 3> layers{ 160, 90, 80 };
        const float focal = static_cast<float>(1. / std::tan(osg::DegreesToRadians(10.)));
        // Cells behind the caster with every tap inside the range.
        const auto check = [&](float shift, float from, float to, float expected) {
            const std::vector<std::byte> layer = renderBandLayer(value, shift);
            ASSERT_EQ(layer.size(), std::size_t{ layers[0] } * layers[1] * layers[2] * 8);
            int checked = 0;
            for (std::uint32_t slice = 0; slice < 64; ++slice)
            {
                const float middle = fogMiddle(slice, 64);
                if (middle < 500.f || middle > 740.f)
                    continue;
                const float width = 2.f * middle / (focal * static_cast<float>(layers[0]));
                for (std::uint32_t column = 0; column < layers[0]; ++column)
                {
                    const float x = (static_cast<float>(column) + 0.5f) * width - middle / focal;
                    if (x - width / 2.f < from || x + width / 2.f > to)
                        continue;
                    EXPECT_NEAR(fogCell(layer, layers, column, layers[1] / 2, slice)[2], expected, 0.02f)
                        << shift << ' ' << slice << ' ' << column;
                    ++checked;
                }
            }
            EXPECT_GE(checked, 20) << shift;
        };
        // Cascade 0's band holds the shadow, cascade 1 is lit.
        check(-0.5f, 0.5f, 8.4f, 0.f);
        // Cascade 0's band is lit, cascade 1 holds the shadow.
        check(-0.04f, 11.6f, 20.f, 0.f);
        // Cascade 0 settles first, so cascade 1's shadow is ignored.
        check(0.04f, -24.f, -11.6f, 1.f);
    }

    /// Water from line down, shafts at a strength.
    std::function<void(Clockwork::DrawPass&)> sunlitWater(float line, float shafts)
    {
        return [=](Clockwork::DrawPass& pass) {
            pass.mScene.mWaterEnabled = true;
            pass.mScene.mWaterHeight = line;
            pass.mScene.mUnderwaterFogStart = 480.f;
            pass.mScene.mUnderwaterFogEnd = 960.f;
            pass.mScene.mWeather.mWater.y() = shafts;
        };
    }

    TEST_F(MWRenderGpuSceneVk, darkens_the_water_shafts_behind_a_caster)
    {
        Device& value = shared();

        const osg::Vec3d eye(0., 0., 800.);
        const FogColumn sunlit = renderFogColumn(value, eye, 500., sunlitWater(1000.f, 1.f), true);
        const FogColumn night = renderFogColumn(value, eye, 500., sunlitWater(1000.f, 0.f), true);
        // Above the water the air's fill runs.
        const FogColumn dry = renderFogColumn(value, eye, 500., sunlitWater(100.f, 1.f), true);
        ASSERT_TRUE(sunlit.mValid && night.mValid && dry.mValid);
        const std::array<std::uint32_t, 3>& size = sunlit.mSize;
        // The caster is 400 down, the floor 800.
        float frontSum = 0.f;
        int front = 0;
        float behindMost = 0.f;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
        {
            const float middle = fogMiddle(slice, size[2]);
            const float lit = fogCell(sunlit.mCells, size, size[0] / 2, size[1] / 2, slice).x();
            const osg::Vec4f dark = fogCell(night.mCells, size, size[0] / 2, size[1] / 2, slice);
            EXPECT_EQ(dark.x(), 1.f) << slice;
            EXPECT_GT(dark.w(), 0.f) << slice;
            const float air = fogCell(dry.mCells, size, size[0] / 2, size[1] / 2, slice).x();
            if (middle > 200.f && middle < 360.f)
            {
                // The ripple varies by column: average the slice.
                for (std::uint32_t row = 0; row < size[1]; ++row)
                    for (std::uint32_t column = 0; column < size[0]; ++column)
                        frontSum += fogCell(sunlit.mCells, size, column, row, slice).x();
                front += static_cast<int>(size[0] * size[1]);
                EXPECT_NEAR(air, 1.f, 0.01f) << slice;
            }
            else if (middle > 500.f && middle < 740.f)
            {
                behindMost = std::max(behindMost, lit);
                // No sun: the shade keeps the sky's share.
                EXPECT_NEAR(lit, 0.35f, 0.01f) << slice;
                EXPECT_NEAR(air, shadedFogCell(-1.f), 0.02f) << slice;
            }
        }
        ASSERT_GT(front, 0);
        EXPECT_LT(behindMost + 0.1f, frontSum / static_cast<float>(front));
    }

    /// An underwater receiver below the eye, maybe a caster behind.
    ShadowRender renderShaftReceiver(Device& value, float receiverDepth, std::optional<float> casterDepth)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["aerialPerspective"] = "1";
        defines["volumetricFog"] = "1";
        defines["underwaterShafts"] = "1";
        Scene scene(value, defines);
        scene.mScene->setCasterPrograms(casterPrograms(scene));
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        constexpr float eye = 400.f;
        ShadowFixture fixture
            = makeShadowFixture(scene, nullptr, casterDepth.has_value(), eye - casterDepth.value_or(40.f));
        // Only the main view draws the receiver; it casts nothing.
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        osg::ref_ptr<osg::Group> receiver
            = makeShadowQuad(*program, eye - receiverDepth, 0.1f * receiverDepth, nullptr, Mask_Actor);
        scene.mScene->capture(*receiver, GpuProducer::Animation, Mask_Actor);
        scene.mScene->getNode()->addChild(receiver);
        const osg::Matrixd down
            = osg::Matrixd::lookAt(osg::Vec3d(0., 0., eye), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
        fixture.mCascade->setViewMatrix(down);
        fixture.mCascade->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 500.);
        fixture.mView->setViewMatrix(down);
        fixture.mView->setProjectionMatrixAsPerspective(20.0, 1.0, 1.0, 2000.0);
        fixture.mView->setCullMask(fixture.mView->getCullMask() | Mask_Actor);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        const std::optional<ShadowViews> views = captureShadowViews(*fixture.mView, *fixture.mCascade);
        if (!views.has_value())
            return {};
        scene.mScene->sealFrame(1);

        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        std::vector<std::byte> cells;
        const ShadowRender frame
            = renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true,
                sShadowWidth, 60.f, &cells, nullptr, nullptr, VK_SAMPLE_COUNT_1_BIT, [&](Clockwork::DrawPass& pass) {
                    sunlitWater(eye + 20.f, 1.f)(pass);
                    // Vanilla's underwater fog starts behind the eye.
                    pass.mScene.mUnderwaterFogStart = -960.f;
                    pass.mScene.mUnderwaterFogColour = { 0.5f, 0.5f, 0.5f, 1.f };
                });
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return frame;
    }

    /// The largest red difference over the frame's middle, in levels.
    int largestMiddleDifference(const ShadowRender& first, const ShadowRender& second)
    {
        int largest = 0;
        for (std::uint32_t row = sShadowWidth * 2 / 5; row <= sShadowWidth * 3 / 5; ++row)
        {
            for (std::uint32_t column = sShadowWidth * 2 / 5; column <= sShadowWidth * 3 / 5; ++column)
            {
                const std::size_t red = (std::size_t{ row } * sShadowWidth + column) * 4;
                largest = std::max(largest,
                    std::abs(std::to_integer<int>(first.mPixels[red]) - std::to_integer<int>(second.mPixels[red])));
            }
        }
        return largest;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_shafts_behind_a_receiver_off_it)
    {
        Device& value = shared();

        // A receiver near the eye, then one further out.
        for (const auto& [depth, caster] : { std::pair{ 20.f, 40.f }, std::pair{ 200.f, 250.f } })
        {
            const ShadowRender open = renderShaftReceiver(value, depth, std::nullopt);
            const ShadowRender shaded = renderShaftReceiver(value, depth, caster);
            ASSERT_FALSE(open.mPixels.empty());
            ASSERT_FALSE(shaded.mPixels.empty());
            // The water in front is lit in both frames.
            EXPECT_LE(largestMiddleDifference(open, shaded), 3) << depth;
        }
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_fog_on_the_caster_side)
    {
        Device& value = shared();

        // The column stands 50 units up the view.
        const FogColumn column = renderFogColumn(value, osg::Vec3d(0., -50., 800.));
        ASSERT_TRUE(column.mValid);
        const std::array<std::uint32_t, 3>& size = column.mSize;
        const float tangent = static_cast<float>(std::tan(osg::DegreesToRadians(10.0)));
        int checked = 0;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
        {
            const float middle = fogMiddle(slice, size[2]);
            if (middle < 500.f || middle > 700.f)
                continue;
            // Row zero is the top of the view.
            const float up = 50.f / (tangent * middle);
            const auto row = static_cast<std::uint32_t>((1.f - up) * 0.5f * static_cast<float>(size[1]));
            const osg::Vec4f above = fogCell(column.mCells, size, size[0] / 2, row, slice);
            const osg::Vec4f mirror = fogCell(column.mCells, size, size[0] / 2, size[1] - 1 - row, slice);
            // The caster's edges blend over neighbouring cells.
            int blended = 0;
            for (std::uint32_t across = 0; across < size[0]; ++across)
            {
                const float shade = fogCell(column.mCells, size, across, row, slice).x();
                blended += shade > shadedFogCell(-1.f) + 0.015f && shade < 0.985f ? 1 : 0;
            }
            EXPECT_GE(blended, 2) << slice;
            EXPECT_NEAR(above.x(), shadedFogCell(-1.f), 0.02f) << slice;
            EXPECT_NEAR(mirror.x(), 1.f, 0.01f) << slice;
            ++checked;
        }
        EXPECT_GE(checked, 3);

        // The sums blur the shade into lit cells beside it.
        const std::uint32_t deep = size[2] - 8;
        const float up = 50.f / (tangent * fogMiddle(deep, size[2]));
        const auto row = static_cast<std::uint32_t>((1.f - up) * 0.5f * static_cast<float>(size[1]));
        std::uint32_t beside = size[0] / 2;
        while (beside < size[0] - 12 && fogCell(column.mCells, size, beside, row, deep).x() < 0.995f)
            ++beside;
        ASSERT_LT(beside, size[0] - 12);
        const auto added = [&](std::uint32_t across) {
            return fogCell(column.mSummed, size, across, row, deep).x()
                - fogCell(column.mSummed, size, across, row, deep - 1).x();
        };
        ASSERT_GT(added(beside + 10), 0.01f);
        EXPECT_LT(added(beside), 0.99f * added(beside + 10));
    }

    TEST_F(MWRenderGpuSceneVk, clamps_the_fog_reference_depth)
    {
        Device& value = shared();

        // The cascade ends 140 units above the floor.
        const FogColumn column = renderFogColumn(value, osg::Vec3d(0., 0., 800.), 300.);
        ASSERT_TRUE(column.mValid);
        const std::array<std::uint32_t, 3>& size = column.mSize;
        const float tangent = static_cast<float>(std::tan(osg::DegreesToRadians(10.0)));
        int checked = 0;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
        {
            const float middle = fogMiddle(slice, size[2]);
            if (middle < 700.f)
                continue;
            // Inside the cascade, clear of the caster.
            const float across = 0.5f + 25.f / (2.f * tangent * middle);
            const auto index = static_cast<std::uint32_t>(across * static_cast<float>(size[0]));
            EXPECT_NEAR(fogCell(column.mCells, size, index, size[1] / 2, slice).x(), 1.f, 0.01f) << slice;
            ++checked;
        }
        EXPECT_GE(checked, 4);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_haze_frame_without_the_fog_define)
    {
        Device& value = shared();

        std::vector<std::byte> plain;
        {
            Scene scene(value, { { "aerialPerspective", "1" } });
            HazeFixture fixture = makeHazeFixture(scene, true);
            plain = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "0" } });
        scene.mScene->setVolumetricFog(true, "medium", 0.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        // The volume is built and never read.
        std::vector<std::byte> volume;
        const ShadowRender off = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }, 0.f, &volume);
        EXPECT_FALSE(volume.empty());
        EXPECT_EQ(off.mPixels, plain);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_fog_during_rebuild)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        HazeFixture fixture = makeHazeFixture(scene, false);
        const osg::Vec4f aerial(1.2f, 0.f, -0.8f, 1.f);
        const ShadowRender before = renderHazeFrame(value, scene, fixture, aerial);
        ASSERT_FALSE(before.mPixels.empty());
        ASSERT_TRUE(std::any_of(
            before.mPixels.begin(), before.mPixels.end(), [](std::byte pixel) { return pixel != std::byte{ 0 }; }));
        ASSERT_EQ(renderHazeFrame(value, scene, fixture, aerial).mPixels, before.mPixels);
        Clockwork::DrawPass pass = makeHazePass(aerial);
        pass.mCamera = fixture.mView->getCamera();
        ASSERT_TRUE(scene.mScene->readsPassInput(pass, Vulkan::Bindings::sPassFog));
        const auto& twins = GpuSceneVkFixture::device(*scene.mScene).mTwins;
        ASSERT_TRUE(std::any_of(twins.begin(), twins.end(), [](const auto& twin) {
            return twin.second != nullptr
                && Clockwork::readsBinding(twin.second->mFragment, 0, Vulkan::Bindings::sFogLightVolume);
        }));
        auto defines = scene.mShaders.getGlobalDefines();
        defines["volumetricFog"] = "0";
        defines["fogLights"] = "0";
        scene.mShaders.setGlobalDefines(defines);
        scene.mScene->setVolumetricFog(false, "low", 0.f);

        const ShadowRender during = renderHazeFrame(value, scene, fixture, aerial);
        EXPECT_FALSE(scene.mScene->twinsCurrent());
        EXPECT_EQ(during.mPixels, before.mPixels);
    }

    /// Every texel's colour is zero; alpha may not be.
    bool holdsNoLight(const std::vector<std::byte>& light)
    {
        for (std::size_t texel = 0; texel + 8 <= light.size(); texel += 8)
            if (std::any_of(light.begin() + texel, light.begin() + texel + 6,
                    [](std::byte bits) { return bits != std::byte{ 0 }; }))
                return false;
        return true;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_fog_frame_without_lights)
    {
        Device& value = shared();

        std::vector<std::byte> closed;
        {
            Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" } });
            scene.mScene->setVolumetricFog(true, "low", 0.f);
            HazeFixture fixture = makeHazeFixture(scene, true);
            lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
            std::vector<std::byte> volume;
            closed = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }, 0.f, &volume).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", "1" } });
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageFogFill]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageFogIntegrate]);
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        std::vector<std::byte> volume;
        std::vector<std::byte> light;
        const ShadowRender lit
            = renderHazeFrame(value, scene, fixture, { 1.2f, 0.f, -0.8f, 1.f }, 0.f, &volume, {}, &light);
        // No light scatters, so the sun's frame stays.
        ASSERT_FALSE(light.empty());
        EXPECT_TRUE(holdsNoLight(light));
        EXPECT_EQ(lit.mPixels, closed);
    }

    TEST_F(MWRenderGpuSceneVk, fills_the_fog_indoors_without_changing_it)
    {
        Device& value = shared();

        // A negative strength is an interior.
        const osg::Vec4f indoors(0.f, 0.f, 0.f, -1.f);
        std::vector<std::byte> closed;
        {
            Scene scene(value, { { "aerialPerspective", "1" } });
            HazeFixture fixture = makeHazeFixture(scene, true);
            lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
            closed = renderHazeFrame(value, scene, fixture, indoors).mPixels;
        }
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        std::vector<std::byte> volume;
        std::vector<std::byte> light;
        const ShadowRender filled = renderHazeFrame(value, scene, fixture, indoors, 0.f, &volume, {}, &light);
        EXPECT_TRUE(GpuSceneVkFixture::device(*scene.mScene).mFogReady);
        ASSERT_FALSE(light.empty());
        EXPECT_TRUE(holdsNoLight(light));
        EXPECT_EQ(filled.mPixels, closed);
    }

    /// Lights a slice along the view axis sees.
    GpuSceneVkFixture::Cluster fogCluster(const std::vector<osg::Vec4f>& lights, float far)
    {
        GpuSceneVkFixture::Cluster cluster;
        cluster.mProjection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 2.0 * sHazeReach);
        cluster.mViewInverse = osg::Matrixd::inverse(hazeEye());
        cluster.mScreenRes = osg::Vec2f(static_cast<float>(sHazeWidth), static_cast<float>(sHazeWidth));
        cluster.mFar = far;
        cluster.mGrid = osg::Vec3i(4, 4, 16);
        cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
        cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
        cluster.mMasks.resize(1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords
                + std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords + lights.size(),
            0);
        // Each light: across, up, depth, radius.
        for (const osg::Vec4f& at : lights)
        {
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(at.x(), at.y(), -at.z(), 1.f);
            light.mDiffuse = osg::Vec4f(1.f, 0.5f, 0.25f, 1.f);
            light.mLinear = 3.f / at.w();
            light.mRadius = at.w();
            // Drawn at the shipped multiplier.
            light.mSpecular.w() = at.w() / SceneUtil::sDefaultLightRadiusMultiplier;
            cluster.mLights.push_back(light);
        }
        return cluster;
    }

    struct FogLights
    {
        std::vector<std::byte> mPixels;
        std::vector<std::byte> mVolume;
        std::vector<std::byte> mLight;
        std::array<std::uint32_t, 3> mSize{};
        std::uint32_t mCapped = 0;
    };

    /// A lit low-size fog frame and its light sums.
    /// @param glow The glow size; zero reads no sums.
    /// @param firstPerson The player's own light's glow share.
    FogLights renderFogLights(Device& value, const GpuSceneVkFixture::Cluster& cluster,
        VkImageView cubes = VK_NULL_HANDLE, float start = 0.f, float end = 8192.f, float glow = 1.f,
        const std::function<void(Clockwork::DrawPass&)>& adjust = {}, float firstPerson = 1.f,
        const Shader::ShaderManager::DefineMap& extra = {}, VkImageView fine = VK_NULL_HANDLE)
    {
        FogLights result;
        Shader::ShaderManager::DefineMap defines
            = { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", glow > 0.f ? "1" : "0" } };
        if (cubes != VK_NULL_HANDLE)
            for (const auto& [key, text] : shadowDefines(1))
                defines[key] = text;
        for (const auto& [key, text] : extra)
            defines[key] = text;
        Scene scene(value, defines);
        scene.mScene->setVolumetricFog(true, "low", glow);
        scene.mScene->setFogLighting(firstPerson, true);
        if (cubes != VK_NULL_HANDLE)
            scene.mScene->setWorldShadows({ cubes, true, fine });
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        // No air, the fog alone.
        const auto dense = [start, end, &adjust](Clockwork::DrawPass& pass) {
            pass.mScene.mFogStart = start;
            pass.mScene.mFogEnd = end;
            if (adjust)
                adjust(pass);
        };
        result.mPixels = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, &result.mVolume, dense,
            glow > 0.f ? &result.mLight : nullptr, &cluster)
                             .mPixels;
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        result.mSize = device.mFogSize;
        const auto* words = static_cast<const std::uint32_t*>(device.mFogTally[1].mMapped);
        for (std::size_t word = 0; words != nullptr && word < 64; ++word)
            result.mCapped += words[word];
        return result;
    }

    /// The low volume's slice bounds, 64 to 8192.
    float fogBound(float slice, std::uint32_t slices)
    {
        return 64.f * std::pow(8192.f / 64.f, slice / static_cast<float>(slices));
    }

    /// Added light one cell scattered, fog from start over 8192.
    osg::Vec3f addedCell(
        const FogLights& fog, std::uint32_t column, std::uint32_t row, std::uint32_t slice, float start = 0.f)
    {
        const osg::Vec4f sum = fogCell(fog.mLight, fog.mSize, column, row, slice);
        const osg::Vec4f before = slice == 0 ? osg::Vec4f() : fogCell(fog.mLight, fog.mSize, column, row, slice - 1);
        // Density and transmittance.
        const float front = slice == 0 ? 0.f : fogBound(static_cast<float>(slice), fog.mSize[2]);
        const float back = fogBound(static_cast<float>(slice + 1), fog.mSize[2]);
        const float seen = 1.f - std::max(0.5f * (front + back) - start, 0.f) / 8192.f;
        const osg::Vec4f added = sum - before;
        // The lit share of the medium, as the integrate.
        constexpr float strength = 0.35f;
        return osg::Vec3f(added.x(), added.y(), added.z()) / (strength * (back - front) / 8192.f * seen);
    }

    /// gpuscene_fogfill.comp's glow share where no sky is, as these volumes.
    constexpr double sInteriorGlow = 0.2;

    /// The fill's glow over a column's cell, light on axis.
    double cellScatter(double front, double back, osg::Vec2d uv, double lightDepth, double radius, double growth)
    {
        // The column's ray, as the fill's viewRay.
        const double tangent = std::tan(osg::DegreesToRadians(30.0));
        osg::Vec3d view((uv.x() * 2.0 - 1.0) * tangent, (1.0 - uv.y() * 2.0) * tangent, -1.0);
        const double stretch = view.length();
        view /= stretch;
        const osg::Vec3d light(0.0, 0.0, -lightDepth);
        const double closest = light * view;
        const double spread = 0.25 * growth * std::max(closest, 64.0);
        const double off = std::max((light - view * closest).length(), spread);
        const double core = radius * 0.125;
        const double mean = 3.0 * (radius - core * std::atan(radius / core)) / (radius * radius * radius);
        constexpr double g = 0.2;
        const double nearest = (light - view * std::clamp(closest, front * stretch, back * stretch)).length();
        if (nearest > 4.0 * (back - front) * stretch)
        {
            const osg::Vec3d toLight = light - view * std::sqrt(front * back) * stretch;
            const double dist = std::max(toLight.length(), spread);
            const double edge = std::clamp((dist / radius - 0.75) / 0.25, 0.0, 1.0);
            const double fade = 1.0 - edge * edge;
            const double phase = (1.0 - g * g) / std::pow(1.0 + g * g - 2.0 * g * (toLight * view) / dist, 1.5);
            return fade * fade * radius / (3.0 * dist) * phase / ((dist * dist + core * core) * mean);
        }
        constexpr int samples = 4096;
        double sum = 0.0;
        // Uniform midpoint integration independently checks the shader's angular quadrature.
        for (int i = 0; i < samples; ++i)
        {
            const double at = (front + (back - front) * (i + 0.5) / samples) * stretch;
            const double along = at - closest;
            const double distance = std::hypot(along, off);
            const double edge = std::clamp((distance / radius - 0.75) / 0.25, 0.0, 1.0);
            const double fade = 1.0 - edge * edge;
            const double attenuation = fade * fade * radius / (3.0 * distance);
            const double phase = (1.0 - g * g) / std::pow(1.0 + g * g + 2.0 * g * along / distance, 1.5);
            sum += attenuation * phase / ((distance * distance + core * core) * mean);
        }
        return sum / samples;
    }

    TEST_F(MWRenderGpuSceneVk, scatters_a_light_with_an_inverse_square_glow)
    {
        Device& value = shared();

        // A light 1000 units down the axis, before the fog.
        const FogLights fog = renderFogLights(
            value, fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f), VK_NULL_HANDLE, 2000.f, 10192.f);
        ASSERT_EQ(fog.mLight.size(), std::size_t{ fog.mSize[0] } * fog.mSize[1] * fog.mSize[2] * 8);
        EXPECT_EQ(fog.mCapped, 0u);
        const std::uint32_t column = fog.mSize[0] / 2;
        const std::uint32_t row = fog.mSize[1] / 2;
        const osg::Vec2d uv((column + 0.5) / fog.mSize[0], (row + 0.5) / fog.mSize[1]);
        const double growth = std::pow(8192.0 / 64.0, 1.0 / fog.mSize[2]) - 1.0;
        int checked = 0;
        for (std::uint32_t slice = 1; slice < fog.mSize[2]; ++slice)
        {
            const float front = fogBound(static_cast<float>(slice), fog.mSize[2]);
            const float back = fogBound(static_cast<float>(slice + 1), fog.mSize[2]);
            const float middle = fogBound(static_cast<float>(slice) + 0.5f, fog.mSize[2]);
            // The cell's ray passes a little off the axis.
            const auto expected
                = static_cast<float>(sInteriorGlow * cellScatter(front, back, uv, 1000.0, 400.0, growth));
            const osg::Vec3f added = addedCell(fog, column, row, slice, 2000.f);
            const float sum = fogCell(fog.mLight, fog.mSize, column, row, slice).x();
            const float before = fogCell(fog.mLight, fog.mSize, column, row, slice - 1).x();
            const float seen = 1.f - std::max(0.5f * (front + back) - 2000.f, 0.f) / 8192.f;
            // Subtracting cumulative half-float values limits faint-cell precision.
            const float rounding
                = (std::abs(sum) + std::abs(before)) / 2048.f / (0.35f * (back - front) / 8192.f * seen);
            if (expected < 0.02f)
            {
                EXPECT_NEAR(added.x(), expected, std::max(3e-3f, rounding)) << slice;
                continue;
            }
            // The record colour, then the falloff.
            EXPECT_NEAR(added.y() / added.x(), 0.5f, 0.02f) << slice;
            EXPECT_NEAR(added.x(), expected, 0.1f * expected + rounding) << slice << " at " << middle;
            ++checked;
        }
        EXPECT_GE(checked, 4);
    }

    TEST_F(MWRenderGpuSceneVk, integrates_physical_fog_attenuation)
    {
        Device& value = shared();

        struct Case
        {
            float mDepth;
            float mRadius;
            float mGlow;
            std::uint32_t mOffset;
            bool mPhysical;
        };
        const std::array cases{ Case{ 1031.f, 400.f, 1.f, 0, false }, Case{ 1031.f, 400.f, 1.f, 0, true },
            Case{ 1031.f, 400.f, 1.f, 11, true }, Case{ 32.f, 400.f, 1.f, 0, true },
            Case{ 1031.f, 120.f, 4.f, 0, true }, Case{ 1031.f, 1600.f, 0.5f, 0, true } };
        const auto energy = [](double scale) {
            const double core = 0.125 * scale;
            double sum = 0.0;
            constexpr int samples = 4096;
            for (int sample = 0; sample < samples; ++sample)
            {
                const double at = (sample + 0.5) / samples;
                const double fade = std::clamp((at - 0.75) / 0.25, 0.0, 1.0);
                const double window = 1.0 - fade * fade;
                sum += at * window * window / (at * at + core * core);
            }
            return sum / samples / (1.0 - core * std::atan(1.0 / core));
        };
        for (const Case& test : cases)
        {
            SCOPED_TRACE(::testing::Message() << test.mDepth << ", " << test.mRadius << ", " << test.mGlow << ", "
                                              << test.mOffset << ", physical " << test.mPhysical);
            const double lightDepth = test.mDepth;
            const double radius = test.mRadius;
            const GpuSceneVkFixture::Cluster cluster
                = fogCluster({ osg::Vec4f(0.f, 0.f, test.mDepth, test.mRadius) }, 8192.f);
            const FogLights fog = renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f, test.mGlow, {}, 1.f,
                { { "physicalFalloff", test.mPhysical ? "1" : "0" } });
            const std::uint32_t column = fog.mSize[0] / 2 + test.mOffset;
            const std::uint32_t row = fog.mSize[1] / 2;
            const auto slice = static_cast<std::uint32_t>(
                std::log(std::max(lightDepth, 64.0) / 64.0) / std::log(8192.0 / 64.0) * fog.mSize[2]);
            const double tangent = std::tan(osg::DegreesToRadians(30.0));
            osg::Vec3d view(((column + 0.5) / fog.mSize[0] * 2.0 - 1.0) * tangent,
                (1.0 - (row + 0.5) / fog.mSize[1] * 2.0) * tangent, -1.0);
            const double stretch = view.length();
            view /= stretch;
            const osg::Vec3d light(0.0, 0.0, -lightDepth);
            const double closest = light * view;
            const double growth = std::pow(8192.0 / 64.0, 1.0 / fog.mSize[2]) - 1.0;
            const double off = std::max((light - view * closest).length(), 0.25 * growth * std::max(closest, 64.0));
            const double front = slice == 0 ? 0.0 : fogBound(static_cast<float>(slice), fog.mSize[2]) * stretch;
            const double back = fogBound(static_cast<float>(slice + 1), fog.mSize[2]) * stretch;
            const double core = radius * 0.125 * test.mGlow;
            const double mean = energy(test.mGlow) / energy(1.0) * 3.0 * (radius - core * std::atan(radius / core))
                / std::pow(radius, 3.0);
            constexpr int samples = 4096;
            double expected = 0.0;
            for (int sample = 0; sample < samples; ++sample)
            {
                const double along = front + (back - front) * (sample + 0.5) / samples - closest;
                const double square = along * along + off * off;
                const double distance = std::sqrt(square);
                double attenuation;
                if (test.mPhysical)
                {
                    const double reference = radius / 3.0;
                    const double window = 1.0 - std::pow(distance / radius, 4.0);
                    const double referenceWindow = 1.0 - 1.0 / 81.0;
                    attenuation = std::min(
                        2.672 * reference * reference / square * std::pow(window / referenceWindow, 2.0), 4.0);
                }
                else
                    attenuation = radius / (3.0 * distance);
                constexpr double phase = 0.2;
                const double scattered
                    = (1.0 - phase * phase) / std::pow(1.0 + phase * phase + 2.0 * phase * along / distance, 1.5);
                expected += attenuation * scattered / ((square + core * core) * mean);
            }
            expected *= sInteriorGlow / samples;
            const osg::Vec3f actual = addedCell(fog, column, row, slice, 2000.f);
            ASSERT_GT(expected, 0.5);
            EXPECT_NEAR(actual.x(), expected, 0.1 * expected);
            EXPECT_NEAR(actual.y(), 0.5 * expected, 0.05 * expected);
        }
    }

    /// A slice's arriving light: sum, axis cell, width.
    struct SliceLight
    {
        double mSum = 0;
        double mAxis = 0;
        double mWidth = 0;
    };

    /// A slice's light per unit medium, from the sums.
    SliceLight sliceLight(const FogLights& fog, std::uint32_t slice, float start, float end)
    {
        const double front = fogBound(static_cast<float>(slice), fog.mSize[2]);
        const double back = fogBound(static_cast<float>(slice + 1), fog.mSize[2]);
        const double tangent = std::tan(osg::DegreesToRadians(30.0));
        // The linear fog's depth at a distance, as hazeAt.
        const auto fogDepth
            = [&](double dist) { return -std::log(1.0 - std::clamp((dist - start) / (end - start), 0.0, 0.995)); };
        SliceLight result;
        double moment = 0;
        for (std::uint32_t row = 0; row < fog.mSize[1]; ++row)
            for (std::uint32_t column = 0; column < fog.mSize[0]; ++column)
            {
                // The integrate's medium: uniform or the slice's own, denser.
                const double stretch = osg::Vec3d(((column + 0.5) / fog.mSize[0] * 2.0 - 1.0) * tangent,
                    (1.0 - (row + 0.5) / fog.mSize[1] * 2.0) * tangent, 1.0)
                                           .length();
                const double slab = fogDepth(back * stretch) - fogDepth(front * stretch);
                const double medium = 0.35 * std::max((back - front) / (end - start), slab);
                const double arriving = (fogCell(fog.mLight, fog.mSize, column, row, slice).x()
                                            - fogCell(fog.mLight, fog.mSize, column, row, slice - 1).x())
                    / medium;
                const double x = column + 0.5 - fog.mSize[0] * 0.5;
                const double y = row + 0.5 - fog.mSize[1] * 0.5;
                result.mSum += arriving;
                moment += arriving * (x * x + y * y);
                if (column == fog.mSize[0] / 2 && row == fog.mSize[1] / 2)
                    result.mAxis = arriving;
            }
        result.mWidth = std::sqrt(moment / result.mSum);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, spreads_a_light_wider_in_denser_fog)
    {
        Device& value = shared();

        // The light before the fog, then behind fog depth 0.3.
        const GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 2100.f, 400.f) }, 8192.f);
        const FogLights clear = renderFogLights(value, cluster, VK_NULL_HANDLE, 2600.f, 10792.f);
        const FogLights dense = renderFogLights(value, cluster, VK_NULL_HANDLE, 0.f, 8192.f);
        ASSERT_EQ(clear.mSize, dense.mSize);
        // The slice holding the light.
        const auto slice
            = static_cast<std::uint32_t>(std::log(2100.0 / 64.0) / std::log(8192.0 / 64.0) * clear.mSize[2]);
        const SliceLight sharp = sliceLight(clear, slice, 2600.f, 10792.f);
        const SliceLight spread = sliceLight(dense, slice, 0.f, 8192.f);
        ASSERT_GT(sharp.mSum, 0.0);
        // Equal energy, a dimmer core, a wider glow.
        EXPECT_NEAR(spread.mSum / sharp.mSum, 1.0, 0.03);
        EXPECT_LT(spread.mAxis / spread.mSum, 0.85 * sharp.mAxis / sharp.mSum);
        EXPECT_GT(spread.mWidth, 1.2 * sharp.mWidth);
    }

    /// Column sums of the last slice, the whole glow.
    std::vector<double> glowColumns(const FogLights& fog)
    {
        std::vector<double> result;
        for (std::uint32_t row = 0; row < fog.mSize[1]; ++row)
            for (std::uint32_t column = 0; column < fog.mSize[0]; ++column)
                result.push_back(fogCell(fog.mLight, fog.mSize, column, row, fog.mSize[2] - 1).x());
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, matches_outdoor_glow_density)
    {
        Device& value = shared();

        const auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        for (const bool physical : { false, true })
        {
            SCOPED_TRACE(physical);
            const auto render = [&](float air, float start, float end = 81920.f) {
                return renderFogLights(value, cluster, VK_NULL_HANDLE, start, end, 1.f,
                    [air](Clockwork::DrawPass& pass) { pass.mScene.mAerial.w() = air; }, 1.f,
                    { { "physicalFalloff", physical ? "1" : "0" } });
            };
            const FogLights empty = render(0.f, 0.f, 1e12f);
            const FogLights thin = render(0.1f, 0.f, 1e12f);
            const FogLights air = render(1.f, 0.f, 1e12f);
            const FogLights fog = render(0.f, 0.f);
            const FogLights interior = render(-1.f, 25395.2f);
            ASSERT_FALSE(empty.mLight.empty());
            EXPECT_TRUE(holdsNoLight(empty.mLight));
            EXPECT_FALSE(holdsNoLight(air.mLight));
            EXPECT_FALSE(holdsNoLight(fog.mLight));
            EXPECT_FALSE(holdsNoLight(interior.mLight));
            const auto thinColumns = glowColumns(thin);
            const auto airColumns = glowColumns(air);
            const double airSum = std::accumulate(airColumns.begin(), airColumns.end(), 0.0);
            ASSERT_GT(airSum, 0.0);
            EXPECT_NEAR(std::accumulate(thinColumns.begin(), thinColumns.end(), 0.0) / airSum, 0.1, 0.005);
        }
    }

    TEST_F(MWRenderGpuSceneVk, glows_in_dark_air)
    {
        Device& value = shared();

        // No fog and no air, outdoors then indoors.
        const auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        for (const float air : { 0.f, -1.f })
        {
            SCOPED_TRACE(air);
            const auto render = [&](float ambient) {
                return renderFogLights(
                    value, cluster, VK_NULL_HANDLE, 0.f, 1e12f, 1.f, [air, ambient](Clockwork::DrawPass& pass) {
                        pass.mScene.mAerial.w() = air;
                        pass.mScene.mSunAmbient = { ambient, ambient, ambient, 1.f };
                    });
            };
            const auto glow = [](const FogLights& fog) {
                const auto columns = glowColumns(fog);
                return std::accumulate(columns.begin(), columns.end(), 0.0);
            };
            const FogLights day = render(0.6f);
            const FogLights dusk = render(0.28f);
            const FogLights night = render(0.1f);
            ASSERT_FALSE(day.mLight.empty());
            EXPECT_GT(glow(night), 1e-3);
            EXPECT_GT(glow(night), 1.5 * glow(dusk));
            EXPECT_GT(glow(dusk), 1e3 * glow(day));
            if (air < 0.f)
                continue;
            // Outdoors the fog itself stays empty.
            EXPECT_TRUE(holdsNoLight(day.mLight));
            EXPECT_TRUE(std::all_of(
                night.mVolume.begin(), night.mVolume.end(), [](std::byte bits) { return bits == std::byte{ 0 }; }));
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_dark_air_glow_out_of_fog)
    {
        Device& value = shared();

        // Thin fog, outdoors then indoors.
        const auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        for (const float air : { 0.f, -1.f })
        {
            SCOPED_TRACE(air);
            const auto render = [&](float ambient) {
                return renderFogLights(
                    value, cluster, VK_NULL_HANDLE, 0.f, 1.0e5f, 1.f, [air, ambient](Clockwork::DrawPass& pass) {
                        pass.mScene.mAerial.w() = air;
                        pass.mScene.mSunAmbient = { ambient, ambient, ambient, 1.f };
                    });
            };
            const auto glow = [](const FogLights& fog) {
                const auto columns = glowColumns(fog);
                return std::accumulate(columns.begin(), columns.end(), 0.0);
            };
            const double day = glow(render(0.6f));
            const double night = glow(render(0.1f));
            ASSERT_GT(day, 0.0);
            // The fog lights the air alike by day and night.
            EXPECT_NEAR(night, day, 1e-3 * day);
        }
    }

    /// One fog frame's cells, sums and light sums.
    struct FogSums
    {
        std::vector<std::byte> mCells;
        std::vector<std::byte> mVolume;
        std::vector<std::byte> mLight;
        std::array<std::uint32_t, 3> mSize{};
    };

    /// @param edit Changes the integration's source when set.
    FogSums renderFogSums(Device& value, std::string_view quality, float glow,
        const std::function<void(Clockwork::DrawPass&)>& adjust,
        const std::function<std::string(const std::string&)>& edit = {})
    {
        FogSums result;
        Scene scene(
            value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", glow > 0.f ? "1" : "0" } });
        scene.mScene->setVolumetricFog(true, quality, glow);
        scene.mScene->setFogLighting(1.f, true);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        std::array<VkPipeline, 2> edited{};
        if (edit)
        {
            EXPECT_TRUE(GpuSceneVkFixture::editFogIntegrate(*scene.mScene, edit));
            edited = GpuSceneVkFixture::fogIntegrate(*scene.mScene);
        }
        // Two lights, one deep in the fog.
        const auto cluster
            = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f), osg::Vec4f(300.f, -200.f, 3000.f, 900.f) }, 8192.f);
        renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 1.f }, 0.f, &result.mVolume, adjust,
            glow > 0.f ? &result.mLight : nullptr, &cluster, &result.mCells);
        // The frame ran the edited source.
        if (edit)
        {
            EXPECT_EQ(GpuSceneVkFixture::fogIntegrate(*scene.mScene), edited);
        }
        result.mSize = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
        return result;
    }

    /// Halves further apart than one rounding step.
    std::size_t fogMismatches(const std::vector<std::byte>& first, const std::vector<std::byte>& second)
    {
        std::size_t count = 0;
        for (std::size_t at = 0; at + 1 < std::min(first.size(), second.size()); at += 2)
        {
            std::uint16_t a = 0;
            std::uint16_t b = 0;
            std::memcpy(&a, first.data() + at, sizeof(a));
            std::memcpy(&b, second.data() + at, sizeof(b));
            const float x = halfToFloat(a);
            const float y = halfToFloat(b);
            if (a != b && !(std::abs(x - y) <= std::ldexp(std::max(std::abs(x), std::abs(y)), -10) + 1e-7f))
                ++count;
        }
        return count;
    }

    TEST_F(MWRenderGpuSceneVk, sums_fog_further_ahead)
    {
        Device& value = shared();

        // Loads one slice ahead, as the walk did.
        const auto walk = [](const std::string& source) {
            const std::string key = "#define FOG_AHEAD ";
            const std::size_t at = source.find(key);
            if (at == std::string::npos)
            {
                ADD_FAILURE() << "no load distance";
                return source;
            }
            std::string edited = source;
            edited.replace(at + key.size(), edited.find('\n', at) - at - key.size(), "1");
            return edited;
        };
        struct Case
        {
            float mGlow;
            float mAir;
            float mEnd;
            float mAmbient;
        };
        // Lit fog, interior, dark air, then fog without lights.
        constexpr std::array cases{ Case{ 1.f, 1.f, 8192.f, 1.f }, Case{ 1.f, -1.f, 8192.f, 1.f },
            Case{ 1.f, 0.f, 1e12f, 0.1f }, Case{ 0.f, 1.f, 8192.f, 1.f } };
        for (const std::string_view quality : { "low", "medium", "high" })
        {
            for (const Case& item : cases)
            {
                SCOPED_TRACE(
                    std::string(quality) + " air " + std::to_string(item.mAir) + " glow " + std::to_string(item.mGlow));
                const auto adjust = [&item](Clockwork::DrawPass& pass) {
                    pass.mScene.mAerial.w() = item.mAir;
                    pass.mScene.mFogStart = 0.f;
                    pass.mScene.mFogEnd = item.mEnd;
                    pass.mScene.mSunAmbient = { item.mAmbient, item.mAmbient, item.mAmbient, 1.f };
                };
                const FogSums scan = renderFogSums(value, quality, item.mGlow, adjust);
                const FogSums serial = renderFogSums(value, quality, item.mGlow, adjust, walk);
                const std::size_t bytes = std::size_t{ scan.mSize[0] } * scan.mSize[1] * scan.mSize[2] * 8;
                ASSERT_EQ(scan.mCells.size(), bytes);
                // Both integrations read the same fill.
                EXPECT_EQ(scan.mCells, serial.mCells);
                if (item.mAir >= 0.f)
                {
                    ASSERT_EQ(scan.mVolume.size(), bytes);
                    EXPECT_EQ(fogMismatches(scan.mVolume, serial.mVolume), 0u);
                }
                if (item.mAir > 0.f && item.mGlow > 0.f)
                {
                    // The column crosses the inflow's sharp share threshold.
                    const auto depth = [&serial](std::uint32_t slice) {
                        return fogCell(serial.mVolume, serial.mSize, serial.mSize[0] / 2, serial.mSize[1] / 2, slice)
                            .w();
                    };
                    EXPECT_LT(depth(0), 0.02f);
                    EXPECT_GT(depth(serial.mSize[2] - 1), 0.1f);
                }
                if (item.mGlow > 0.f)
                {
                    ASSERT_EQ(scan.mLight.size(), bytes);
                    EXPECT_FALSE(holdsNoLight(serial.mLight));
                    EXPECT_EQ(fogMismatches(scan.mLight, serial.mLight), 0u);
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, dims_distant_fog_lights)
    {
        Device& value = shared();

        for (const bool physical : { false, true })
        {
            SCOPED_TRACE(physical);
            const auto render = [&](float distance, float radius, float visibility) {
                return renderFogLights(value, fogCluster({ osg::Vec4f(0.f, 0.f, distance, radius) }, 8192.f),
                    VK_NULL_HANDLE, 25395.2f, 81920.f, 1.f,
                    [visibility](Clockwork::DrawPass& pass) {
                        pass.mScene.mAerial.w() = 1.f;
                        pass.mScene.mVisibility = visibility;
                    },
                    1.f, { { "physicalFalloff", physical ? "1" : "0" } });
            };
            const auto clear = glowColumns(render(3000.f, 400.f, 1000.f));
            const auto opaque = glowColumns(render(3000.f, 400.f, 30.f));
            const auto near = glowColumns(render(200.f, 80.f, 30.f));
            const double clearSum = std::accumulate(clear.begin(), clear.end(), 0.0);
            ASSERT_GT(clearSum, 0.0);
            EXPECT_GT(std::accumulate(near.begin(), near.end(), 0.0), 0.0);
            EXPECT_LT(std::accumulate(opaque.begin(), opaque.end(), 0.0), 0.01 * clearSum);
        }
    }

    TEST_F(MWRenderGpuSceneVk, fades_glows_toward_the_volume_end)
    {
        Device& value = shared();

        // The volume ends at the fog end, or at 8192.
        struct Case
        {
            float mEnd;
            float mRadius;
            float mAmbient;
        };
        for (const Case& test : { Case{ 4096.f, 1200.f, 1.f }, Case{ 1e12f, 2000.f, 0.1f } })
        {
            SCOPED_TRACE(test.mEnd);
            const double reach = std::min(test.mEnd, 8192.f);
            // The summed glow, with fog dimming and screen size undone.
            const auto glow = [&](double share) {
                const auto depth = static_cast<float>(share * reach);
                const FogLights fog
                    = renderFogLights(value, fogCluster({ osg::Vec4f(0.f, 0.f, depth, test.mRadius) }, 81920.f),
                        VK_NULL_HANDLE, 0.f, test.mEnd, 1.f,
                        [&test](Clockwork::DrawPass& pass) {
                            pass.mScene.mAerial.w() = 0.f;
                            pass.mScene.mSunAmbient = { test.mAmbient, test.mAmbient, test.mAmbient, 1.f };
                        },
                        1.f, { { "exponentialFog", "1" } });
                const auto columns = glowColumns(fog);
                const double seen = std::exp(-2.0 * depth / test.mEnd);
                return std::accumulate(columns.begin(), columns.end(), 0.0) * share * share / seen;
            };
            const double full = glow(0.6);
            ASSERT_GT(full, 0.0);
            // Whole before the fade, half faded midway.
            EXPECT_NEAR(glow(0.72) / full, 1.0, 0.15);
            const double midway = glow(0.875) / full;
            EXPECT_GT(midway, 0.25);
            EXPECT_LT(midway, 0.75);
            // Gone before the light reaches the far slice.
            EXPECT_LT(glow(0.98) / full, 0.05);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_fog_slice_glows)
    {
        Device& value = shared();

        for (bool physical : { false, true })
        {
            SCOPED_TRACE(physical);
            std::vector<double> energy;
            for (float depth : { 4860.f, 4910.f, 4960.f, 5010.f, 5060.f })
            {
                const FogLights fog = renderFogLights(value,
                    fogCluster({ osg::Vec4f(0.f, 0.f, depth, 250.f) }, 81920.f), VK_NULL_HANDLE, 0.f, 1e12f, 1.f,
                    [](Clockwork::DrawPass& pass) {
                        pass.mScene.mAerial.w() = 0.f;
                        pass.mScene.mSunAmbient = { 0.1f, 0.1f, 0.1f, 1.f };
                    },
                    1.f, { { "physicalFalloff", physical ? "1" : "0" } });
                const auto columns = glowColumns(fog);
                energy.push_back(std::accumulate(columns.begin(), columns.end(), 0.0) * depth * depth);
            }
            const auto [low, high] = std::minmax_element(energy.begin(), energy.end());
            ASSERT_GT(*high, 0.0);
            EXPECT_GE(*low / *high, 0.8);
        }
    }

    /// Columns from the axis enclosing half the glow.
    double halfGlowRadius(const FogLights& fog, const std::vector<double>& columns)
    {
        std::vector<std::pair<double, double>> rings;
        double total = 0;
        for (std::uint32_t row = 0; row < fog.mSize[1]; ++row)
            for (std::uint32_t column = 0; column < fog.mSize[0]; ++column)
            {
                const double value = columns[row * fog.mSize[0] + column];
                rings.emplace_back(
                    std::hypot(column + 0.5 - fog.mSize[0] * 0.5, row + 0.5 - fog.mSize[1] * 0.5), value);
                total += value;
            }
        std::sort(rings.begin(), rings.end());
        double sum = 0;
        for (const auto& [radius, value] : rings)
        {
            sum += value;
            if (sum >= 0.5 * total)
                return radius;
        }
        return 0;
    }

    TEST_F(MWRenderGpuSceneVk, sizes_a_lights_glow_by_the_setting)
    {
        Device& value = shared();

        // A light 1000 units down the axis, before the fog.
        const GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        const FogLights base = renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f);
        const FogLights wide = renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f, 2.f);
        const std::vector<double> baseColumns = glowColumns(base);
        const std::vector<double> wideColumns = glowColumns(wide);
        const double baseSum = std::accumulate(baseColumns.begin(), baseColumns.end(), 0.0);
        const double wideSum = std::accumulate(wideColumns.begin(), wideColumns.end(), 0.0);
        ASSERT_GT(baseSum, 0.0);
        const std::size_t axis = std::size_t{ base.mSize[1] } / 2 * base.mSize[0] + base.mSize[0] / 2;
        // Equal light, a dimmer core, a wider glow.
        EXPECT_NEAR(wideSum / baseSum, 1.0, 0.05);
        EXPECT_LT(wideColumns[axis], 0.75 * baseColumns[axis]);
        EXPECT_GT(halfGlowRadius(wide, wideColumns), 1.2 * halfGlowRadius(base, baseColumns));

        // Zero adds nothing to the frame.
        const FogLights off = renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f, 0.f);
        const FogLights dark = renderFogLights(value, fogCluster({}, 8192.f), VK_NULL_HANDLE, 2000.f, 10192.f);
        EXPECT_FALSE(off.mVolume.empty());
        EXPECT_NE(base.mPixels, dark.mPixels);
        EXPECT_EQ(off.mPixels, dark.mPixels);
    }

    TEST_F(MWRenderGpuSceneVk, scales_the_players_own_glow_in_first_person)
    {
        Device& value = shared();

        // A light 1000 units down the axis, before the fog.
        const GpuSceneVkFixture::Cluster placed = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        GpuSceneVkFixture::Cluster own = placed;
        own.mLights[0].mPosition.w() = -1.f;
        const auto render = [&](const GpuSceneVkFixture::Cluster& cluster, float firstPerson) {
            return renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f, 1.f, {}, firstPerson);
        };
        const FogLights full = render(placed, 1.f);
        const std::vector<double> fullColumns = glowColumns(full);
        const double fullSum = std::accumulate(fullColumns.begin(), fullColumns.end(), 0.0);
        ASSERT_GT(fullSum, 0.0);
        // At zero the own light adds no fog light.
        EXPECT_TRUE(holdsNoLight(render(own, 0.f).mLight));
        // At one it glows like any light.
        EXPECT_EQ(render(own, 1.f).mLight, full.mLight);
        const std::vector<double> quarter = glowColumns(render(own, 0.25f));
        EXPECT_NEAR(std::accumulate(quarter.begin(), quarter.end(), 0.0) / fullSum, 0.25, 0.01);
        // Other lights keep their glow.
        EXPECT_EQ(render(placed, 0.f).mLight, full.mLight);
    }

    TEST_F(MWRenderGpuSceneVk, glows_a_carried_light_at_the_placed_reach)
    {
        Device& value = shared();

        // A placed light 1000 units down the axis.
        const GpuSceneVkFixture::Cluster placed = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        // Held, it lights surfaces twice as far.
        GpuSceneVkFixture::Cluster carried = placed;
        carried.mLights[0].mRadius *= 2.f;
        GpuSceneVkFixture::Cluster wide = carried;
        carried.mLights[0].mPosition.w() = 0.5f;
        const auto render = [&](const GpuSceneVkFixture::Cluster& cluster) {
            return renderFogLights(value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f);
        };
        const auto total = [](const FogLights& fog) {
            const std::vector<double> columns = glowColumns(fog);
            return std::accumulate(columns.begin(), columns.end(), 0.0);
        };
        const FogLights glow = render(placed);
        ASSERT_GT(total(glow), 0.0);
        // The fog sees the placed reach.
        const FogLights held = render(carried);
        EXPECT_TRUE(held.mLight == glow.mLight) << "glow " << total(held) << " against " << total(glow);
        // The whole reach would glow farther.
        EXPECT_GT(total(render(wide)), 1.2 * total(glow));
        // Physical falloff: the glow keeps the placed light's cap.
        const auto physical = [&](const GpuSceneVkFixture::Cluster& cluster) {
            return renderFogLights(
                value, cluster, VK_NULL_HANDLE, 2000.f, 10192.f, 1.f, {}, 1.f, { { "physicalFalloff", "1" } });
        };
        const FogLights physicalGlow = physical(placed);
        const FogLights physicalHeld = physical(carried);
        EXPECT_TRUE(physicalHeld.mLight == physicalGlow.mLight)
            << "glow " << total(physicalHeld) << " against " << total(physicalGlow);
    }

    /// The sky floor under the sky state, at the eye.
    osg::ref_ptr<osg::Group> skyFloor(Scene& scene, bool bolt = false)
    {
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform(osg::Matrixd::inverse(hazeEye()));
        osg::StateSet* state = root->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        osg::ref_ptr<osg::Depth> depth = new SceneUtil::AutoDepth;
        depth->setWriteMask(false);
        state->setAttributeAndModes(depth);
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->addUniform(new osg::Uniform("pass", -1));
        state->addUniform(new osg::Uniform("diffuseMap", 0));
        root->addChild(createSkyFloor());
        if (bolt)
            root->addChild(createSkyBolt());
        scene.mScene->capture(*root, GpuProducer::Sky);
        return root;
    }

    TEST_F(MWRenderGpuSceneVk, clamps_classic_sky_floor)
    {
        Device& value = shared();

        for (const bool classic : { false, true })
        {
            SCOPED_TRACE(classic);
            for (const bool overrange : { false, true })
            {
                SCOPED_TRACE(overrange);
                Scene scene(value, { { "classicWeather", classic ? "1" : "0" } });
                osg::Group* root = scene.mScene->getNode();
                root->addChild(skyFloor(scene));
                osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
                view->setViewMatrix(hazeEye());
                cullFrame(*root, *view, 0);
                scene.mScene->sealFrame(0);
                const osg::Vec4f input
                    = overrange ? osg::Vec4f(2.f, -0.5f, 0.5f, 1.f) : osg::Vec4f(0.5f, 0.25f, 0.125f, 1.f);
                const RenderedScene rendered = renderScene(
                    value, scene, *view, 0, 0, false, false, false, nullptr,
                    [&](Clockwork::DrawPass& pass) { pass.mScene.mFogColour = input; }, VK_FORMAT_R16G16B16A16_SFLOAT);
                ASSERT_EQ(rendered.mDraws, 1u);
                const osg::Vec4f actual = fogCell(rendered.mPixels, { sTransparencyWidth, sTransparencyHeight, 1 },
                    sTransparencyWidth / 2, sTransparencyHeight / 2, 0);
                for (unsigned int channel = 0; channel < 3; ++channel)
                {
                    const float expected = classic && overrange ? std::clamp(input[channel], 0.f, 1.f) : 0.f;
                    EXPECT_NEAR(actual[channel], expected, 1.f / 255.f);
                }
            }
        }
    }

    /// The last slice's light at a screen point, filtered.
    osg::Vec3f lastSliceLight(
        const std::vector<std::byte>& light, const std::array<std::uint32_t, 3>& size, float u, float v)
    {
        const float x = std::clamp(u * static_cast<float>(size[0]) - 0.5f, 0.f, static_cast<float>(size[0] - 1));
        const float y = std::clamp(v * static_cast<float>(size[1]) - 0.5f, 0.f, static_cast<float>(size[1] - 1));
        const auto left = static_cast<std::uint32_t>(x);
        const auto top = static_cast<std::uint32_t>(y);
        const std::uint32_t right = std::min(left + 1, size[0] - 1);
        const std::uint32_t bottom = std::min(top + 1, size[1] - 1);
        const float across = x - static_cast<float>(left);
        const float down = y - static_cast<float>(top);
        const auto at = [&](std::uint32_t column, std::uint32_t row) {
            const osg::Vec4f cell = fogCell(light, size, column, row, size[2] - 1);
            return osg::Vec3f(cell.x(), cell.y(), cell.z());
        };
        return (at(left, top) * (1.f - across) + at(right, top) * across) * (1.f - down)
            + (at(left, bottom) * (1.f - across) + at(right, bottom) * across) * down;
    }

    TEST_F(MWRenderGpuSceneVk, builds_the_bolt_before_its_first_strike)
    {
        Device& value = shared();

        // lib/sky/passes.glsl's PASS_BOLT.
        constexpr int boltPass = 8;
        const auto render = [&](bool bolt, bool* built) {
            Scene scene(value);
            HazeFixture fixture = makeHazeFixture(scene, true);
            lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
            fixture.mRoot->addChild(skyFloor(scene, bolt));
            const ShadowRender frame = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 0.f });
            if (built != nullptr)
                for (const auto& bucket : GpuSceneVkFixture::buckets(*scene.mScene))
                {
                    int pass = -1;
                    const osg::Uniform* uniform = bucket.mStateSet->getUniform("pass");
                    *built = *built || (uniform != nullptr && uniform->get(pass) && pass == boltPass);
                }
            return frame;
        };
        bool built = false;
        const ShadowRender dark = render(true, &built);
        // No strike yet: its bucket exists and draws nothing.
        EXPECT_TRUE(built);
        EXPECT_EQ(largestDifference(dark.mPixels, render(false, nullptr).mPixels), 0);
    }

    TEST_F(MWRenderGpuSceneVk, glows_past_the_volume_and_the_sky)
    {
        Device& value = shared();

        // Fog to 8192; walls at 24000, open sky between.
        const osg::Vec3f fogColour(0.1f, 0.1f, 0.1f);
        const auto fogged = [&](Clockwork::DrawPass& pass) {
            pass.mScene.mFogColour = osg::Vec4f(fogColour, 1.f);
            pass.mScene.mFogStart = 0.f;
            pass.mScene.mFogEnd = 8192.f;
        };
        const GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        std::array<std::uint32_t, 3> size{};
        const auto render = [&](const GpuSceneVkFixture::Cluster* lights, std::vector<std::byte>* light) {
            Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", "1" } });
            scene.mScene->setVolumetricFog(true, "low", 1.f);
            HazeFixture fixture = makeHazeFixture(scene, true);
            lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
            fixture.mRoot->addChild(skyFloor(scene));
            std::vector<std::byte> volume;
            // The game clears to the fog colour.
            const ShadowRender frame = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, &volume,
                fogged, light, lights, nullptr, osg::Vec4f(fogColour, 1.f));
            size = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
            return frame;
        };
        const ShadowRender dark = render(nullptr, nullptr);
        std::vector<std::byte> light;
        const ShadowRender lit = render(&cluster, &light);
        ASSERT_FALSE(light.empty());

        const auto point
            = [](int pixel) { return (static_cast<float>(pixel) + 0.5f) / static_cast<float>(sHazeWidth); };
        // Pixels on the walls, then on the open sky.
        const std::array<std::array<int, 2>, 2> walls{ { { 32, 22 }, { 32, 41 } } };
        const std::array<std::array<int, 2>, 2> open{ { { 32, 32 }, { 26, 32 } } };
        for (const auto& [x, y] : walls)
        {
            const osg::Vec3f glow = lastSliceLight(light, size, point(x), point(y));
            const osg::Vec3f added = hazePixel(lit, point(x), point(y)) - hazePixel(dark, point(x), point(y));
            EXPECT_GT(glow.x(), 4.f / 255.f) << x << " " << y;
            for (int channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(added[channel], glow[channel], 1.5f / 255.f) << x << " " << y << " " << channel;
        }
        for (const auto& [x, y] : open)
        {
            const osg::Vec3f glow = lastSliceLight(light, size, point(x), point(y));
            EXPECT_GT(glow.x(), 4.f / 255.f) << x << " " << y;
            const osg::Vec3f clear = hazePixel(dark, point(x), point(y));
            const osg::Vec3f seen = hazePixel(lit, point(x), point(y));
            for (int channel = 0; channel < 3; ++channel)
            {
                // Without glow the fog colour stays.
                EXPECT_NEAR(clear[channel], fogColour[channel], 1.f / 255.f) << x << " " << y << " " << channel;
                EXPECT_NEAR(seen[channel], fogColour[channel] + glow[channel], 1.5f / 255.f)
                    << x << " " << y << " " << channel;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, scatters_no_light_past_its_cluster_list)
    {
        Device& value = shared();

        // Grid ends at 900; light spans 600 to 1400.
        const FogLights fog = renderFogLights(value, fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 900.f));
        ASSERT_FALSE(fog.mLight.empty());
        int inside = 0;
        int outside = 0;
        for (std::uint32_t slice = 1; slice < fog.mSize[2]; ++slice)
        {
            const float middle = fogBound(static_cast<float>(slice) + 0.5f, fog.mSize[2]);
            const float added = addedCell(fog, fog.mSize[0] / 2, fog.mSize[1] / 2, slice).x();
            if (middle > 620.f && middle < 860.f)
            {
                EXPECT_GT(added, 0.01 * sInteriorGlow) << slice;
                ++inside;
            }
            else if (middle > 940.f && middle < 1350.f)
            {
                EXPECT_EQ(added, 0.f) << slice;
                ++outside;
            }
        }
        EXPECT_GE(inside, 2);
        EXPECT_GE(outside, 2);

        // Above the axis, in the top tile row alone.
        const FogLights above = renderFogLights(value, fogCluster({ osg::Vec4f(0.f, 430.f, 1000.f, 120.f) }, 8192.f));
        const float tangent = static_cast<float>(std::tan(osg::DegreesToRadians(30.0)));
        const auto row = static_cast<std::uint32_t>((0.5f - 430.f / (2.f * tangent * 1000.f)) * above.mSize[1]);
        float top = 0.f;
        float bottom = 0.f;
        for (std::uint32_t slice = 1; slice < above.mSize[2]; ++slice)
        {
            top += addedCell(above, above.mSize[0] / 2, row, slice).x();
            bottom += addedCell(above, above.mSize[0] / 2, above.mSize[1] - 1 - row, slice).x();
        }
        EXPECT_GT(top, 0.05 * sInteriorGlow);
        EXPECT_EQ(bottom, 0.f);
    }

    TEST_F(MWRenderGpuSceneVk, skips_lights_under_water)
    {
        Device& value = shared();

        // A cyan light below the eye, behind thick fog.
        GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, -200.f, 4000.f, 800.f) }, 8192.f);
        cluster.mLights[0].mDiffuse = osg::Vec4f(0.f, 0.5f, 0.6f, 1.f);
        const auto render = [&](float water) {
            return renderFogLights(
                value, cluster, VK_NULL_HANDLE, 0.f, 8192.f, 1.f, [water](Clockwork::DrawPass& pass) {
                    pass.mScene.mAerial = osg::Vec4f(0.f, 0.f, 0.f, 0.f);
                    pass.mScene.mWaterEnabled = true;
                    pass.mScene.mWaterHeight = water;
                });
        };
        // The water above the light, then below it.
        const FogLights under = render(-100.f);
        const FogLights over = render(-300.f);
        ASSERT_FALSE(under.mLight.empty());
        EXPECT_TRUE(holdsNoLight(under.mLight));

        // Above the water it glows in its own colour.
        osg::Vec3d sum;
        for (std::uint32_t row = 0; row < over.mSize[1]; ++row)
            for (std::uint32_t column = 0; column < over.mSize[0]; ++column)
            {
                const osg::Vec4f cell = fogCell(over.mLight, over.mSize, column, row, over.mSize[2] - 1);
                sum += osg::Vec3d(cell.x(), cell.y(), cell.z());
            }
        EXPECT_GT(sum.y(), 0.1);
        EXPECT_EQ(sum.x(), 0.0);
        EXPECT_NEAR(sum.y() / sum.z(), 0.5 / 0.6, 0.02);
    }

    TEST_F(MWRenderGpuSceneVk, counts_cells_past_the_light_cap)
    {
        Device& value = shared();

        // Nine lights in one cluster, the first the dimmest.
        const auto crowd = [](int first) {
            std::vector<osg::Vec4f> lights;
            for (int index = first; index < 9; ++index)
                lights.emplace_back(static_cast<float>(index % 3) * 5.f, static_cast<float>(index / 3) * 5.f, 1000.f,
                    300.f + 10.f * static_cast<float>(index));
            return lights;
        };
        const FogLights eight = renderFogLights(value, fogCluster(crowd(1), 8192.f));
        EXPECT_EQ(eight.mCapped, 0u);
        const FogLights crowded = renderFogLights(value, fogCluster(crowd(0), 8192.f));
        EXPECT_GT(crowded.mCapped, 0u);
        // Where the cap binds the dimmest light drops.
        const std::uint32_t slice = 24;
        const osg::Vec3f all = addedCell(crowded, crowded.mSize[0] / 2, crowded.mSize[1] / 2, slice);
        const osg::Vec3f kept = addedCell(eight, eight.mSize[0] / 2, eight.mSize[1] / 2, slice);
        EXPECT_NEAR(all.x(), kept.x(), 0.02f * kept.x() + 1e-3f);
    }

    /// Six cube faces, one of them all caster.
    struct FogCubes
    {
        Vulkan::ImageHandle mImage;
        VkImageView mArray = VK_NULL_HANDLE;
    };

    /// Every face all caster.
    constexpr std::uint32_t sEveryFace = 7;

    FogCubes makeFogCubes(Device& value, std::uint32_t shaded, std::uint32_t size = 256)
    {
        FogCubes result;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        options.mLayers = 6;
        result.mImage = Vulkan::createTarget(*value.mDevice, options, "fog test cubes");
        VkImageViewCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.image = result.mImage.mImage;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        info.format = options.mFormat;
        info.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 6 };
        Vulkan::check(value.mDevice->commands().createView(&info, nullptr, &result.mArray), "vkCreateImageView");

        value.mRing->begin(0);
        const VkCommandBuffer commands = value.mRing->commands();
        for (std::uint32_t face = 0; face < 6; ++face)
        {
            imageBarrier(commands, result.mImage.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, face);
            // Depth zero is a caster at the light.
            const VkClearDepthStencilValue depth{ face == shaded || shaded == sEveryFace ? 0.f : 1.f, 0 };
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, face, 1 };
            vkCmdClearDepthStencilImage(
                commands, result.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depth, 1, &range);
            imageBarrier(commands, result.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, face);
        }
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        return result;
    }

    /// The mask words: no cones, the light's one cube.
    std::vector<std::uint32_t> fogMasks(bool fine = false)
    {
        constexpr std::size_t cones
            = 1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords;
        std::vector<std::uint32_t> masks(
            cones + std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords, 0);
        // The light 1000 down the axis, near 1, far 1000.
        const std::array<float, 5> record{ 0.f, -sHazeReach + 1000.f, 0.f, 1000.f / 999.f, 1000.f / 999.f };
        std::memcpy(masks.data() + cones, record.data(), sizeof(record));
        masks[cones + 5] = fine ? SceneUtil::WorldShadowManager::sFineLayer : 0u;
        masks[cones + 6] = 0;
        const float weight = 1.f;
        std::memcpy(&masks[cones + 7], &weight, sizeof(weight));
        masks.push_back(1u << Vulkan::Bindings::sShadowSlots);
        return masks;
    }

    /// Clear toward the eye, dark behind face 2.
    void expectCubeShadow(const FogLights& open, const FogLights& shaded)
    {
        int front = 0;
        int behind = 0;
        for (std::uint32_t slice = 1; slice < shaded.mSize[2]; ++slice)
        {
            const float middle = fogBound(static_cast<float>(slice) + 0.5f, shaded.mSize[2]);
            const std::uint32_t column = shaded.mSize[0] / 2;
            const std::uint32_t row = shaded.mSize[1] / 2;
            const float lit = addedCell(open, column, row, slice, 2000.f).x();
            const float cast = addedCell(shaded, column, row, slice, 2000.f).x();
            if (middle > 700.f && middle < 950.f)
            {
                // Toward the eye the cube is clear.
                EXPECT_NEAR(cast, lit, 0.03f * lit + 3e-3f) << slice;
                front += lit > 0.02f ? 1 : 0;
            }
            else if (middle > 1050.f && middle < 1350.f)
            {
                EXPECT_GT(lit, 0.01f) << slice;
                EXPECT_LT(cast, 3e-3f) << slice;
                ++behind;
            }
        }
        EXPECT_GE(front, 2);
        EXPECT_GE(behind, 2);
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_fog_behind_a_cube_caster)
    {
        Device& value = shared();

        // Face 2 faces away from the eye, all caster.
        const auto render = [&](std::uint32_t shadedFace) {
            FogCubes cubes = makeFogCubes(value, shadedFace);
            GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
            cluster.mMasks = fogMasks();
            cluster.mMaskFrame = 1;
            // Clear air before the fog: no spread fills the shadow.
            FogLights result = renderFogLights(value, cluster, cubes.mArray, 2000.f, 10192.f);
            value.mDevice->commands().destroyView(cubes.mArray, nullptr);
            Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
            return result;
        };
        const FogLights open = render(6);
        const FogLights shaded = render(2);
        ASSERT_FALSE(shaded.mLight.empty());
        expectCubeShadow(open, shaded);
    }

    TEST_F(MWRenderGpuSceneVk, hides_a_fixture_glow)
    {
        Device& value = shared();

        const auto render = [&](bool fixture) {
            FogCubes cubes = makeFogCubes(value, 6);
            GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
            cluster.mMasks = fogMasks();
            cluster.mMaskFrame = 1;
            if (fixture)
            {
                // Light 0's shade, its cone toward the eye.
                const std::array<float, 10> cone{ 0.f, 0.f, -1000.f, 1.f, 400.f, 0.f, 0.f, 1.f, 0.5f, 1.f };
                cluster.mMasks[0] = 1;
                cluster.mMasks[1] = 0;
                std::memcpy(&cluster.mMasks[2], cone.data(), sizeof(cone));
            }
            FogLights result = renderFogLights(value, cluster, cubes.mArray, 2000.f, 10192.f);
            value.mDevice->commands().destroyView(cubes.mArray, nullptr);
            Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
            return result;
        };
        const FogLights open = render(false);
        const FogLights hidden = render(true);
        ASSERT_FALSE(hidden.mLight.empty());
        int front = 0;
        int behind = 0;
        for (std::uint32_t slice = 1; slice < hidden.mSize[2]; ++slice)
        {
            const float middle = fogBound(static_cast<float>(slice) + 0.5f, hidden.mSize[2]);
            const std::uint32_t column = hidden.mSize[0] / 2;
            const std::uint32_t row = hidden.mSize[1] / 2;
            const float lit = addedCell(open, column, row, slice, 2000.f).x();
            const float shaded = addedCell(hidden, column, row, slice, 2000.f).x();
            if (middle > 850.f && middle < 980.f)
            {
                // Inside the cone the shade takes the glow.
                EXPECT_GT(lit, 0.02f) << slice;
                EXPECT_LT(shaded, 0.5f * lit) << slice;
                ++front;
            }
            else if (middle > 1050.f && middle < 1350.f)
            {
                // Behind the light the cone is gone.
                EXPECT_NEAR(shaded, lit, 0.03f * lit + 3e-3f) << slice;
                ++behind;
            }
        }
        EXPECT_GE(front, 1);
        EXPECT_GE(behind, 2);
    }

    TEST_F(MWRenderGpuSceneVk, toggles_meshless_fog_shadows)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["aerialPerspective"] = "1";
        defines["volumetricFog"] = "1";
        defines["fogLights"] = "1";
        Scene scene(value, defines);
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        const auto render = [&](bool meshless, bool enabled, std::uint32_t face) {
            FogCubes cubes = makeFogCubes(value, face);
            auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
            cluster.mLights[0].mAmbient.w() = meshless ? 1.f : 0.f;
            cluster.mMasks = fogMasks();
            if (face == 6)
                cluster.mMasks[1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords + 6]
                    = 0x3fu;
            cluster.mMaskFrame = fixture.mFrame + 1;
            scene.mScene->setFogLighting(1.f, enabled);
            scene.mScene->setWorldShadows({ cubes.mArray, true });
            FogLights result;
            result.mPixels = renderHazeFrame(
                value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, &result.mVolume,
                [](Clockwork::DrawPass& pass) {
                    pass.mScene.mFogStart = 2000.f;
                    pass.mScene.mFogEnd = 10192.f;
                },
                &result.mLight, &cluster)
                                 .mPixels;
            result.mSize = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
            value.mDevice->commands().destroyView(cubes.mArray, nullptr);
            Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
            return result;
        };
        const FogLights open = render(true, false, 2);
        const FogLights shaded = render(true, true, 2);
        ASSERT_FALSE(shaded.mLight.empty());
        expectCubeShadow(open, shaded);
        EXPECT_EQ(render(true, false, 2).mLight, open.mLight);
        const FogLights clear = render(true, true, 6);
        const FogLights disabled = render(true, false, 6);
        EXPECT_EQ(clear.mPixels, disabled.mPixels);
        // Alpha stores the scattering location.
        float maximum = 0.f;
        for (std::uint32_t z = 0; z < clear.mSize[2]; ++z)
            for (std::uint32_t y = 0; y < clear.mSize[1]; ++y)
                for (std::uint32_t x = 0; x < clear.mSize[0]; ++x)
                {
                    const auto difference = fogCell(clear.mLight, clear.mSize, x, y, z)
                        - fogCell(disabled.mLight, disabled.mSize, x, y, z);
                    for (int channel = 0; channel < 3; ++channel)
                        maximum = std::max(maximum, std::abs(difference[channel]));
                }
        EXPECT_FLOAT_EQ(maximum, 0.f);
        EXPECT_EQ(render(false, false, 2).mLight, shaded.mLight);
        EXPECT_EQ(render(false, true, 2).mLight, shaded.mLight);
    }

    /// Lit fog defines that read the world cubes.
    Shader::ShaderManager::DefineMap cubeHazeDefines()
    {
        auto defines = shadowDefines(1);
        defines["aerialPerspective"] = "1";
        defines["volumetricFog"] = "1";
        defines["fogLights"] = "1";
        return defines;
    }

    /// One fog frame lit through the cubes.
    FogLights renderCubeHaze(Device& value, Scene& scene, HazeFixture& fixture, VkImageView cubes, bool wanted)
    {
        auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
        cluster.mMasks = fogMasks();
        cluster.mMaskFrame = fixture.mFrame + 1;
        scene.mScene->setWorldShadows({ cubes, wanted });
        FogLights result;
        result.mPixels = renderHazeFrame(
            value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, &result.mVolume,
            [](Clockwork::DrawPass& pass) {
                pass.mScene.mFogStart = 2000.f;
                pass.mScene.mFogEnd = 10192.f;
            },
            &result.mLight, &cluster)
                             .mPixels;
        result.mSize = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, flipped_cubes_bind_placeholders)
    {
        Device& value = shared();

        Scene scene(value, cubeHazeDefines());
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        scene.mScene->setFogLighting(1.f, true);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        FogCubes cubes = makeFogCubes(value, 2);
        const FogLights shaded = renderCubeHaze(value, scene, fixture, cubes.mArray, true);
        // The setting off while the pipelines still read cubes.
        const FogLights flipped = renderCubeHaze(value, scene, fixture, cubes.mArray, false);
        ASSERT_FALSE(flipped.mLight.empty());
        expectCubeShadow(flipped, shaded);
        value.mDevice->commands().destroyView(cubes.mArray, nullptr);
        Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
    }

    TEST_F(MWRenderGpuSceneVk, gameplay_keeps_lagging_compute)
    {
        Device& value = shared();

        Scene scene(value, cubeHazeDefines());
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        scene.mScene->setFogLighting(1.f, true);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        FogCubes cubes = makeFogCubes(value, 2);
        const GpuSceneVkFixture::Device& vk = GpuSceneVkFixture::device(*scene.mScene);
        const FogLights before = renderCubeHaze(value, scene, fixture, cubes.mArray, true);
        ASSERT_TRUE(vk.mRunnable[GpuSceneVkFixture::Device::StageFogFillLights]);
        const std::uint64_t built = vk.mFogFillGeneration;
        // A settings flip moves the defines past the fill.
        auto moved = scene.mShaders.getGlobalDefines();
        moved["flipProbe"] = "1";
        scene.mShaders.setGlobalDefines(moved);
        ASSERT_NE(scene.mShaders.getDefineGeneration(), built);
        const std::size_t compiles = vk.mCompiles;
        FogLights during;
        {
            const Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            during = renderCubeHaze(value, scene, fixture, cubes.mArray, true);
        }
        EXPECT_EQ(vk.mCompiles, compiles);
        EXPECT_EQ(vk.mFogFillGeneration, built);
        EXPECT_EQ(during.mLight, before.mLight);
        // Preparation frames take the new defines.
        renderCubeHaze(value, scene, fixture, cubes.mArray, true);
        EXPECT_EQ(vk.mFogFillGeneration, scene.mShaders.getDefineGeneration());
        value.mDevice->commands().destroyView(cubes.mArray, nullptr);
        Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_fog_from_a_fine_cube)
    {
        Device& value = shared();

        const auto render = [&](bool fine) {
            // Coarse faces all caster: a coarse read darkens all.
            FogCubes coarse = makeFogCubes(value, fine ? sEveryFace : 6);
            FogCubes finer = makeFogCubes(value, 2, static_cast<std::uint32_t>(SceneUtil::sWorldFineSize));
            GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 400.f) }, 8192.f);
            cluster.mMasks = fogMasks(fine);
            cluster.mMaskFrame = 1;
            FogLights result
                = renderFogLights(value, cluster, coarse.mArray, 2000.f, 10192.f, 1.f, {}, 1.f, {}, finer.mArray);
            for (FogCubes* cubes : { &coarse, &finer })
            {
                value.mDevice->commands().destroyView(cubes->mArray, nullptr);
                Vulkan::destroyTarget(*value.mDevice, cubes->mImage);
            }
            return result;
        };
        const FogLights open = render(false);
        const FogLights shaded = render(true);
        ASSERT_FALSE(shaded.mLight.empty());
        expectCubeShadow(open, shaded);
    }

    /// Face 2's casters in two-texel stripes, other faces clear.
    FogCubes makeStripedCubes(Device& value, bool nonfinite = false)
    {
        FogCubes result = makeFogCubes(value, 6);
        constexpr std::uint32_t width = 256;
        std::vector<float> depths(std::size_t{ width } * width);
        for (std::size_t index = 0; index < depths.size(); ++index)
            depths[index] = nonfinite && index % 16 == 0 && (index / width) % 16 == 0
                ? std::numeric_limits<float>::quiet_NaN()
                : ((index % width + 1) % 4 < 2 ? 0.f : 1.f);
        const VkDeviceSize bytes = depths.size() * sizeof(float);
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        Vulkan::check(vmaCreateBuffer(value.mDevice->allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped),
            "vmaCreateBuffer");
        std::memcpy(mapped.pMappedData, depths.data(), bytes);
        Vulkan::check(vmaFlushAllocation(value.mDevice->allocator(), memory, 0, bytes), "vmaFlushAllocation");

        value.mRing->begin(0);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, result.mImage.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 2, 1 };
        region.imageExtent = { width, width, 1 };
        VkCopyBufferToImageInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
        copy.srcBuffer = buffer;
        copy.dstImage = result.mImage.mImage;
        copy.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyBufferToImage(commands, &copy);
        imageBarrier(commands, result.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        vmaDestroyBuffer(value.mDevice->allocator(), buffer, memory);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, preserves_bounded_fog_shadows)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mStorageExtended)
            GTEST_SKIP() << "Storage image format unavailable";
        Scene scene(value, cubeHazeDefines());
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        scene.mScene->setFogLighting(1.f, true);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        FogCubes cubes = makeFogCubes(value, 6);
        FogCubes striped = makeStripedCubes(value);
        FogCubes nonfinite = makeStripedCubes(value, true);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        std::array<Clockwork::WorldFaceWrite, 6> writes{};
        const auto change = [&](bool copy, bool invalid = false) {
            const FogCubes& donor = invalid ? nonfinite : striped;
            value.mRing->begin(0);
            const VkCommandBuffer commands = value.mRing->commands();
            imageBarrier(commands, cubes.mImage.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
            if (copy)
            {
                imageBarrier(commands, donor.mImage.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
                VkImageCopy region{};
                region.srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 2, 1 };
                region.dstSubresource = region.srcSubresource;
                region.extent = { 256, 256, 1 };
                vkCmdCopyImage(commands, donor.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cubes.mImage.mImage,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                imageBarrier(commands, donor.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
            }
            else
            {
                const VkClearDepthStencilValue clear{ 0.f, 0 };
                const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 2, 1 };
                vkCmdClearDepthStencilImage(
                    commands, cubes.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
            }
            imageBarrier(commands, cubes.mImage.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            writes[2].mFrame = fixture.mFrame + 1;
            writes[2].mWritten = true;
        };
        const auto render = [&](bool enabled, bool skip = false, bool marked = false) {
            scene.mScene->setWorldShadows({ cubes.mArray, true });
            value.mRing->begin(0);
            scene.mScene->prepareWorldBounds(cubes.mImage);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            auto cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 1200.f) }, 8192.f);
            cluster.mMasks = fogMasks();
            constexpr std::size_t record
                = 1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords;
            const float weight = 0.35f;
            std::memcpy(&cluster.mMasks[record + 7], &weight, sizeof(weight));
            cluster.mMaskFrame = fixture.mFrame + 1;
            FogLights result;
            result.mPixels = renderHazeFrame(
                value, scene, fixture, { 0.f, 0.f, 0.f, -1.f }, 0.f, &result.mVolume,
                [](Clockwork::DrawPass& pass) {
                    pass.mScene.mFogStart = 2000.f;
                    pass.mScene.mFogEnd = 10192.f;
                },
                &result.mLight, &cluster, nullptr, {}, false,
                [&] {
                    const bool runnable = device.mRunnable[GpuSceneVkFixture::Device::StageWorldBounds];
                    if (skip)
                        device.mRunnable[GpuSceneVkFixture::Device::StageWorldBounds] = false;
                    scene.mScene->buildWorldBounds(writes);
                    device.mRunnable[GpuSceneVkFixture::Device::StageWorldBounds] = runnable;
                    EXPECT_EQ(device.mWorldBoundsFrame, skip ? 0u : fixture.mFrame);
                    EXPECT_EQ(device.mWorldBoundsReady, !skip);
                    if (marked)
                    {
                        const VkCommandBuffer commands = value.mRing->commands();
                        const VkImage image = device.mWorldBounds.mImage;
                        imageBarrier(commands, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, 2);
                        const VkClearColorValue clear{};
                        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 2, 1 };
                        vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
                        imageBarrier(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, 2);
                        device.mWorldBoundsFresh = true;
                    }
                    if (!enabled)
                        device.mWorldBoundsFrame = 0;
                }).mPixels;
            result.mSize = device.mFogSize;
            return result;
        };
        const auto compare = [&](const FogLights& bounded, const FogLights& reference) {
            EXPECT_EQ(bounded.mPixels, reference.mPixels);
            EXPECT_EQ(bounded.mVolume, reference.mVolume);
            EXPECT_EQ(bounded.mLight, reference.mLight);
        };
        const auto ranges = [&](float low, float high) {
            const auto& bounds = device.mWorldBounds;
            const auto data
                = readLevel(value, 0, bounds, 0, bounds.mWidth * bounds.mHeight * 8, VK_IMAGE_ASPECT_COLOR_BIT, 2);
            for (std::size_t offset = 0; offset < data.size(); offset += sizeof(float) * 2)
            {
                std::array<float, 2> pair;
                std::memcpy(pair.data(), data.data() + offset, sizeof(pair));
                EXPECT_EQ(pair[0], low);
                EXPECT_EQ(pair[1], high);
            }
        };
        const FogLights open = render(true);
        compare(open, render(false));
        ranges(1.f, 1.f);
        EXPECT_NE(render(true, false, true).mLight, open.mLight);
        compare(open, render(true));
        change(false);
        const FogLights shaded = render(true);
        compare(shaded, render(false));
        EXPECT_NE(shaded.mLight, open.mLight);
        ranges(0.f, 0.f);
        change(true);
        const FogLights mixed = render(true);
        compare(mixed, render(false));
        ranges(0.f, 1.f);
        change(true, true);
        compare(render(true), render(false));
        ranges(-std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity());
        change(false);
        const FogLights skipped = render(true, true);
        EXPECT_TRUE(device.mWorldBoundsFresh);
        writes = {};
        compare(skipped, render(true));
        ranges(0.f, 0.f);
        FogCubes resized = makeFogCubes(value, sEveryFace, 64);
        const unsigned int frame = ++fixture.mFrame;
        cullFrame(*fixture.mRoot, *fixture.mView, frame - 1);
        cullFrame(*fixture.mRoot, *fixture.mView, frame);
        scene.mScene->sealFrame(frame);
        value.mRing->begin(0);
        scene.mScene->setWorldShadows({ resized.mArray, true });
        scene.mScene->prepareWorldBounds(resized.mImage);
        scene.mScene->recordFrame(frame, 0);
        scene.mScene->buildWorldBounds(writes);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_EQ(device.mWorldBounds.mWidth, 4u);
        ranges(0.f, 0.f);
        for (FogCubes* image : { &cubes, &striped, &nonfinite, &resized })
        {
            vkDestroyImageView(value.mDevice->handle(), image->mArray, nullptr);
            Vulkan::destroyTarget(*value.mDevice, image->mImage);
        }
    }

    TEST_F(MWRenderGpuSceneVk, averages_fog_cube_shadows)
    {
        Device& value = shared();

        const auto render = [&](bool striped) {
            FogCubes cubes = striped ? makeStripedCubes(value) : makeFogCubes(value, 6);
            // The light's core puts every tested cell in the spread.
            GpuSceneVkFixture::Cluster cluster = fogCluster({ osg::Vec4f(0.f, 0.f, 1000.f, 1200.f) }, 8192.f);
            cluster.mMasks = fogMasks();
            cluster.mMaskFrame = 1;
            FogLights result = renderFogLights(value, cluster, cubes.mArray, 2000.f, 10192.f);
            vkDestroyImageView(value.mDevice->handle(), cubes.mArray, nullptr);
            Vulkan::destroyTarget(*value.mDevice, cubes.mImage);
            return result;
        };
        const FogLights open = render(false);
        const FogLights striped = render(true);
        ASSERT_FALSE(striped.mLight.empty());
        int behind = 0;
        for (std::uint32_t slice = 1; slice < striped.mSize[2]; ++slice)
        {
            const float middle = fogBound(static_cast<float>(slice) + 0.5f, striped.mSize[2]);
            if (middle < 1050.f || middle > 1350.f)
                continue;
            const std::uint32_t column = striped.mSize[0] / 2;
            const std::uint32_t row = striped.mSize[1] / 2;
            const float lit = addedCell(open, column, row, slice, 2000.f).x();
            const float cast = addedCell(striped, column, row, slice, 2000.f).x();
            // Stripes finer than a cell leave it half lit.
            EXPECT_GT(cast, 0.2f * lit) << slice;
            EXPECT_LT(cast, 0.8f * lit) << slice;
            ++behind;
        }
        EXPECT_GE(behind, 2);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_compute_without_drawing)
    {
        Device& value = shared();

        Scene scene(value, { { "volumetricFog", "1" }, { "fogLights", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 1.f);
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_FALSE(device.mRunnable[GpuSceneVkFixture::Device::StageFogFillLights]);
        ASSERT_EQ(device.mReasonPipeline, VK_NULL_HANDLE);
        const Vulkan::ImageHandle bounce = device.mBounce;
        const Vulkan::ImageHandle worldSoft = device.mWorldSoft;

        scene.mScene->prepareCompute(VK_SAMPLE_COUNT_1_BIT);
        EXPECT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageFogFillLights]);
        EXPECT_NE(device.mReasonPipeline, VK_NULL_HANDLE);
        EXPECT_EQ(device.mBounce.mImage, bounce.mImage);
        EXPECT_EQ(device.mBounce.mWidth, bounce.mWidth);
        EXPECT_EQ(device.mBounce.mHeight, bounce.mHeight);
        EXPECT_EQ(device.mWorldSoft.mImage, worldSoft.mImage);
        EXPECT_EQ(device.mWorldSoft.mWidth, worldSoft.mWidth);
        EXPECT_EQ(device.mWorldSoft.mHeight, worldSoft.mHeight);
        const std::size_t compiles = device.mCompiles;
        scene.mScene->prepareCompute(VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(device.mCompiles, compiles);
    }

    TEST_F(MWRenderGpuSceneVk, builds_unlit_fog_stages)
    {
        Device& value = shared();

        // The glow on, clustered lighting off.
        Scene scene(value, { { "volumetricFog", "1" }, { "fogLights", "1" }, { "lightingMethodClustered", "0" } });
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        EXPECT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageFogFill]);
        EXPECT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageFogIntegrate]);
    }

    TEST_F(MWRenderGpuSceneVk, builds_no_fog_without_a_view)
    {
        Device& value = shared();

        for (const bool lights : { false, true })
        {
            Scene scene(
                value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogLights", lights ? "1" : "0" } });
            scene.mScene->setVolumetricFog(true, "low", lights ? 1.f : 0.f);
            value.mRing->begin(0);
            scene.mScene->recordFrame(1, 0);
            EXPECT_FALSE(scene.mScene->buildFog());
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
            EXPECT_FALSE(device.mFogReady);
            EXPECT_FALSE(device.mFogTallied[0].has_value());
        }
    }

    TEST_F(MWRenderGpuSceneVk, sizes_the_fog_volume_with_the_setting)
    {
        Device& value = shared();

        // The images exist before a frame binds set 3.
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" } });
        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        scene.mScene->setVolumetricFog(false, "low", 0.f);
        EXPECT_EQ(device.mFogVolume.mImage, VK_NULL_HANDLE);
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        ASSERT_NE(device.mFogVolume.mImage, VK_NULL_HANDLE);
        EXPECT_EQ(device.mFogVolume.mWidth, 128u);
        EXPECT_EQ(device.mFogVolume.mDepth, 48u);
        scene.mScene->setVolumetricFog(true, "high", 0.f);
        EXPECT_EQ(device.mFogVolume.mWidth, 192u);
        EXPECT_EQ(device.mFogVolume.mHeight, 108u);
        EXPECT_EQ(device.mFogVolume.mDepth, 96u);
        EXPECT_EQ(device.mFogLight.mImage, VK_NULL_HANDLE);
        // Local lights get a volume of the same size.
        scene.mScene->setVolumetricFog(true, "high", 1.f);
        ASSERT_NE(device.mFogLight.mImage, VK_NULL_HANDLE);
        EXPECT_EQ(device.mFogLight.mWidth, 192u);
        EXPECT_EQ(device.mFogLight.mDepth, 96u);
        scene.mScene->setVolumetricFog(true, "high", 0.f);
        EXPECT_EQ(device.mFogLight.mImage, VK_NULL_HANDLE);
    }
    /// Weather fog to 6,000 units in thin air.
    void thickFog(Clockwork::DrawPass& pass, float start = 0.f)
    {
        pass.mScene.mFogStart = start;
        pass.mScene.mFogEnd = 6000.f;
        pass.mScene.mVisibility = 1e9f;
    }

    /// A sky fully covered by one cloud layer.
    Clockwork::WeatherLightState coveredWeather()
    {
        std::vector<unsigned char> pixels(std::size_t{ 16 } * 16 * 4, 255);
        Clockwork::WeatherSky sky;
        sky.mLayers[0].mImage = makePixels(16, 16, GL_RGBA, pixels);
        sky.mLayers[0].mOpacity = 1.f;
        sky.mDay = 1.f;
        sky.mExterior = true;
        Clockwork::WeatherLight light;
        light.advance({ 1.f }, sky, 0.f);
        Clockwork::WeatherLightState weather;
        light.write(weather);
        return weather;
    }

    /// The fill's cells under one structure, a low volume.
    /// @param cover Cloud cover shading the sun, if any.
    std::vector<std::byte> shapedCells(Device& value, const Clockwork::GloomAmounts& amounts,
        const std::function<void(Clockwork::DrawPass&)>& adjust, const Clockwork::WeatherLightState* cover = nullptr,
        float altitude = 0.f, float pitch = 0.f)
    {
        Shader::ShaderManager::DefineMap defines = { { "aerialPerspective", "1" }, { "volumetricFog", "1" } };
        if (cover != nullptr)
            defines["cloudShadows"] = "1";
        Scene scene(value, defines);
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        if (cover != nullptr)
            scene.mScene->setCloudCover(cover->mTexels);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        fixture.mView->setViewMatrix(osg::Matrixd::translate(0., 0., -altitude) * hazeEye()
            * osg::Matrixd::rotate(pitch, osg::Vec3d(1., 0., 0.)));
        Clockwork::FogGloom gloom;
        gloom.advance(amounts, {}, 0.f);
        std::vector<std::byte> volume;
        std::vector<std::byte> cells;
        renderHazeFrame(
            value, scene, fixture, { 0.f, 0.f, 0.f, 1.f }, 0.f, &volume,
            [&](Clockwork::DrawPass& pass) {
                adjust(pass);
                gloom.write(pass.mScene);
                if (cover != nullptr)
                    pass.mScene.mWeather = *cover;
            },
            nullptr, nullptr, &cells);
        return cells;
    }

    /// Low volume slice bounds, reaching 6,000 units.
    std::pair<float, float> thickSlice(std::uint32_t slice)
    {
        const auto at = [](float index) { return 64.f * std::pow(6000.f / 64.f, index / 48.f); };
        return { slice == 0 ? 0.f : at(static_cast<float>(slice)), at(static_cast<float>(slice + 1)) };
    }

    TEST_F(MWRenderGpuSceneVk, keeps_world_fog_density)
    {
        Device& value = shared();

        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        for (const int mode : { 0, 1, 2 })
            for (const float moved : { 0.f, 2000.f })
                for (const std::uint32_t column : { 64u, 120u })
                {
                    SCOPED_TRACE(mode);
                    SCOPED_TRACE(moved);
                    SCOPED_TRACE(column);
                    Scene scene(value,
                        { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "radialFog", "0" },
                            { "exponentialFog", mode == 2 ? "1" : "0" } });
                    scene.mScene->setVolumetricFog(true, "low", 0.f);
                    HazeFixture fixture = makeHazeFixture(scene, true);
                    lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
                    const double tangent = std::tan(osg::DegreesToRadians(30.0));
                    const osg::Vec3d ray((2.0 * (column + 0.5) / size[0] - 1.0) * tangent, tangent / size[1], -1.0);
                    const float stretch = static_cast<float>(ray.length());
                    // Each selected ray crosses the same horizontal world segment.
                    fixture.mView->setViewMatrix(osg::Matrixd::inverse(
                        osg::Matrixd::rotate(ray, osg::Vec3d(0., 1., 0.)) * osg::Matrixd::translate(0., moved, 1024.)));
                    Clockwork::FogGloom gloom;
                    gloom.advance({ 1.f, 0.f, 0.f, 0.f }, {}, 0.f);
                    std::vector<std::byte> volume;
                    std::vector<std::byte> cells;
                    renderHazeFrame(
                        value, scene, fixture, { 0.f, 0.f, 0.f, mode == 1 ? -1.f : 0.f }, 0.f, &volume,
                        [&](Clockwork::DrawPass& pass) {
                            thickFog(pass, 1000.f);
                            gloom.write(pass.mScene);
                        },
                        nullptr, nullptr, &cells);
                    ASSERT_EQ(cells.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
                    const auto legacy = [mode](float depth) {
                        if (mode == 2)
                            return std::min(2.f * std::max(depth - 500.f, 0.f) / 5500.f, -std::log(0.005f));
                        return -std::log(std::clamp(1.f - (depth - 1000.f) / 5000.f, 0.005f, 1.f));
                    };
                    float segment = 0.f;
                    for (std::uint32_t slice = 0; slice < size[2]; ++slice)
                    {
                        const auto [front, back] = thickSlice(slice);
                        const float depth = fogCell(cells, size, column, 35, slice).w();
                        if (mode != 0)
                        {
                            const float expected = (legacy(back) - legacy(front)) * (mode == 2 ? std::exp(-1.f) : 1.f);
                            EXPECT_NEAR(depth, expected, 0.002f) << slice;
                        }
                        const float from = front * stretch + moved;
                        const float to = back * stretch + moved;
                        const float overlap = std::max(std::min(to, 4500.f) - std::max(from, 3000.f), 0.f);
                        segment += depth * overlap / (to - from);
                    }
                    if (mode == 0)
                    {
                        const float expected = 1500.f / 5000.f * std::exp(-1.f);
                        EXPECT_NEAR(segment, expected, 0.002f);
                        EXPECT_GT(fogCell(cells, size, column, 35, 0).w(), 0.f);
                    }
                }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_near_fog_contrast)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        HazeFixture fixture = makeHazeFixture(scene, false);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        // The weather's linear midpoint retains about half the contrast.
        fixture.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., -3276.8, 0.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 0., 1.)));
        const auto render = [&](float end) {
            std::vector<std::byte> volume;
            return renderHazeFrame(
                value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, &volume, [&](Clockwork::DrawPass& pass) {
                    pass.mScene.mFogStart = 819.2f;
                    pass.mScene.mFogEnd = end;
                    pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
                });
        };
        const float clear = hazePixel(render(1e12f), 0.8f, 0.5f).y();
        const float fogged = hazePixel(render(5734.4f), 0.8f, 0.5f).y();
        ASSERT_GT(clear, 0.95f);
        EXPECT_GT(fogged / clear, 0.30f);
        EXPECT_LT(fogged / clear, 0.65f);
    }

    TEST_F(MWRenderGpuSceneVk, fogs_arms_like_walls)
    {
        Device& value = shared();

        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "exponentialFog", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        // The receiver program, under exponential fog.
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["exponentialFog"] = "1";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        // A world wall left, an arm right.
        osg::ref_ptr<osg::Group> wall = makeQuadNode(*program, osg::Vec3f(-100.f, 0.f, -100.f),
            osg::Vec3f(100.f, 0.f, 0.f), osg::Vec3f(0.f, 0.f, 200.f), nullptr, Mask_Static);
        osg::ref_ptr<osg::Group> arm = makeQuadNode(*program, osg::Vec3f(0.f, 0.f, -100.f), osg::Vec3f(100.f, 0.f, 0.f),
            osg::Vec3f(0.f, 0.f, 200.f), nullptr, Mask_Static);
        arm->getChild(0)->getOrCreateStateSet()->setRenderBinDetails(
            RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        osg::Group* const root = scene.mScene->getNode();
        for (osg::Group* node : { wall.get(), arm.get() })
        {
            root->addChild(node);
            scene.mScene->capture(*node, GpuProducer::Animation, Mask_Static);
        }
        HazeFixture fixture;
        fixture.mRoot = new osg::Group;
        fixture.mRoot->addChild(root);
        fixture.mView = makeCullView(*fixture.mRoot);
        fixture.mView->setViewport(0, 0, sHazeWidth, sHazeWidth);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        fixture.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., -50., 0.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 0., 1.)));
        fixture.mView->setCullMask(Mask_Scene | Mask_Static);
        fixture.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        std::vector<std::byte> volume;
        const ShadowRender frame = renderHazeFrame(
            value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, &volume,
            [](Clockwork::DrawPass& pass) {
                // Blizzard's fog starts far behind the eye.
                pass.mScene.mFogStart = -64483.2f;
                pass.mScene.mFogEnd = 35824.f;
                pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
            },
            nullptr, nullptr, nullptr, {}, true);
        EXPECT_TRUE(scene.mScene->drawsFirstPerson());
        const osg::Vec3f walls = hazePixel(frame, 0.25f, 0.5f);
        const osg::Vec3f arms = hazePixel(frame, 0.75f, 0.5f);
        EXPECT_GT(walls.y(), 0.9f);
        EXPECT_NEAR(arms.y(), walls.y(), 0.02f);
    }

    TEST_F(MWRenderGpuSceneVk, thickens_distant_fog)
    {
        Device& value = shared();

        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        const double tangent = std::tan(osg::DegreesToRadians(30.0));
        const osg::Vec3d ray(tangent / size[0], tangent / size[1], -1.0);
        for (const auto& [altitude, pitch] : { std::pair{ 0.f, -0.785398f }, std::pair{ 0.f, 0.f },
                 std::pair{ 0.f, 0.785398f }, std::pair{ 4096.f, 0.785398f } })
        {
            SCOPED_TRACE(altitude);
            SCOPED_TRACE(pitch);
            const auto adjust = [](Clockwork::DrawPass& pass) {
                pass.mScene.mFogStart = 0.f;
                pass.mScene.mFogEnd = 50000.f;
                pass.mScene.mAerial.w() = 0.f;
            };
            const std::vector<std::byte> cells
                = shapedCells(value, { 1.f, 0.f, 0.f, 0.f }, adjust, nullptr, altitude, pitch);
            ASSERT_EQ(cells.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
            const osg::Matrixd inverse
                = osg::Matrixd::inverse(hazeEye() * osg::Matrixd::rotate(pitch, osg::Vec3d(1., 0., 0.)));
            const osg::Vec3d direction = osg::Matrixd::transform3x3(ray, inverse) / ray.length();
            double front = 0.;
            for (std::uint32_t slice = 0; slice < size[2]; ++slice)
            {
                const double back = 64. * std::pow(8192. / 64., (slice + 1.) / size[2]) * ray.length();
                const double step = (back - front) / 256.;
                double expected = 0.;
                // Integrate local density independently at uniformly spaced midpoints.
                for (unsigned int sample = 0; sample < 256; ++sample)
                {
                    const double distance = front + (sample + 0.5) * step;
                    const double height = std::min(std::exp(-(altitude + distance * direction.z()) / 1024.), 4.);
                    const double ramp = std::clamp((distance - 4000.) / 12000., 0., 1.);
                    const double density = height * (1. + 2. * ramp * ramp * (3. - 2. * ramp));
                    expected += density * step / 50000.;
                }
                const float actual = fogCell(cells, size, 64, 35, slice).w();
                EXPECT_GE(actual, 0.f) << slice;
                EXPECT_NEAR(actual, expected, 2e-5 + expected * 0.005) << slice;
                front = back;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, continues_world_fog)
    {
        Device& value = shared();

        for (const double distance : { 5900., 6100., 12000., 18000. })
        {
            SCOPED_TRACE(distance);
            const auto render = [&](bool volume) {
                Scene scene(value,
                    { { "aerialPerspective", "1" }, { "volumetricFog", volume ? "1" : "0" }, { "fogGloom", "1" } });
                scene.mScene->setVolumetricFog(volume, "high", 0.f);
                HazeFixture fixture = makeHazeFixture(scene, true);
                lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
                fixture.mView->setViewMatrix(osg::Matrixd::lookAt(
                    osg::Vec3d(0., -distance, 2048.), osg::Vec3d(0., 0., 2048.), osg::Vec3d(0., 0., 1.)));
                Clockwork::FogGloom gloom;
                gloom.advance({ 1.f, 0.f, 0.f, 0.f }, {}, 0.f);
                std::vector<std::byte> cells;
                return renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, volume ? &cells : nullptr,
                    [&](Clockwork::DrawPass& pass) {
                        thickFog(pass, 1000.f);
                        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
                        gloom.write(pass.mScene);
                    });
            };
            const ShadowRender analytic = render(false);
            const ShadowRender volume = render(true);
            EXPECT_GT(hazePixel(volume, 32.5f / 64.f, 22.5f / 64.f).y(), 0.05f);
            EXPECT_LE(largestDifference(analytic.mPixels, volume.mPixels), 3);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_fog_when_turning)
    {
        Device& value = shared();

        const osg::Vec3d eye(0., -10000., 4000.);
        const osg::Vec3d point(0., 0., 4000.);
        const double distance = (point - eye).length();
        double depth = 0.;
        // Integrate local density independently along the fixed world ray.
        for (unsigned int sample = 0; sample < 1024; ++sample)
        {
            const double along = distance * (sample + 0.5) / 1024.;
            const double ramp = std::clamp((along - 4000.) / 12000., 0., 1.);
            depth += std::exp(-point.z() / 4096.) * (1. + 2. * ramp * ramp * (3. - 2. * ramp)) * distance
                / (1024. * 12000.);
        }
        const double expected = std::exp(-depth);
        std::array<std::array<float, 2>, 2> transmitted{};
        for (const bool volume : { false, true })
            for (const std::size_t heading : { 0u, 1u })
            {
                SCOPED_TRACE(volume);
                SCOPED_TRACE(heading);
                const float column = heading == 0 ? 32.5f : 61.5f;
                const double across = 2. * column / sHazeWidth - 1.;
                const double yaw = std::atan(across);
                const osg::Matrixd view = osg::Matrixd::lookAt(
                    eye, eye + osg::Vec3d(-std::sin(yaw), std::cos(yaw), 0.), osg::Vec3d(0., 0., 1.));
                osg::Matrixd projection = osg::Matrixd::perspective(90., 1., 1., 2. * sHazeReach);
                // Both pixel centres lie on the horizontal world ray.
                projection(2, 1) = 1. / sHazeWidth;
                const osg::Vec3d projected = point * view * projection;
                ASSERT_NEAR((projected.x() + 1.) * 0.5 * sHazeWidth, column, 1e-6);
                ASSERT_NEAR((1. - projected.y()) * 0.5 * sHazeWidth, 32.5, 1e-6);
                osg::Vec3d ray = osg::Matrixd::transform3x3(osg::Vec3d(across, 0., -1.), osg::Matrixd::inverse(view));
                ray.normalize();
                ASSERT_NEAR((ray - (point - eye) / distance).length(), 0., 1e-10);
                const double viewDepth = -(point * view).z();
                if (heading == 0)
                    ASSERT_GT(viewDepth, 8192.);
                else
                    ASSERT_LT(viewDepth, 8192.);

                Scene scene(value,
                    { { "aerialPerspective", "1" }, { "volumetricFog", volume ? "1" : "0" }, { "fogGloom", "1" },
                        { "radialFog", "0" } });
                scene.mScene->setVolumetricFog(volume, "high", 0.f);
                HazeFixture fixture = makeHazeFixture(scene, true);
                fixture.mView->setViewMatrix(view);
                fixture.mView->setProjectionMatrix(projection);
                Clockwork::FogGloom gloom;
                gloom.advance({ 0.25f, 0.f, 0.f, 0.f }, {}, 0.f);
                std::vector<std::byte> cells;
                const ShadowRender frame = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f,
                    volume ? &cells : nullptr, [&](Clockwork::DrawPass& pass) {
                        pass.mScene.mFogStart = 0.f;
                        pass.mScene.mFogEnd = 12000.f;
                        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
                        gloom.write(pass.mScene);
                    });
                const float actual = hazePixel(frame, column / sHazeWidth, 32.5f / sHazeWidth).y();
                ASSERT_GT(actual, 0.05f);
                EXPECT_NEAR(actual, expected, 3. / 255.);
                transmitted[volume][heading] = actual;
            }
        for (const std::size_t index : { 0u, 1u })
        {
            EXPECT_NEAR(transmitted[index][0], transmitted[index][1], 3. / 255.);
            EXPECT_NEAR(transmitted[0][index], transmitted[1][index], 3. / 255.);
        }
    }

    TEST_F(MWRenderGpuSceneVk, dims_the_fog_sun_under_the_clouds)
    {
        Device& value = shared();

        // Sunlight alone, under a sky fully covered.
        const Clockwork::WeatherLightState weather = coveredWeather();
        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        std::array<std::vector<std::byte>, 2> cells;
        for (std::size_t covered = 0; covered < cells.size(); ++covered)
        {
            Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "cloudShadows", "1" } });
            scene.mScene->setVolumetricFog(true, "low", 0.f);
            scene.mScene->setCloudCover(weather.mTexels);
            HazeFixture fixture = makeHazeFixture(scene, true);
            lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
            std::vector<std::byte> volume;
            renderHazeFrame(
                value, scene, fixture, { 0.f, 0.f, 0.f, 1.f }, 0.f, &volume,
                [&](Clockwork::DrawPass& pass) {
                    thickFog(pass);
                    pass.mScene.mSunAmbient = { 0.f, 0.f, 0.f, 1.f };
                    pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
                    if (covered == 1)
                        pass.mScene.mWeather = weather;
                },
                nullptr, nullptr, &cells[covered]);
        }
        ASSERT_EQ(cells[0].size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
        ASSERT_EQ(cells[1].size(), cells[0].size());
        // At 1 full cover leaves 60 percent of sunlight.
        for (std::uint32_t slice = 4; slice < size[2]; slice += 8)
            for (std::uint32_t row = 4; row < size[1]; row += 16)
            {
                EXPECT_NEAR(fogCell(cells[0], size, size[0] / 2, row, slice).x(), 1.f, 2e-3f) << row << ' ' << slice;
                EXPECT_NEAR(fogCell(cells[1], size, size[0] / 2, row, slice).x(), 0.6f, 2e-3f) << row << ' ' << slice;
            }
    }

    TEST_F(MWRenderGpuSceneVk, thickens_the_fog_below_the_eye)
    {
        Device& value = shared();

        const std::vector<std::byte> flat = shapedCells(value, {}, [](Clockwork::DrawPass& pass) { thickFog(pass); });
        const std::vector<std::byte> shaped
            = shapedCells(value, { 1.f, 0.f, 0.f, 0.f }, [](Clockwork::DrawPass& pass) { thickFog(pass); });
        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        ASSERT_EQ(flat.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
        ASSERT_EQ(shaped.size(), flat.size());
        // At the water datum, density keeps its reference value.
        const float slope = 1.f / 1024.f / static_cast<float>(1.0 / std::tan(osg::DegreesToRadians(30.0)));
        for (const std::uint32_t row : { 12u, 35u, 36u, 60u })
        {
            const float rise = slope * (1.f - 2.f * (static_cast<float>(row) + 0.5f) / static_cast<float>(size[1]));
            for (std::uint32_t slice = 8; slice < size[2]; slice += 8)
            {
                const auto [front, back] = thickSlice(slice);
                const float span = (back - front) * rise;
                const float mean
                    = std::min(std::abs(span) < 1e-3f ? std::exp(-0.5f * (front + back) * rise)
                                                      : (std::exp(-front * rise) - std::exp(-back * rise)) / span,
                        4.f);
                const float before = fogCell(flat, size, size[0] / 2, row, slice).w();
                const float after = fogCell(shaped, size, size[0] / 2, row, slice).w();
                ASSERT_GT(before, 1e-3f) << row << ' ' << slice;
                EXPECT_NEAR(after / before, mean, 0.02f * mean) << row << ' ' << slice;
                if (row == 12u)
                {
                    EXPECT_LT(after, before * 0.95f) << slice;
                }
                if (row == 60u)
                {
                    EXPECT_GT(after, before * 1.05f) << slice;
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, anchors_fog_height)
    {
        Device& value = shared();

        const auto render = [&](float eye, float water, float pitch) {
            return shapedCells(
                value, { 1.f, 0.f, 0.f, 0.f },
                [water](Clockwork::DrawPass& pass) {
                    thickFog(pass);
                    pass.mScene.mWaterHeight = water;
                },
                nullptr, eye, pitch);
        };
        for (const float pitch : { 0.f, -0.25f, 0.25f })
        {
            SCOPED_TRACE(pitch);
            const auto base = render(0.f, 0.f, pitch);
            const auto raised = render(1024.f, 0.f, pitch);
            const auto shifted = render(1024.f, 1024.f, pitch);
            const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
            ASSERT_EQ(base.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
            ASSERT_EQ(raised.size(), base.size());
            ASSERT_EQ(shifted.size(), base.size());
            for (std::uint32_t slice = 8; slice < size[2]; slice += 8)
            {
                const float density = fogCell(base, size, 64, 35, slice).w();
                ASSERT_GT(density, 1e-3f);
                EXPECT_NEAR(fogCell(raised, size, 64, 35, slice).w() / density, std::exp(-1.f), 0.005f);
                EXPECT_EQ(fogCell(shifted, size, 64, 35, slice).w(), density);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, bounds_the_wisps_and_leaves_the_fog_without_them)
    {
        Device& value = shared();

        const auto fogged = [](Clockwork::DrawPass& pass) { thickFog(pass); };
        const std::vector<std::byte> flat = shapedCells(value, {}, fogged);
        // Drift and bands without an amplitude change nothing.
        const std::vector<std::byte> calm = shapedCells(value, { 0.f, 0.f, 0.f, 0.f }, fogged);
        EXPECT_EQ(calm, flat);
        const std::vector<std::byte> wisps = shapedCells(value, { 0.f, 2.f, 0.f, 0.f }, fogged);
        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        ASSERT_EQ(wisps.size(), flat.size());
        // At 2, density 0.4 to 1.6 times vanilla's.
        float lowest = 10.f;
        float highest = 0.f;
        for (std::uint32_t slice = 4; slice < size[2]; slice += 4)
            for (std::uint32_t row = 4; row < size[1]; row += 8)
                for (std::uint32_t column = 4; column < size[0]; column += 8)
                {
                    const float ratio
                        = fogCell(wisps, size, column, row, slice).w() / fogCell(flat, size, column, row, slice).w();
                    lowest = std::min(lowest, ratio);
                    highest = std::max(highest, ratio);
                }
        EXPECT_GE(lowest, 0.4f - 0.01f);
        EXPECT_LE(highest, 1.6f + 0.01f);
        EXPECT_LT(lowest, 0.9f);
        EXPECT_GT(highest, 1.1f);
    }

    TEST_F(MWRenderGpuSceneVk, lights_the_fog_in_step_with_the_ambient)
    {
        Device& value = shared();

        const std::array<std::uint32_t, 3> size{ 128, 72, 48 };
        // Clouds shade the sun, so the sky's light shows.
        const Clockwork::WeatherLightState cover = coveredWeather();
        std::array<float, 2> added{};
        const std::array<float, 2> ambients{ 1.f, 0.4f };
        for (std::size_t index = 0; index < ambients.size(); ++index)
        {
            const auto lit = [&](Clockwork::DrawPass& pass) {
                thickFog(pass, 1000.f);
                pass.mScene.mSunAmbient = { ambients[index], ambients[index], ambients[index], 1.f };
                pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
            };
            const std::vector<std::byte> dark = shapedCells(value, {}, lit, &cover);
            const std::vector<std::byte> glowing = shapedCells(value, { 0.f, 0.f, 0.25f, 0.f }, lit, &cover);
            ASSERT_EQ(glowing.size(), dark.size());
            for (std::uint32_t slice = 0; slice < size[2]; ++slice)
            {
                const osg::Vec4f before = fogCell(dark, size, size[0] / 2, size[1] / 2, slice);
                const osg::Vec4f after = fogCell(glowing, size, size[0] / 2, size[1] / 2, slice);
                EXPECT_FLOAT_EQ(after.w(), before.w()) << slice;
            }
            added[index] = fogCell(glowing, size, size[0] / 2, size[1] / 2, 40).x()
                - fogCell(dark, size, size[0] / 2, size[1] / 2, 40).x();

            const auto airOnly = [&](Clockwork::DrawPass& pass) {
                lit(pass);
                pass.mScene.mFogEnd = 1e12f;
                pass.mScene.mVisibility = 10000.f;
                pass.mScene.mAerial.w() = 1.f;
            };
            const auto air = shapedCells(value, {}, airOnly, &cover);
            const auto litAir = shapedCells(value, { 0.f, 0.f, 0.25f, 0.f }, airOnly, &cover);
            ASSERT_EQ(air.size(), dark.size());
            EXPECT_GT(fogCell(air, size, size[0] / 2, size[1] / 2, 40).w(), 0.f);
            EXPECT_EQ(litAir, air);
        }
        // Half the ambient's luminance per unit of the setting.
        EXPECT_NEAR(added[0], 0.125f, 0.01f);
        EXPECT_NEAR(added[1] / added[0], 0.4f, 0.01f);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_sky_lit_fog_at_the_fog_colour)
    {
        Device& value = shared();

        // Near-white fog to 8192; walls at 24000, open sky between.
        const osg::Vec3f fogColour(0.96f, 0.92f, 0.88f);
        Clockwork::FogGloom gloom;
        gloom.advance({ 0.f, 0.f, 1.f, 0.f }, {}, 0.f);
        const auto fogged = [&](Clockwork::DrawPass& pass) {
            pass.mScene.mFogColour = osg::Vec4f(fogColour, 1.f);
            pass.mScene.mFogStart = 0.f;
            pass.mScene.mFogEnd = 8192.f;
            gloom.write(pass.mScene);
        };
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogGloom", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        fixture.mRoot->addChild(skyFloor(scene));
        std::vector<std::byte> volume;
        std::vector<std::byte> cells;
        const ShadowRender frame = renderHazeFrame(
            value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, &volume, fogged, nullptr, nullptr, &cells);

        // No cell lights the fog past its colour.
        const std::array<std::uint32_t, 3>& size = GpuSceneVkFixture::device(*scene.mScene).mFogSize;
        ASSERT_EQ(cells.size(), std::size_t{ size[0] } * size[1] * size[2] * 8);
        float brightest = 0.f;
        for (std::uint32_t slice = 0; slice < size[2]; ++slice)
            for (std::uint32_t row = 0; row < size[1]; ++row)
                for (std::uint32_t column = 0; column < size[0]; ++column)
                {
                    const osg::Vec4f cell = fogCell(cells, size, column, row, slice);
                    brightest = std::max({ brightest, cell.x(), cell.y(), cell.z() });
                }
        EXPECT_LE(brightest, 1.f);

        const auto point
            = [](int pixel) { return (static_cast<float>(pixel) + 0.5f) / static_cast<float>(sHazeWidth); };
        // Fully fogged walls read the fog colour.
        const std::array<std::array<int, 2>, 2> walls{ { { 32, 22 }, { 32, 41 } } };
        for (const auto& [x, y] : walls)
        {
            const osg::Vec3f wall = hazePixel(frame, point(x), point(y));
            for (int channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(wall[channel], fogColour[channel], 1.5f / 255.f) << x << " " << y << " " << channel;
        }
        // The open sky takes no lift past it either.
        const osg::Vec3f open = hazePixel(frame, point(32), point(32));
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_LE(open[channel], fogColour[channel] + 1.5f / 255.f) << channel;
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_open_sky)
    {
        Device& value = shared();

        // Clouds shade fog to 8192; walls at 24000, sky between.
        const osg::Vec4f fogColour(0.8f, 0.7f, 0.6f, 1.f);
        const Clockwork::WeatherLightState cover = coveredWeather();
        const auto shaded = [&](Clockwork::DrawPass& pass) {
            pass.mScene.mFogColour = fogColour;
            pass.mScene.mFogStart = 0.f;
            pass.mScene.mFogEnd = 8192.f;
            pass.mScene.mSunAmbient = { 0.f, 0.f, 0.f, 1.f };
            pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
            pass.mScene.mWeather = cover;
        };
        Scene scene(value, { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "cloudShadows", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        scene.mScene->setCloudCover(cover.mTexels);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        fixture.mRoot->addChild(skyFloor(scene));
        std::vector<std::byte> volume;
        // The game clears to the fog colour.
        const ShadowRender frame = renderHazeFrame(
            value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 0.f, &volume, shaded, nullptr, nullptr, nullptr, fogColour);

        const auto point
            = [](int pixel) { return (static_cast<float>(pixel) + 0.5f) / static_cast<float>(sHazeWidth); };
        // Where the walls end the fog must not change.
        const osg::Vec3f open = hazePixel(frame, point(32), point(32));
        const std::array<std::array<int, 2>, 2> walls{ { { 32, 22 }, { 32, 41 } } };
        for (const auto& [x, y] : walls)
        {
            const osg::Vec3f wall = hazePixel(frame, point(x), point(y));
            EXPECT_LT(wall.x(), 0.8f * fogColour.x()) << x << " " << y;
            for (int channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(open[channel], wall[channel], 2.f / 255.f) << x << " " << y << " " << channel;
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_shafts_off_sky)
    {
        Device& value = shared();

        Scene scene(value,
            { { "aerialPerspective", "1" }, { "volumetricFog", "1" }, { "fogGloom", "1" },
                { "underwaterShafts", "1" } });
        scene.mScene->setVolumetricFog(true, "low", 0.f);
        HazeFixture fixture = makeHazeFixture(scene, true);
        lookThroughPerspective(*fixture.mView, 2.0 * sHazeReach);
        fixture.mRoot->addChild(skyFloor(scene));
        const auto underwater = [](Clockwork::DrawPass& pass) {
            pass.mScene.mUnderwaterFogEnd = 2000.f;
            pass.mScene.mWeather.mWater.y() = 1.f;
        };
        std::vector<std::byte> volume;
        const ShadowRender frame
            = renderHazeFrame(value, scene, fixture, { 0.f, 0.f, 0.f, 0.f }, 100.f, &volume, underwater);
        ASSERT_FALSE(volume.empty());
        // The sky floor scatters the underwater fog's colour.
        const osg::Vec3f floor = hazePixel(frame, 0.5f, 0.5f);
        EXPECT_FLOAT_EQ(floor.x(), 0.f);
        EXPECT_FLOAT_EQ(floor.y(), 0.f);
        EXPECT_GT(floor.z(), 0.01f);
    }

    TEST(MWRenderFogGloom, drifts_along_the_wind_and_wraps)
    {
        Clockwork::FogGloom gloom;
        Clockwork::GloomWeather weather;
        weather.mWindSpeed = 0.5f;
        weather.mWind = { 2.f, 0.f, 0.f };
        gloom.advance({ 0.f, 1.f, 0.f, 0.f }, weather, 1.f);
        Clockwork::SceneState state;
        gloom.write(state);
        // 240 units a second over a 16,384 unit tile.
        EXPECT_NEAR(state.mFogDrift[0].x(), 1.f - 240.f / 16384.f, 1e-5f);
        EXPECT_FLOAT_EQ(state.mFogDrift[0].y(), 0.f);
        EXPECT_FLOAT_EQ(state.mFogDrift[0].w(), 1.f / 16384.f);
        EXPECT_FLOAT_EQ(state.mFogGloom.y(), 0.3f);
        for (int step = 0; step < 1000; ++step)
            gloom.advance({ 0.f, 1.f, 0.f, 0.f }, weather, 1.f);
        gloom.write(state);
        for (const osg::Vec4f& band : state.mFogDrift)
            for (int axis = 0; axis < 3; ++axis)
            {
                EXPECT_GE(band[axis], 0.f);
                EXPECT_LT(band[axis], 1.f);
            }
    }

    TEST(MWRenderFogGloom, drives_storm_sheets_across_the_wind)
    {
        Clockwork::FogGloom gloom;
        Clockwork::GloomWeather weather;
        weather.mWind = { 0.f, -1.f, 0.f };
        weather.mStorm = 1.f;
        weather.mSun = { 0.f, 3.f, 4.f };
        weather.mSunDisc = 0.5f;
        gloom.advance({ 0.f, 1.f, 0.f, 1.f }, weather, 1.f);
        Clockwork::SceneState state;
        gloom.write(state);
        // Full sheets at 1,200 units a second.
        EXPECT_FLOAT_EQ(state.mFogGloom.y(), 0.9f);
        EXPECT_FLOAT_EQ(state.mFogGloom.w(), 1.f);
        EXPECT_NEAR(state.mFogDrift[0].y(), 1200.f / 16384.f, 1e-5f);
        EXPECT_FLOAT_EQ(state.mFogWind.y(), -1.f);
        EXPECT_FLOAT_EQ(state.mFogWind.z(), 0.75f);
        EXPECT_FLOAT_EQ(state.mFogSun.z(), 0.8f);
        EXPECT_FLOAT_EQ(state.mFogSun.w(), 0.5f);
        // Without the storm setting the calm wisps stay.
        gloom.advance({ 0.f, 1.f, 0.f, 0.f }, weather, 0.f);
        gloom.write(state);
        EXPECT_FLOAT_EQ(state.mFogGloom.y(), 0.3f);
        EXPECT_FLOAT_EQ(state.mFogGloom.w(), 0.f);
        EXPECT_FLOAT_EQ(state.mFogWind.z(), 0.f);
        EXPECT_FLOAT_EQ(state.mFogSun.w(), 0.f);
    }
}
