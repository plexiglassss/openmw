#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>

#include <components/misc/osguservalues.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/shadervisitor.hpp>
#include <components/terrain/terraindrawable.hpp>
#include <components/vfs/manager.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Program>
#include <osg/Stencil>
#include <osg/Texture2D>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr VkFormat sNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    /// Sample zero of the standard 4x pattern.
    constexpr float sSampleZeroX = 0.375f;
    constexpr float sSampleZeroY = 0.125f;
    constexpr float sOpaqueMarker = 0.25f;

    struct SampledFrame
    {
        std::vector<std::byte> mColour;
        std::vector<std::byte> mOpaque;
        std::vector<std::byte> mDepth;
        std::vector<std::byte> mNormals;
        std::vector<std::byte> mStencil;
    };

    Clockwork::DrawPass makeMainPass(
        const DepthTargets& targets, const osg::Vec4f& sunPosition = {}, float ambient = 1.f)
    {
        Clockwork::DrawPass pass;
        pass.mScene.mSunPosition = sunPosition;
        pass.mScene.mSunAmbient = { ambient, ambient, ambient, 1.f };
        pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 1000.f;
        pass.mScene.mFogEnd = 2000.f;
        pass.mScene.mUnderwaterFogStart = 1000.f;
        pass.mScene.mUnderwaterFogEnd = 2000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 1000.f;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        return pass;
    }

    /// One main pass; above one sample, depth resolves too.
    /// @param resolveOpaque False leaves a marker in the opaque depth.
    SampledFrame renderSampled(Device& value, Scene& scene, osg::Node& root, osgUtil::SceneView& view,
        unsigned int frame, const DepthTargets& targets, VkSampleCountFlagBits samples,
        const Vulkan::ImageHandle* normals = nullptr, bool prepass = false, bool resolveOpaque = true,
        std::uint32_t worldCount = 0, const osg::Vec4f& sunPosition = {}, float ambient = 1.f)
    {
        cullFrame(root, view, frame);
        scene.mScene->sealFrame(frame);
        scene.mScene->setPrepassCamera(view.getCamera());
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(
                value, targets, samples, normals != nullptr ? normals->mFormat : VK_FORMAT_UNDEFINED);
        const Clockwork::MainSamples drawn = sampled.samples(true);
        if (!resolveOpaque)
        {
            imageBarrier(commands, targets.mOpaque.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, Vulkan::depthAspects(targets.mOpaque.mFormat));
            const VkClearDepthStencilValue marker{ sOpaqueMarker, 0 };
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(
                commands, targets.mOpaque.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &marker, 1, &range);
            imageBarrier(commands, targets.mOpaque.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, Vulkan::depthAspects(targets.mOpaque.mFormat));
        }
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        const VkExtent2D size{ targets.mColour.mWidth, targets.mColour.mHeight };
        if (prepass)
        {
            Clockwork::DrawPass depth = makeMainPass(targets, sunPosition, ambient);
            depth.mPhase = Clockwork::DrawPhase::Prepass;
            const Vulkan::ImageHandle* const prepassColour
                = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && samples != VK_SAMPLE_COUNT_1_BIT
                ? &sampled.mColour
                : nullptr;
            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene,
                samples != VK_SAMPLE_COUNT_1_BIT ? sampled.mDepth : targets.mDepth, size, depth, true, prepassColour);
        }
        Clockwork::DrawPass pass = makeMainPass(targets, sunPosition, ambient);
        pass.mWorldCount = worldCount;
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, size, clear, pass, false, prepass, nullptr, normals,
            samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr, nullptr, resolveOpaque);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        const std::uint32_t pixels = size.width * size.height;
        SampledFrame result;
        result.mColour = readLevel(value, next, targets.mColour, 0, pixels * 4, VK_IMAGE_ASPECT_COLOR_BIT, 0,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        result.mOpaque = readLevel(value, next, targets.mOpaque, 0, pixels * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        result.mDepth = readLevel(value, next, targets.mDepth, 0, pixels * 4, VK_IMAGE_ASPECT_DEPTH_BIT, 0,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (targets.mDepth.mFormat == VK_FORMAT_D32_SFLOAT_S8_UINT)
            result.mStencil = readLevel(value, next, targets.mDepth, 0, pixels, VK_IMAGE_ASPECT_STENCIL_BIT, 0,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (normals != nullptr)
            result.mNormals = readLevel(value, next, *normals, 0, pixels * 8, VK_IMAGE_ASPECT_COLOR_BIT, 0,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        dropSampledTargets(value, sampled);
        return result;
    }

    float floatAt(const std::vector<std::byte>& bytes, std::size_t index)
    {
        float result = 0.f;
        std::memcpy(&result, bytes.data() + index * 4, sizeof(result));
        return result;
    }

    float halfAt(const std::vector<std::byte>& bytes, std::size_t index)
    {
        std::uint16_t half = 0;
        std::memcpy(&half, bytes.data() + index * 2, sizeof(half));
        const int exponent = (half >> 10) & 0x1f;
        if (exponent == 0x1f)
            return (half & 0x3ffu) != 0
                ? std::numeric_limits<float>::quiet_NaN()
                : std::copysign(std::numeric_limits<float>::infinity(), (half & 0x8000u) != 0 ? -1.f : 1.f);
        const float magnitude = exponent == 0 ? std::ldexp(static_cast<float>(half & 0x3ff), -24)
                                              : std::ldexp(static_cast<float>((half & 0x3ff) | 0x400), exponent - 25);
        return (half & 0x8000) != 0 ? -magnitude : magnitude;
    }

    TEST(GpuSceneHalfFloat, preserves_nonfinite_readback_values)
    {
        constexpr std::array<std::uint16_t, 7> encoded{ 0, 0x3c00, 0xbc00, 0x7c00, 0xfc00, 0x7e00, 0xfe00 };
        std::vector<std::byte> bytes(sizeof(encoded));
        std::memcpy(bytes.data(), encoded.data(), bytes.size());
        EXPECT_EQ(halfAt(bytes, 0), 0.f);
        EXPECT_EQ(halfAt(bytes, 1), 1.f);
        EXPECT_EQ(halfAt(bytes, 2), -1.f);
        EXPECT_EQ(halfAt(bytes, 3), std::numeric_limits<float>::infinity());
        EXPECT_EQ(halfAt(bytes, 4), -std::numeric_limits<float>::infinity());
        EXPECT_TRUE(std::isnan(halfAt(bytes, 5)));
        EXPECT_TRUE(std::isnan(halfAt(bytes, 6)));
    }

    bool standardSamples(Device& value)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
        return properties.limits.standardSampleLocations == VK_TRUE
            && (properties.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_4_BIT) != 0;
    }

    /// A surface whose right edge leans across the pixels.
    TransparencySurface makeLeaningSurface(osg::Program& program)
    {
        TransparencySurface result = makeColdSurface(program, -40.f, 1.f);
        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            if (vertex.x() > -30.f && vertex.y() > 0.f)
                vertex.x() += 20.f;
        vertices.dirty();
        result.mGeometry->dirtyBound();
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, resolves_an_edge_between_its_samples)
    {
        Device& value = shared();
        if (!standardSamples(value))
            GTEST_SKIP() << "No standard 4x pattern";

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeLeaningSurface(*program);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame single = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_1_BIT);
        const SampledFrame sampled = renderSampled(value, scene, *root, *view, 2, targets, VK_SAMPLE_COUNT_4_BIT);
        dropTargets(value, targets);

        const auto red = [](const SampledFrame& frame, std::size_t column, std::size_t row) {
            return std::to_integer<int>(frame.mColour[(row * sTransparencyWidth + column) * 4]);
        };
        const int inside = red(single, 40, 16);
        const int outside = red(single, 100, 16);
        ASSERT_GT(inside, outside + 64);
        std::size_t intermediate = 0;
        for (std::size_t row = 1; row + 1 < sTransparencyHeight; ++row)
            for (std::size_t column = 1; column + 1 < sTransparencyWidth; ++column)
            {
                const int resolved = red(sampled, column, row);
                if (resolved > outside + 8 && resolved < inside - 8)
                    ++intermediate;
                bool uniform = true;
                for (std::size_t y = row - 1; y <= row + 1; ++y)
                    for (std::size_t x = column - 1; x <= column + 1; ++x)
                        uniform = uniform && red(single, x, y) == red(single, column, row);
                if (uniform)
                {
                    EXPECT_NEAR(resolved, red(single, column, row), 1) << column << ',' << row;
                }
            }
        // Both side edges and the ends of the quad.
        EXPECT_GT(intermediate, 40u);
    }

    /// Four corners on the plane z = -10 + x/2 - 3y/10.
    TransparencySurface makeSlantedSurface(osg::Program& program, bool flat)
    {
        TransparencySurface result = makeColdSurface(program, 0.f, 1.f);
        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = vertex.x() < 12.f ? -4.f : 4.f;
            vertex.y() = vertex.y() < 0.f ? -3.f : 3.f;
            vertex.z() = flat ? -8.f : -10.f + 0.5f * vertex.x() - 0.3f * vertex.y();
        }
        vertices.dirty();
        result.mGeometry->dirtyBound();
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, resolves_depth_to_its_sample_zero)
    {
        Device& value = shared();
        if (!standardSamples(value))
            GTEST_SKIP() << "No standard 4x pattern";

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeSlantedSurface(*program, false);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame single = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_1_BIT);
        const SampledFrame sampled = renderSampled(value, scene, *root, *view, 2, targets, VK_SAMPLE_COUNT_4_BIT);
        dropTargets(value, targets);

        // Depth is affine on screen: predict sample zero from centres.
        std::size_t checked = 0;
        for (std::size_t row = 1; row + 2 < sTransparencyHeight; ++row)
            for (std::size_t column = 1; column + 2 < sTransparencyWidth; ++column)
            {
                const std::size_t at = row * sTransparencyWidth + column;
                const std::array<float, 5> around{ floatAt(single.mOpaque, at), floatAt(single.mOpaque, at + 1),
                    floatAt(single.mOpaque, at + sTransparencyWidth), floatAt(single.mOpaque, at - 1),
                    floatAt(single.mOpaque, at - sTransparencyWidth) };
                if (std::any_of(around.begin(), around.end(), [](float depth) { return depth <= 0.f; }))
                    continue;
                const float expected = around[0] + (around[1] - around[0]) * (sSampleZeroX - 0.5f)
                    + (around[2] - around[0]) * (sSampleZeroY - 0.5f);
                const float resolved = floatAt(sampled.mOpaque, at);
                EXPECT_NEAR(resolved, expected, 2e-6f) << column << ',' << row;
                EXPECT_GT(std::abs(resolved - around[0]), 1e-5f) << column << ',' << row;
                EXPECT_EQ(floatAt(sampled.mDepth, at), resolved) << column << ',' << row;
                ++checked;
            }
        EXPECT_GT(checked, 100u);
    }

    TEST_F(MWRenderGpuSceneVk, resolves_a_flat_opaque_depth_as_one_sample)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeSlantedSurface(*program, true);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame single = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_1_BIT);
        const SampledFrame sampled = renderSampled(value, scene, *root, *view, 2, targets, VK_SAMPLE_COUNT_4_BIT);
        dropTargets(value, targets);

        const std::size_t centre = (sTransparencyHeight / 2) * sTransparencyWidth + sTransparencyWidth / 2;
        ASSERT_GT(floatAt(single.mOpaque, centre), 0.f);
        std::size_t equal = 0;
        for (std::size_t at = 0; at < std::size_t{ sTransparencyWidth } * sTransparencyHeight; ++at)
            if (floatAt(single.mOpaque, at) == floatAt(sampled.mOpaque, at))
                ++equal;
        // Only the quad's edge pixels may differ.
        EXPECT_GT(equal, std::size_t{ sTransparencyWidth } * sTransparencyHeight * 9 / 10);
        EXPECT_EQ(floatAt(sampled.mOpaque, centre), floatAt(single.mOpaque, centre));
    }

    TEST_F(MWRenderGpuSceneVk, averages_the_normals_at_an_edge)
    {
        Device& value = shared();

        using ColorMode = SceneUtil::VertexColorModes;
        for (const auto& [textureAlpha, alpha, fade, materialAlpha, mode, localShadows] :
            { std::tuple{ 1.f, 1.f, 1.f, 1.f, ColorMode::None, true },
                std::tuple{ 0.f, 1.f, 1.f, 1.f, ColorMode::None, true },
                std::tuple{ 1.f, 0.f, 1.f, 1.f, ColorMode::None, true },
                std::tuple{ 1.f, 1.f, 0.f, 1.f, ColorMode::None, true },
                std::tuple{ 1.f, 1.f, 1.f, 0.f, ColorMode::None, true },
                std::tuple{ 1.f, 1.f, 1.f, 0.f, ColorMode::Diffuse, true },
                std::tuple{ 1.f, 1.f, 1.f, 0.f, ColorMode::AmbientAndDiffuse, true },
                std::tuple{ 1.f, 1.f, 1.f, 1.f, ColorMode::None, false },
                std::tuple{ 0.f, 1.f, 1.f, 1.f, ColorMode::None, false },
                std::tuple{ 1.f, 1.f, 1.f, 0.f, ColorMode::None, false } })
            for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                SCOPED_TRACE(testing::Message()
                    << textureAlpha << ',' << alpha << ',' << fade << ',' << materialAlpha << ','
                    << static_cast<int>(mode) << ',' << localShadows << ',' << samples);
                auto defines = shadowDefines(1);
                defines["localShadows"] = localShadows ? "1" : "0";
                defines["localWorldShadows"] = localShadows ? "1" : "0";
                Scene scene(value, defines);
                TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                object.mDefines["alphaToCoverage"] = "0";
                object.mDefines["diffuseMap"] = "1";
                object.mDefines["alphaFunc"] = std::to_string(GL_ALWAYS);
                object.mDefines["disableNormals"] = "0";
                object.mDefines["softParticles"] = "0";
                object.mDefines["useTreeAnim"] = "0";
                object.mDefines["forcePPL"] = "1";
                osg::ref_ptr<osg::Program> program
                    = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
                ASSERT_NE(program, nullptr);
                TransparencySurface surface = makeLeaningSurface(*program);
                for (auto& vertex : *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray()))
                    vertex.z() = -10.f;
                auto* state = surface.mGeometry->getOrCreateStateSet();
                state->setTextureAttributeAndModes(0,
                    makeTexture(makePixels(
                        1, 1, GL_RGBA, { 255, 255, 255, static_cast<unsigned char>(textureAlpha * 255.f) })));
                state->addUniform(new osg::Uniform("diffuseMap", 0));
                setTransparency(*state, alpha, fade, osg::StateAttribute::ON);
                auto* material = static_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
                material->setDiffuse({ 1.f, 1.f, 1.f, materialAlpha });
                material->setVertexColorMode(mode);
                material->setStateSet(state);
                state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
                state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE));
                state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, true));
                osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
                stencil->setFunction(osg::Stencil::ALWAYS, 3, 0xff);
                stencil->setOperation(osg::Stencil::KEEP, osg::Stencil::KEEP, osg::Stencil::REPLACE);
                state->setAttributeAndModes(stencil, osg::StateAttribute::ON);
                osg::Group* root = scene.mScene->getNode();
                scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
                root->addChild(surface.mRoot);
                osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
                view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
                view->setProjectionMatrixAsOrtho(-100.f, 100.f, -100.f, 100.f, 1.f, 100.f);

                const DepthTargets targets
                    = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT_S8_UINT);
                Vulkan::TargetOptions options;
                options.mFormat = sNormalsFormat;
                options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                options.mWidth = sTransparencyWidth;
                options.mHeight = sTransparencyHeight;
                const Vulkan::ImageHandle normals = Vulkan::createTarget(*value.mDevice, options, "normals test");
                cullFrame(*root, *view, 0);
                const SampledFrame sampled
                    = renderSampled(value, scene, *root, *view, 1, targets, samples, &normals, false, false, 1);
                Vulkan::destroyTarget(*value.mDevice, normals);
                dropTargets(value, targets);

                // The facing quad writes z one, the clear zero.
                const auto z = [&](std::size_t column, std::size_t row) {
                    return halfAt(sampled.mNormals, (row * sTransparencyWidth + column) * 4 + 2);
                };
                EXPECT_NEAR(z(40, 16), 1.f, 0.01f);
                EXPECT_NEAR(z(100, 16), 0.f, 0.01f);
                std::size_t intermediate = 0;
                for (std::size_t row = 0; row < sTransparencyHeight; ++row)
                    for (std::size_t column = 0; column < sTransparencyWidth; ++column)
                        if (z(column, row) > 0.1f && z(column, row) < 0.9f)
                            ++intermediate;
                if (samples == VK_SAMPLE_COUNT_4_BIT)
                {
                    EXPECT_GT(intermediate, 40u);
                }
                const std::size_t inside = 16 * sTransparencyWidth + 40;
                const std::size_t outside = 16 * sTransparencyWidth + 100;
                EXPECT_NEAR(floatAt(sampled.mDepth, inside), 90.f / 99.f, 1e-6f);
                EXPECT_EQ(floatAt(sampled.mDepth, outside), 0.f);
                EXPECT_EQ(std::to_integer<unsigned>(sampled.mStencil[inside]), 3u);
                EXPECT_EQ(std::to_integer<unsigned>(sampled.mStencil[outside]), 0u);
                EXPECT_NEAR(halfAt(sampled.mNormals, inside * 4), 0.5f, 0.001f);
                EXPECT_NEAR(halfAt(sampled.mNormals, inside * 4 + 1), 0.5f, 0.001f);
                const float diffuseAlpha = mode == ColorMode::None ? materialAlpha : 1.f;
                if (textureAlpha * alpha * fade * diffuseAlpha == 0.f)
                    for (std::size_t channel = 0; channel < 3; ++channel)
                        EXPECT_EQ(sampled.mColour[inside * 4 + channel], std::byte{ 0 });
                else
                    EXPECT_GT(std::to_integer<int>(sampled.mColour[inside * 4]), 64);
            }
    }

    /// The objects twin with a GEQUAL alpha test.
    osg::ref_ptr<osg::Program> makeCoverageProgram(Scene& scene, bool coverage, bool test = true)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = coverage ? "1" : "0";
        object.mDefines["alphaFunc"] = std::to_string(test ? GL_GEQUAL : GL_ALWAYS);
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    /// Stored as a texel and as the reference alike.
    constexpr float sHalfAlpha = 128.f / 255.f;

    /// @param coverage The mode the shader visitor sets.
    TransparencySurface makeCoverageSurface(osg::Program& program, osg::Texture2D* texture, float left, bool coverage)
    {
        TransparencySurface result
            = makeSurface(program, texture, left, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, sHalfAlpha, false);
        setUnitAlpha(result);
        osg::StateSet* state = result.mGeometry->getOrCreateStateSet();
        state->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GEQUAL, sHalfAlpha), osg::StateAttribute::ON);
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB,
            (coverage ? osg::StateAttribute::ON : osg::StateAttribute::OFF) | osg::StateAttribute::OVERRIDE);
        return result;
    }

    int redAt(const SampledFrame& frame, std::size_t column, std::size_t row)
    {
        return std::to_integer<int>(frame.mColour[(row * sTransparencyWidth + column) * 4]);
    }

    void checkVisitorCutoutMaterials(bool normalMaps, GpuProducer producer, const std::string& prefix = "objects")
    {
        SCOPED_TRACE(static_cast<int>(producer));
        Device& value = shared();
        // Construct the fixed-function state emitted by the NIF loader, then let
        // the production visitor choose its shaders, samplers and alpha state.
        // The manually authored coverage shaders above bypass this conversion.
        Scene scene(value,
            { { "forcePPL", "1" }, { "backlitFoliage", "1" }, { "disableNormals", "0" }, { "classicLighting", "1" } });
        const VFS::Manager vfs;
        Resource::ImageManager images(&vfs, 1.0);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        const auto quad = [&](float left, float width, float z, osg::Image* image, bool cutout) {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3(left, -80.f, z), osg::Vec3(width, 0.f, 0.f), osg::Vec3(0.f, 160.f, 0.f));
            // NIF geometry supplies a normal per vertex. OSG's tangent
            // generator indexes that array by the triangle's vertex index.
            osg::ref_ptr<osg::Vec3Array> vertexNormals
                = new osg::Vec3Array(geometry->getVertexArray()->getNumElements());
            std::fill(vertexNormals->begin(), vertexNormals->end(), osg::Vec3f(0.f, 0.f, 1.f));
            geometry->setNormalArray(vertexNormals, osg::Array::BIND_PER_VERTEX);
            osg::StateSet* state = geometry->getOrCreateStateSet();
            state->setAttribute(new SceneUtil::Material);
            state->setMode(GL_BLEND, osg::StateAttribute::OFF);
            state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
            state->setTextureAttributeAndModes(0, makeTexture(image));
            state->setTextureAttribute(0, new SceneUtil::TextureType("diffuseMap"));
            if (normalMaps && z == 0.f)
            {
                // Quantizing a valid tangent normal can put X/Y just outside
                // the unit circle. BC5 endpoints have this same precision.
                state->setTextureAttributeAndModes(1, makeTexture(makePixels(1, 1, GL_RG, { 255, 128 })));
                state->setTextureAttribute(1, new SceneUtil::TextureType("normalMap"));
            }
            if (cutout)
            {
                state->setUserValue(Misc::OsgUserValues::sFoliage, true);
                // Authored foliage uses a GREATER test, often well below 0.5.
                state->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 40.f / 255.f));
            }
            captured->addChild(geometry);
            return geometry;
        };
        quad(-100.f, 200.f, -10.f, makePixels(1, 1, GL_RGBA, { 20, 40, 140, 255 }), false);
        quad(-70.f, 40.f, 0.f,
            makePixels(2, 2, GL_RGBA, { 30, 160, 50, 255, 0, 0, 0, 0, 255, 255, 255, 0, 30, 160, 50, 255 }), true);
        quad(20.f, 40.f, 0.f, makePixels(1, 1, GL_RGBA, { 170, 70, 30, 255 }), false);
        Shader::ShaderVisitor visitor(scene.mShaders, images, prefix);
        visitor.setConvertAlphaTestToAlphaToCoverage(true);
        captured->accept(visitor);
        if (normalMaps)
            for (unsigned int child = 1; child < captured->getNumChildren(); ++child)
            {
                const auto* geometry = static_cast<const osg::Geometry*>(captured->getChild(child));
                const auto* tangents = dynamic_cast<const osg::Vec4Array*>(geometry->getTexCoordArray(7));
                ASSERT_NE(tangents, nullptr);
                ASSERT_EQ(tangents->size(), geometry->getVertexArray()->getNumElements());
                for (const osg::Vec4f& tangent : *tangents)
                {
                    for (int component = 0; component < 4; ++component)
                        ASSERT_TRUE(std::isfinite(tangent[component]));
                    ASSERT_GT(osg::Vec3f(tangent.x(), tangent.y(), tangent.z()).length(), 0.5f);
                }
            }

        scene.mScene->capture(*captured, producer);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        auto view = makeCullView(*root);
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions normalOptions;
        normalOptions.mFormat = sNormalsFormat;
        normalOptions.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        normalOptions.mWidth = sTransparencyWidth;
        normalOptions.mHeight = sTransparencyHeight;
        const Vulkan::ImageHandle normals = Vulkan::createTarget(*value.mDevice, normalOptions, "visitor normals");
        cullFrame(*root, *view, 0);
        unsigned int frame = 0;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
        const auto supportedSamples
            = properties.limits.framebufferColorSampleCounts & properties.limits.framebufferDepthSampleCounts;
        testing::Test::RecordProperty("sample_counts_tested", static_cast<int>(supportedSamples & 7u));
        testing::Test::RecordProperty("prepass_variants", "off,on");
        testing::Test::RecordProperty("shader_family", prefix);
        testing::Test::RecordProperty("capture_producers",
            prefix == "objects" ? "animation,paged" : sProducerNames[static_cast<std::size_t>(producer)]);
        for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            if ((supportedSamples & samples) == 0)
                continue;
            for (const bool prepass : { false, true })
            {
                SCOPED_TRACE(testing::Message() << samples << ',' << prepass);
                const auto drawn = renderSampled(value, scene, *root, *view, ++frame, targets, samples, &normals,
                    prepass, true, 0, { 1.f, 0.f, 1.f, 0.f }, 0.f);
                const auto rgb = [&](std::size_t x, std::size_t y) {
                    const std::size_t at = (y * sTransparencyWidth + x) * 4;
                    return std::array{ std::to_integer<int>(drawn.mColour[at]),
                        std::to_integer<int>(drawn.mColour[at + 1]), std::to_integer<int>(drawn.mColour[at + 2]) };
                };
                const auto expectNormal = [&](std::size_t x, std::size_t y, bool mapped) {
                    // Besides rejecting NaNs, prove the map was actually used:
                    // the sampled tangent normal faces X, the mesh faces Z.
                    const std::array<float, 3> expected
                        = mapped ? std::array{ 1.f, 0.502f, 0.5f } : std::array{ 0.5f, 0.5f, 1.f };
                    for (std::size_t channel = 0; channel < 3; ++channel)
                    {
                        const std::size_t at = (y * sTransparencyWidth + x) * 4 + channel;
                        std::uint16_t stored = 0;
                        std::memcpy(&stored, drawn.mNormals.data() + at * sizeof(stored), sizeof(stored));
                        EXPECT_NE(stored & 0x7c00u, 0x7c00u) << "Non-finite normal at " << x << ',' << y;
                        EXPECT_NEAR(halfAt(drawn.mNormals, at), expected[channel], 0.003f) << x << ',' << y;
                    }
                };
                const auto background = rgb(56, 8);
                const auto opaque = rgb(78, 8);
                // Both the authored Z normal and reconstructed grazing X
                // normal face this sun at 45 degrees. Zero ambient also makes
                // a non-finite normal visible in the final forward colour.
                const float lambert = std::sqrt(0.5f);
                constexpr std::array backgroundSource{ 20, 40, 140 };
                constexpr std::array opaqueSource{ 170, 70, 30 };
                constexpr std::array leafSource{ 30, 160, 50 };
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    EXPECT_NEAR(background[channel], backgroundSource[channel] * lambert, 1.5f);
                    EXPECT_NEAR(opaque[channel], opaqueSource[channel] * lambert, 1.5f);
                }
                EXPECT_GT(background[2], background[0] + 64);
                EXPECT_GT(opaque[0], opaque[2] + 64);
                expectNormal(56, 8, false);
                expectNormal(78, 8, normalMaps);
                // Each row crosses one leaf texel and one clear texel. Clear
                // black AND clear white must expose the same blue background.
                unsigned int leaves = 0;
                unsigned int holes = 0;
                for (const std::size_t y : { 8u, 24u })
                    for (const std::size_t x : { 21u, 34u })
                    {
                        const auto pixel = rgb(x, y);
                        if (pixel[1] > pixel[0] + 64 && pixel[1] > pixel[2] + 64)
                        {
                            for (std::size_t channel = 0; channel < 3; ++channel)
                                EXPECT_NEAR(pixel[channel], leafSource[channel] * lambert, 1.5f);
                            expectNormal(x, y, normalMaps);
                            ++leaves;
                        }
                        else
                        {
                            expectNormal(x, y, false);
                            for (std::size_t channel = 0; channel < 3; ++channel)
                                EXPECT_NEAR(pixel[channel], background[channel], 1);
                            ++holes;
                        }
                    }
                EXPECT_EQ(leaves, 2u);
                EXPECT_EQ(holes, 2u);
            }
        }
        Vulkan::destroyTarget(*value.mDevice, normals);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, renders_visitor_cutout_and_opaque_materials_with_prepass)
    {
        for (const auto producer : { GpuProducer::Animation, GpuProducer::Paged })
            checkVisitorCutoutMaterials(false, producer);
    }

    TEST_F(MWRenderGpuSceneVk, renders_quantized_normal_mapped_cutout_and_opaque_materials)
    {
        for (const auto producer : { GpuProducer::Animation, GpuProducer::Paged })
            checkVisitorCutoutMaterials(true, producer);
    }

    TEST_F(MWRenderGpuSceneVk, renders_quantized_groundcover_normals)
    {
        checkVisitorCutoutMaterials(false, GpuProducer::Groundcover, "groundcover");
        checkVisitorCutoutMaterials(true, GpuProducer::Groundcover, "groundcover");
    }

    TEST_F(MWRenderGpuSceneVk, renders_quantized_bs_normals)
    {
        checkVisitorCutoutMaterials(false, GpuProducer::Animation, "bs/default");
        checkVisitorCutoutMaterials(true, GpuProducer::Animation, "bs/default");
    }

    TEST_F(MWRenderGpuSceneVk, renders_quantized_terrain_normals)
    {
        Device& value = shared();
        Scene scene(value, { { "forcePPL", "1" }, { "disableNormals", "0" }, { "classicLighting", "1" } });
        // The same shader capabilities, texture units and reconstruction flag
        // as Terrain::createPasses selects for an RG normal-map layer.
        osg::ref_ptr<osg::Program> program = scene.mShaders.getProgram("terrain",
            { { "normalMap", "1" }, { "blendMap", "0" }, { "specularMap", "0" }, { "parallax", "0" },
                { "reconstructNormalZ", "1" }, { "detailFade", "0" } },
            nullptr, {}, Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        for (const bool grazing : { false, true })
        {
            osg::ref_ptr<osg::Geometry> quad = osg::createTexturedQuadGeometry(
                osg::Vec3(grazing ? 20.f : -70.f, -80.f, 0.f), osg::Vec3(40.f, 0.f, 0.f), osg::Vec3(0.f, 160.f, 0.f));
            osg::ref_ptr<Terrain::TerrainDrawable> terrain = new Terrain::TerrainDrawable;
            terrain->setVertexArray(quad->getVertexArray());
            terrain->setTexCoordArray(0, quad->getTexCoordArray(0));
            osg::ref_ptr<osg::Vec3Array> vertexNormals = new osg::Vec3Array(4);
            std::fill(vertexNormals->begin(), vertexNormals->end(), osg::Vec3f(0.f, 0.f, 1.f));
            terrain->setNormalArray(vertexNormals, osg::Array::BIND_PER_VERTEX);
            osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(4);
            std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
            terrain->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
            terrain->addPrimitiveSet(quad->getPrimitiveSet(0));
            osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
            state->setAttributeAndModes(program);
            state->setTextureAttribute(0, makeTexture(makePixels(1, 1, GL_RGBA, { 170, 70, 30, 255 })));
            state->addUniform(new osg::Uniform("diffuseMap", 0));
            state->setTextureAttribute(
                2, makeTexture(makePixels(1, 1, GL_RG, { static_cast<unsigned char>(grazing ? 255 : 128), 128 })));
            state->addUniform(new osg::Uniform("normalMap", 2));
            state->addUniform(new osg::Uniform("colorMode", 2));
            terrain->setPasses({ state });
            osg::ref_ptr<osg::Node> chunk = scene.mScene->createTerrainChunk(*terrain, osg::Vec3d(), false);
            ASSERT_NE(chunk, nullptr);
            root->addChild(chunk);
        }
        auto view = makeCullView(*root);
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions options;
        options.mFormat = sNormalsFormat;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = sTransparencyWidth;
        options.mHeight = sTransparencyHeight;
        const Vulkan::ImageHandle normals = Vulkan::createTarget(*value.mDevice, options, "terrain RG normals");
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(value.mDevice->physical(), &properties);
        const auto supportedSamples
            = properties.limits.framebufferColorSampleCounts & properties.limits.framebufferDepthSampleCounts;
        RecordProperty("sample_counts_tested", static_cast<int>(supportedSamples & 7u));
        RecordProperty("prepass_variants", "off,on");
        RecordProperty("shader_family", "terrain");
        RecordProperty("capture_producers", "terrain");
        cullFrame(*root, *view, 0);
        unsigned int frame = 0;
        for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            if ((supportedSamples & samples) == 0)
                continue;
            for (const bool prepass : { false, true })
            {
                SCOPED_TRACE(testing::Message() << samples << ',' << prepass);
                const auto drawn = renderSampled(value, scene, *root, *view, ++frame, targets, samples, &normals,
                    prepass, true, 0, { 1.f, 0.f, 1.f, 0.f }, 0.f);
                for (const bool grazing : { false, true })
                {
                    const std::size_t pixel = (8 * sTransparencyWidth + (grazing ? 78 : 28)) * 4;
                    const std::array expected
                        = grazing ? std::array{ 1.f, 0.502f, 0.5f } : std::array{ 0.502f, 0.502f, 1.f };
                    constexpr std::array source{ 170, 70, 30 };
                    for (std::size_t channel = 0; channel < 3; ++channel)
                    {
                        std::uint16_t stored = 0;
                        std::memcpy(
                            &stored, drawn.mNormals.data() + (pixel + channel) * sizeof(stored), sizeof(stored));
                        EXPECT_NE(stored & 0x7c00u, 0x7c00u) << "Non-finite terrain normal";
                        EXPECT_NEAR(halfAt(drawn.mNormals, pixel + channel), expected[channel], 0.003f);
                        EXPECT_NEAR(std::to_integer<int>(drawn.mColour[pixel + channel]),
                            source[channel] * std::sqrt(0.5f), 1.5f);
                    }
                    EXPECT_GT(floatAt(drawn.mDepth, pixel / 4), 0.f);
                }
            }
        }
        Vulkan::destroyTarget(*value.mDevice, normals);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, covers_half_the_samples_at_half_alpha)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, true);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> half = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 128 }));
        TransparencySurface covered = makeCoverageSurface(*program, half, -60.f, true);
        TransparencySurface solid = makeCoverageSurface(*program, half, 20.f, false);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(covered.mRoot);
        captured->addChild(solid.mRoot);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*captured, GpuProducer::Animation);
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame sampled = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_4_BIT);
        const SampledFrame single = renderSampled(value, scene, *root, *view, 2, targets, VK_SAMPLE_COUNT_1_BIT);
        dropTargets(value, targets);

        // Quad centres: x = -48 and 32 in world units.
        constexpr std::size_t coveredColumn = 29;
        constexpr std::size_t solidColumn = 73;
        const float full = static_cast<float>(redAt(sampled, solidColumn, 16));
        ASSERT_GT(full, 64.f);
        float part = 0.f;
        for (std::size_t row = 8; row < 24; ++row)
            for (std::size_t column = coveredColumn - 4; column < coveredColumn + 4; ++column)
                part += static_cast<float>(redAt(sampled, column, row)) / full;
        EXPECT_NEAR(part / (16 * 8), 0.5f, 0.15f);
        // One sample keeps the alpha test's answer.
        EXPECT_NEAR(redAt(single, coveredColumn, 16), redAt(single, solidColumn, 16), 1);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_coverage_alpha_below_the_puddle_mark)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, true);
        ASSERT_NE(program, nullptr);
        // A flat opaque texel: the alpha has no slope.
        osg::ref_ptr<osg::Texture2D> solid = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 }));
        TransparencySurface surface = makeCoverageSurface(*program, solid, -60.f, true);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // The scene colour's format, which stores alpha unclamped.
        DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::destroyTarget(*value.mDevice, targets.mColour);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sTransparencyWidth;
        options.mHeight = sTransparencyHeight;
        targets.mColour = Vulkan::createTarget(*value.mDevice, options, "float test colour");
        const SampledTargets sampled = makeSampledTargets(value, targets, VK_SAMPLE_COUNT_4_BIT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        scene.mScene->setPrepassCamera(view->getCamera());
        value.mRing->begin(1);
        scene.mScene->recordFrame(1, 1);
        const VkExtent2D size{ sTransparencyWidth, sTransparencyHeight };
        // Prepassed, the main pass tests at equal depth without coverage.
        Clockwork::DrawPass depth = makeMainPass(targets);
        depth.mPhase = Clockwork::DrawPhase::Prepass;
        const Vulkan::ImageHandle* const prepassColour
            = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 ? &sampled.mColour : nullptr;
        Clockwork::drawPrepass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, sampled.mDepth, size,
            depth, true, prepassColour);
        const Clockwork::MainSamples drawn = sampled.samples();
        Clockwork::drawMainPass(value.mDevice->commands(), value.mRing->commands(), scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, size, {}, makeMainPass(targets), false, true, nullptr, nullptr, &drawn);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::vector<std::byte> colour
            = readLevel(value, 0, targets.mColour, 0, sTransparencyWidth * sTransparencyHeight * 8,
                VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);

        // Alpha above two marks standing water for the puddles.
        const std::size_t centre = std::size_t{ 16 } * sTransparencyWidth + 29;
        EXPECT_GT(halfAt(colour, centre * 4), 0.25f);
        EXPECT_LE(halfAt(colour, centre * 4 + 3), 1.f);
    }

    TEST_F(MWRenderGpuSceneVk, distinguishes_minified_puddle_marks)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" }, { "adjustCoverage", "1" } });
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, false, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture
            = makeTexture(makePixels(256, 256, GL_RGBA, std::vector<unsigned char>(std::size_t{ 256 } * 256 * 4, 255)));
        TransparencySurface surface
            = makeSurface(*program, texture, -60.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(surface);
        auto& coordinates = static_cast<osg::Vec2Array&>(*surface.mGeometry->getTexCoordArray(0));
        for (osg::Vec2f& coordinate : coordinates)
            coordinate *= 16.f;
        coordinates.dirty();
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        unsigned int frame = 0;
        for (const bool wet : { false, true })
        {
            SCOPED_TRACE(wet);
            cullFrame(*root, *view, ++frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(
                value, scene, *view, frame, frame % Vulkan::sFramesInFlight, true, false, false, nullptr,
                [wet](Clockwork::DrawPass& pass) {
                    pass.mScene.mFogStart = 1000.f;
                    pass.mScene.mFogEnd = 2000.f;
                    pass.mScene.mWeather.mSurface.mWet = wet ? 1.f : 0.f;
                    pass.mScene.mWeather.mSurfaceStrength = 3.f;
                },
                VK_FORMAT_R16G16B16A16_SFLOAT);
            float largest = 0.f;
            for (std::size_t row = 8; row < 24; ++row)
                for (std::size_t column = 25; column < 34; ++column)
                {
                    const std::size_t texel = (row * sTransparencyWidth + column) * 4;
                    EXPECT_GT(halfAt(rendered.mPixels, texel), 0.25f);
                    largest = std::max(largest, halfAt(rendered.mPixels, texel + 3));
                }
            EXPECT_LE(largest, 1.f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, prepasses_the_coverage_the_main_pass_draws)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> coverage = makeCoverageProgram(scene, true);
        osg::ref_ptr<osg::Program> opaque = makeCoverageProgram(scene, false, false);
        ASSERT_NE(coverage, nullptr);
        ASSERT_NE(opaque, nullptr);
        osg::ref_ptr<osg::Texture2D> red = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 128 }));
        osg::ref_ptr<osg::Texture2D> green = makeTexture(makePixels(1, 1, GL_RGBA, { 0, 255, 0, 255 }));
        TransparencySurface front = makeCoverageSurface(*coverage, red, -60.f, true);
        TransparencySurface back
            = makeSurface(*opaque, green, -100.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(back);
        auto& vertices = *static_cast<osg::Vec3Array*>(back.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = vertex.x() < -90.f ? -100.f : 100.f;
            vertex.z() = -10.f;
        }
        vertices.dirty();
        back.mGeometry->dirtyBound();
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(front.mRoot);
        captured->addChild(back.mRoot);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*captured, GpuProducer::Animation);
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame plain = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_4_BIT);
        const std::uint32_t plainDraws = GpuSceneVkFixture::drawCount(*scene.mScene);
        const SampledFrame prepassed
            = renderSampled(value, scene, *root, *view, 2, targets, VK_SAMPLE_COUNT_4_BIT, nullptr, true);
        const std::uint32_t prepassDraws = GpuSceneVkFixture::drawCount(*scene.mScene);
        dropTargets(value, targets);

        // Both buckets prepass, the coverage one included.
        EXPECT_EQ(prepassDraws, plainDraws + 2);
        // Dynamic comparisons stay outside the cached pipeline key.
        const std::vector<Clockwork::PipelineKey> keys = scene.mScene->pipelines()->keys();
        EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const Clockwork::PipelineKey& key) {
            return key.mColourFormat != VK_FORMAT_UNDEFINED
                && static_cast<VkCompareOp>(key.mDepthCompare)
                == (key.mDynamicTests ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL)
                && !key.mDepthWrite && !key.mAlphaToCoverage;
        }));
        // A prepass sample the main pass leaves bare shows black.
        for (std::size_t row = 8; row < 24; ++row)
            for (std::size_t column = 25; column < 33; ++column)
            {
                const std::size_t at = (row * sTransparencyWidth + column) * 4;
                for (std::size_t channel = 0; channel < 2; ++channel)
                    EXPECT_NEAR(std::to_integer<int>(prepassed.mColour[at + channel]),
                        std::to_integer<int>(plain.mColour[at + channel]), 2)
                        << column << ',' << row << ',' << channel;
            }
        const std::size_t centre = (std::size_t{ 16 } * sTransparencyWidth + 29) * 4;
        EXPECT_GT(std::to_integer<int>(plain.mColour[centre]), 32);
        EXPECT_GT(std::to_integer<int>(plain.mColour[centre + 1]), 32);
    }

    void checkSeededAlpha(VkSampleCountFlagBits samples, bool seeded)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, true);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> red = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 }));
        TransparencySurface surface = makeCoverageSurface(*program, red, -60.f, true);
        // Large bounds put the cutout into the seed.
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            vertex.y() *= 1.2f;
        vertices.dirty();
        surface.mGeometry->dirtyBound();
        // Only static chunks take the seed.
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(source, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(value, targets, samples);
        const Vulkan::ImageHandle& targetDepth = samples == VK_SAMPLE_COUNT_1_BIT ? targets.mDepth : sampled.mDepth;
        scene.mScene->setPrepassCamera(view->getCamera());
        scene.mScene->setOcclusionEnabled(seeded);
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        value.mRing->begin(0);
        scene.mScene->recordFrame(0, 0);
        EXPECT_EQ(scene.mScene->occlusionSeeded(), seeded);
        const VkCommandBuffer commands = value.mRing->commands();
        const VkExtent2D size{ sTransparencyWidth, sTransparencyHeight };
        Clockwork::DrawPass depth = makeMainPass(targets);
        const Vulkan::ImageHandle* const prepassColour
            = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && samples != VK_SAMPLE_COUNT_1_BIT
            ? &sampled.mColour
            : nullptr;
        if (seeded)
        {
            depth.mPhase = Clockwork::DrawPhase::PrepassSeed;
            Clockwork::drawPrepass(
                value.mDevice->commands(), commands, *scene.mScene, targetDepth, size, depth, true, prepassColour);
            scene.mScene->resolveOcclusion(scene.mScene->buildPyramid(targetDepth));
        }
        depth.mPhase = Clockwork::DrawPhase::Prepass;
        Clockwork::drawPrepass(
            value.mDevice->commands(), commands, *scene.mScene, targetDepth, size, depth, !seeded, prepassColour);
        // Inspect depth before lighting reads it or main writes it.
        ASSERT_TRUE(scene.mScene->buildPyramid(targetDepth));
        const Clockwork::MainSamples drawn = sampled.samples();
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, size, {}, makeMainPass(targets), false, true, nullptr, nullptr,
            samples == VK_SAMPLE_COUNT_1_BIT ? nullptr : &drawn);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::vector<std::byte> colour
            = readLevel(value, 1, targets.mColour, 0, sTransparencyWidth * sTransparencyHeight * 4,
                VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const Vulkan::ImageHandle& pyramid = GpuSceneVkFixture::device(*scene.mScene).mPyramid;
        const std::vector<std::byte> beforeMain
            = readLevel(value, 1, pyramid, 0, std::size_t{ pyramid.mWidth } * pyramid.mHeight * 4);
        const std::size_t pixel = std::size_t{ pyramid.mHeight } / 2 * pyramid.mWidth
            + std::size_t{ 29 } * pyramid.mWidth / sTransparencyWidth;
        EXPECT_GT(floatAt(beforeMain, pixel), 0.f);
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);

        // The main pass keeps the prepass coverage.
        const std::size_t centre = (std::size_t{ 16 } * sTransparencyWidth + 29) * 4;
        EXPECT_GT(std::to_integer<int>(colour[centre]), 32);
    }

    TEST_F(MWRenderGpuSceneVk, draws_a_seeded_alpha_test_above_one_sample)
    {
        checkSeededAlpha(VK_SAMPLE_COUNT_4_BIT, true);
    }

    TEST_F(MWRenderGpuSceneVk, prepasses_seeded_alpha_once)
    {
        checkSeededAlpha(VK_SAMPLE_COUNT_1_BIT, true);
    }

    TEST_F(MWRenderGpuSceneVk, prepasses_unseeded_alpha)
    {
        checkSeededAlpha(VK_SAMPLE_COUNT_4_BIT, false);
    }

    /// A static half through its birth, against its whole red.
    void checkStaticFade(VkSampleCountFlagBits samples, bool alphaTested, bool prepass = true)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, alphaTested, alphaTested);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> red = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 }));
        TransparencySurface surface = alphaTested
            ? makeCoverageSurface(*program, red, -60.f, true)
            : makeSurface(*program, red, -60.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        if (!alphaTested)
            setUnitAlpha(surface);
        osg::ref_ptr<osg::Node> chunk = makeBornChunk(scene, surface);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        advanceFadeFrames(*scene.mScene, 0.15f);
        const SampledFrame half = renderSampled(value, scene, *root, *view, 1, targets, samples, nullptr, prepass);
        advanceFadeFrames(*scene.mScene, 1.f);
        const SampledFrame whole = renderSampled(value, scene, *root, *view, 2, targets, samples, nullptr, prepass);
        dropTargets(value, targets);

        // Two tiles wide, four tall, inside the quad.
        float sum = 0.f;
        std::size_t between = 0;
        std::size_t pixels = 0;
        for (std::size_t row = 8; row < 24; ++row)
            for (std::size_t column = 24; column < 32; ++column)
            {
                const int full = redAt(whole, column, row);
                ASSERT_GT(full, 64) << column << ',' << row;
                const float share = static_cast<float>(redAt(half, column, row)) / static_cast<float>(full);
                sum += share;
                if (share > 0.2f && share < 0.8f)
                    ++between;
                ++pixels;
            }
        EXPECT_NEAR(sum / static_cast<float>(pixels), 0.5f, 0.1f);
        // Prepassed samples share a pixel; colour dithers whole pixels.
        if (samples == VK_SAMPLE_COUNT_1_BIT || !prepass)
            EXPECT_EQ(between, 0u);
        else
            EXPECT_EQ(between, pixels);
    }

    TEST_F(MWRenderGpuSceneVk, fades_statics_by_sample_coverage)
    {
        checkStaticFade(VK_SAMPLE_COUNT_4_BIT, false);
    }

    TEST_F(MWRenderGpuSceneVk, fades_alpha_tested_statics_by_sample_coverage)
    {
        checkStaticFade(VK_SAMPLE_COUNT_4_BIT, true);
    }

    TEST_F(MWRenderGpuSceneVk, dithers_fading_statics_at_one_sample)
    {
        checkStaticFade(VK_SAMPLE_COUNT_1_BIT, false);
    }

    TEST_F(MWRenderGpuSceneVk, fades_statics_without_the_prepass)
    {
        checkStaticFade(VK_SAMPLE_COUNT_1_BIT, false, false);
        checkStaticFade(VK_SAMPLE_COUNT_1_BIT, true, false);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_an_alpha_hole_in_a_multisampled_pyramid)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, true);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> solid = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        osg::ref_ptr<osg::Texture2D> clear = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 0 }));
        std::array<TransparencySurface, 3> surfaces{
            makeCoverageSurface(*program, solid, -72.f, true),
            makeCoverageSurface(*program, clear, 16.f, true),
            makeCoverageSurface(*program, solid, 16.f, true),
        };
        // The clear quad stands in front of the right one.
        const std::array<float, 3> depths{ -40.f, -10.f, -40.f };
        for (std::size_t index = 0; index < surfaces.size(); ++index)
        {
            auto& vertices = *static_cast<osg::Vec3Array*>(surfaces[index].mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                vertex.z() = depths[index];
            vertices.dirty();
            surfaces[index].mGeometry->dirtyBound();
        }
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface& surface : surfaces)
            captured->addChild(surface.mRoot);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*captured, GpuProducer::Animation);
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        const SampledTargets sampled = makeSampledTargets(value, targets, VK_SAMPLE_COUNT_4_BIT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        scene.mScene->setPrepassCamera(view->getCamera());
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        value.mRing->begin(1);
        scene.mScene->recordFrame(1, 1);
        Clockwork::DrawPass pass = makeMainPass(targets);
        pass.mPhase = Clockwork::DrawPhase::Prepass;
        const Vulkan::ImageHandle* const prepassColour
            = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 ? &sampled.mColour : nullptr;
        Clockwork::drawPrepass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, sampled.mDepth,
            { sTransparencyWidth, sTransparencyHeight }, pass, true, prepassColour);
        ASSERT_TRUE(scene.mScene->buildPyramid(sampled.mDepth));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const Vulkan::ImageHandle& pyramid = GpuSceneVkFixture::device(*scene.mScene).mPyramid;
        const std::vector<std::byte> level
            = readLevel(value, 0, pyramid, 0, pyramid.mWidth * pyramid.mHeight * 4, VK_IMAGE_ASPECT_COLOR_BIT);
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);

        const auto texel = [&](float x) {
            const auto column = static_cast<std::size_t>((x + 100.f) / 200.f * static_cast<float>(pyramid.mWidth));
            float result = 0.f;
            const std::size_t row = pyramid.mHeight / 2;
            std::memcpy(&result, level.data() + (row * pyramid.mWidth + column) * 4, sizeof(result));
            return result;
        };
        // The hole keeps the far quad's depth.
        EXPECT_GT(texel(-60.f), 0.f);
        EXPECT_FLOAT_EQ(texel(28.f), texel(-60.f));
    }

    TEST_F(MWRenderGpuSceneVk, tests_alpha_by_discard_at_one_sample)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> coverage = makeCoverageProgram(scene, true);
        osg::ref_ptr<osg::Program> discard = makeCoverageProgram(scene, false);
        ASSERT_NE(coverage, nullptr);
        ASSERT_NE(discard, nullptr);
        osg::ref_ptr<osg::Texture2D> checker = makeTexture(
            makePixels(2, 2, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 255 }));
        TransparencySurface covered = makeCoverageSurface(*coverage, checker, -60.f, true);
        // 44 pixels to the right of the first.
        TransparencySurface tested = makeCoverageSurface(*discard, checker, -60.f + 44.f * 200.f / 112.f, false);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(covered.mRoot);
        captured->addChild(tested.mRoot);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*captured, GpuProducer::Animation);
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        const SampledFrame single = renderSampled(value, scene, *root, *view, 1, targets, VK_SAMPLE_COUNT_1_BIT);
        dropTargets(value, targets);

        // Both quads keep the same texels.
        std::size_t holes = 0;
        for (std::size_t row = 4; row < 28; ++row)
            for (std::size_t column = 19; column < 31; ++column)
            {
                EXPECT_EQ(redAt(single, column, row), redAt(single, column + 44, row)) << column << ',' << row;
                if (redAt(single, column, row) == 0)
                    ++holes;
            }
        EXPECT_GT(holes, 40u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_first_person_at_the_main_count)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface world = makeColdSurface(*program, -60.f, 0.75f);
        TransparencySurface arms = makeLeaningSurface(*program);
        setTransparency(*arms.mGeometry->getOrCreateStateSet(), 0.25f, 1.f, osg::StateAttribute::ON);
        for (const auto& [surface, z] : { std::pair(&world, 0.f), std::pair(&arms, -50.f) })
        {
            auto& vertices = *static_cast<osg::Vec3Array*>(surface->mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
            {
                vertex.z() = z;
                if (surface == &world)
                    vertex.x() = vertex.x() < -50.f ? -100.f : 100.f;
            }
            vertices.dirty();
            surface->mGeometry->dirtyBound();
        }
        // The arms lie behind the world and still win.
        arms.mGeometry->getOrCreateStateSet()->setRenderBinDetails(
            MWRender::RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(world.mRoot);
        captured->addChild(arms.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        SampledTargets sampled = makeSampledTargets(value, targets, VK_SAMPLE_COUNT_4_BIT);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = sTransparencyWidth;
        options.mHeight = sTransparencyHeight;
        options.mSamples = VK_SAMPLE_COUNT_4_BIT;
        const Vulkan::ImageHandle armsDepth = Vulkan::createTarget(*value.mDevice, options, "first person test");
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        scene.mScene->setPrepassCamera(view->getCamera());
        value.mRing->begin(1);
        scene.mScene->recordFrame(1, 1);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::MainSamples drawn = sampled.samples();
        drawn.mResolveColours = false;
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        const Clockwork::DrawPass pass = makeMainPass(targets);
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sTransparencyWidth, sTransparencyHeight }, clear, pass, false, false,
            nullptr, nullptr, &drawn);
        Clockwork::drawFirstPerson(value.mDevice->commands(), commands, *scene.mScene, targets.mColour, armsDepth,
            { sTransparencyWidth, sTransparencyHeight }, pass, nullptr, &drawn);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        RenderedScene rendered;
        rendered.mPixels = readLevel(value, 0, targets.mColour, 0, sTransparencyWidth * sTransparencyHeight * 4,
            VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        Vulkan::destroyTarget(*value.mDevice, armsDepth);
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);

        EXPECT_TRUE(scene.mScene->drawsFirstPerson());
        expectAlpha(rendered, 40, 16, 0.25f);
        expectAlpha(rendered, 100, 16, 0.75f);
        // The arms' leaning edge resolves between the two.
        std::size_t intermediate = 0;
        for (std::size_t row = 0; row < sTransparencyHeight; ++row)
            for (std::size_t column = 0; column < sTransparencyWidth; ++column)
            {
                const int alpha = std::to_integer<int>(rendered.mPixels[(row * sTransparencyWidth + column) * 4 + 3]);
                if (alpha > 72 && alpha < 185)
                    ++intermediate;
            }
        EXPECT_GT(intermediate, 20u);
        for (const Clockwork::PipelineKey& key : scene.mScene->pipelines()->keys())
            EXPECT_EQ(key.mSamples, VK_SAMPLE_COUNT_4_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, skips_the_opaque_resolve_nothing_reads)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeLeaningSurface(*program);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        unsigned int frame = 1;
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            const SampledFrame split = renderSampled(value, scene, *root, *view, frame++, targets, samples);
            const SampledFrame single
                = renderSampled(value, scene, *root, *view, frame++, targets, samples, nullptr, false, false);

            // One scope draws the same picture.
            EXPECT_EQ(single.mColour, split.mColour) << samples;
            EXPECT_EQ(single.mDepth, split.mDepth) << samples;
            const std::size_t centre = std::size_t{ 16 } * sTransparencyWidth + 40;
            EXPECT_NE(floatAt(split.mOpaque, centre), sOpaqueMarker) << samples;
            EXPECT_EQ(floatAt(single.mOpaque, centre), sOpaqueMarker) << samples;
        }
        dropTargets(value, targets);
    }

    /// An opaque quad across most of the frame.
    TransparencySurface makeWideSurface(osg::Program& program, osg::Texture2D* texture, float z)
    {
        TransparencySurface result
            = makeSurface(program, texture, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = vertex.x() < 12.f ? -80.f : 80.f;
            vertex.z() = z;
        }
        vertices.dirty();
        result.mGeometry->dirtyBound();
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, blends_a_fading_actor_as_one_layer)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeCoverageProgram(scene, false, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> red = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 }));
        osg::ref_ptr<osg::Texture2D> blue = makeTexture(makePixels(1, 1, GL_RGBA, { 0, 0, 255, 255 }));
        osg::ref_ptr<osg::Texture2D> green = makeTexture(makePixels(1, 1, GL_RGBA, { 0, 255, 0, 255 }));
        // The actor's back part records first, behind its front.
        TransparencySurface back = makeWideSurface(*program, blue, -5.f);
        TransparencySurface front = makeWideSurface(*program, red, 0.f);
        TransparencySurface ground = makeWideSurface(*program, green, -10.f);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(back.mRoot);
        actor->addChild(front.mRoot);
        osg::Group* root = scene.mScene->getNode();
        scene.mScene->captureActor(*actor, *actor);
        scene.mScene->capture(*ground.mRoot, GpuProducer::Animation);
        root->addChild(actor);
        root->addChild(ground.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        unsigned int frame = 0;
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            for (const bool prepass : { false, true })
            {
                const auto render = [&](float fade) {
                    scene.mScene->setActorFade(*actor, fade);
                    return renderSampled(value, scene, *root, *view, ++frame, targets, samples, nullptr, prepass);
                };
                const SampledFrame whole = render(1.f);
                const SampledFrame gone = render(0.f);
                const SampledFrame half = render(0.5f);
                const SampledFrame again = render(1.f);
                for (std::size_t row = 4; row < 28; ++row)
                    for (std::size_t column = 12; column < 100; ++column)
                    {
                        const std::size_t at = row * sTransparencyWidth + column;
                        // Half the front over the ground; the back never shows.
                        for (std::size_t channel = 0; channel < 3; ++channel)
                        {
                            const int shown = std::to_integer<int>(whole.mColour[at * 4 + channel]);
                            const int hidden = std::to_integer<int>(gone.mColour[at * 4 + channel]);
                            EXPECT_NEAR(
                                std::to_integer<int>(half.mColour[at * 4 + channel]), (shown + hidden) / 2.f, 1.5f)
                                << samples << ' ' << prepass << ' ' << column << ',' << row << ',' << channel;
                        }
                        // The opaque depth never holds a fading actor.
                        EXPECT_EQ(floatAt(half.mOpaque, at), floatAt(gone.mOpaque, at)) << column << ',' << row;
                        EXPECT_EQ(floatAt(half.mDepth, at), floatAt(whole.mDepth, at)) << column << ',' << row;
                        EXPECT_NE(floatAt(gone.mDepth, at), floatAt(whole.mDepth, at)) << column << ',' << row;
                    }
                const std::size_t centre = (std::size_t{ 16 } * sTransparencyWidth + 40) * 4;
                EXPECT_GT(std::to_integer<int>(whole.mColour[centre]), 128);
                EXPECT_GT(std::to_integer<int>(gone.mColour[centre + 1]), 128);
                // A fade back at one leaves no trace.
                EXPECT_EQ(again.mColour, whole.mColour);
                EXPECT_EQ(again.mDepth, whole.mDepth);
            }
        dropTargets(value, targets);
    }
}
