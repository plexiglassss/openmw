#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/gpuscenematerial.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>

#include <components/nifosg/particle.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/BlendFunc>
#include <osg/ColorMask>
#include <osg/Depth>
#include <osg/Geode>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Program>
#include <osg/Uniform>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/SceneView>
#include <osgViewer/Viewer>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::uint32_t sWidth = 112;
    constexpr std::uint32_t sHeight = 32;

    using Colour = std::array<int, 3>;

    Clockwork::DrawPass makeLayerPass(const DepthTargets& targets)
    {
        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 1000.f;
        pass.mScene.mFogEnd = 2000.f;
        pass.mScene.mUnderwaterFogStart = 1000.f;
        pass.mScene.mUnderwaterFogEnd = 2000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        return pass;
    }

    /// Records before or after the read frame's main pass.
    using BeforePass = std::function<void(VkCommandBuffer)>;

    /// One main pass; the first frame finds the blend kinds.
    /// @param depth Takes the single-sample depth when set.
    std::vector<std::byte> renderLayers(Device& value, Scene& scene, osg::Node& root, osgUtil::SceneView& view,
        unsigned int first, const DepthTargets& targets, VkSampleCountFlagBits samples, bool layers,
        std::vector<std::byte>* depth = nullptr, const BeforePass& before = {}, const BeforePass& after = {},
        bool wireframe = false, bool readsDepth = false, unsigned int frames = 2, bool chunkSwaps = false,
        const Vulkan::ImageHandle* normals = nullptr, std::vector<std::byte>* normalPixels = nullptr,
        float waterHeight = 0.f, const std::function<void(unsigned int)>& culled = {})
    {
        std::vector<std::byte> result;
        for (unsigned int frame = first; frame < first + frames; ++frame)
        {
            cullFrame(root, view, frame);
            scene.mScene->sealFrame(frame);
            scene.mScene->setPrepassCamera(view.getCamera());
            if (culled)
                culled(frame);
            const std::size_t slot = frame % Vulkan::sFramesInFlight;
            value.mRing->begin(slot);
            const VkExtent2D size{ targets.mColour.mWidth, targets.mColour.mHeight };
            scene.mScene->setLayers(layers, size.width, size.height, samples);
            scene.mScene->recordFrame(frame, slot);
            if (chunkSwaps)
                GpuSceneVkFixture::holdChunkSwaps(*scene.mScene, frame);
            const VkCommandBuffer commands = value.mRing->commands();
            SampledTargets sampled;
            if (samples != VK_SAMPLE_COUNT_1_BIT)
                sampled = makeSampledTargets(value, targets, samples);
            const Clockwork::MainSamples drawn = sampled.samples(true);
            VkClearColorValue clear{};
            clear.float32[3] = 1.f;
            if (before && frame == first + 1)
                before(commands);
            Clockwork::DrawPass pass = makeLayerPass(targets);
            pass.mScene.mWireframe = wireframe;
            pass.mScene.mWaterHeight = waterHeight;
            pass.mScene.mPipelines = scene.mPipelines;
            Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
                targets.mDepth, targets.mOpaque, size, clear, pass, false, false, nullptr, normals,
                samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr, nullptr, readsDepth);
            if (after && frame == first + 1)
                after(commands);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            const std::uint32_t texel = targets.mColour.mFormat == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
            result = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0,
                sWidth * sHeight * texel, VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            if (depth != nullptr)
                *depth = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mDepth, 0, sWidth * sHeight * 4,
                    VK_IMAGE_ASPECT_DEPTH_BIT, 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            if (normals != nullptr && normalPixels != nullptr)
                *normalPixels = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, *normals, 0,
                    sWidth * sHeight * 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            dropSampledTargets(value, sampled);
        }
        return result;
    }

    Colour colourAt(const std::vector<std::byte>& pixels, std::size_t column, std::size_t row)
    {
        const std::size_t at = (row * sWidth + column) * 4;
        return { std::to_integer<int>(pixels[at]), std::to_integer<int>(pixels[at + 1]),
            std::to_integer<int>(pixels[at + 2]) };
    }

    int distance(const Colour& left, const Colour& right)
    {
        int result = 0;
        for (std::size_t channel = 0; channel < left.size(); ++channel)
            result = std::max(result, std::abs(left[channel] - right[channel]));
        return result;
    }

    // The scene's float colour, which no blend clamps.
    DepthTargets makeFloatTargets(Device& value)
    {
        DepthTargets result = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::destroyTarget(*value.mDevice, result.mColour);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sWidth;
        options.mHeight = sHeight;
        result.mColour = Vulkan::createTarget(*value.mDevice, options, "layer test float colour");
        return result;
    }

    // Half floats as the eight bit view colourAt reads.
    std::vector<std::byte> roundColour(const std::vector<std::byte>& halves)
    {
        std::vector<std::byte> result(halves.size() / 2);
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            std::uint16_t half = 0;
            std::memcpy(&half, halves.data() + index * 2, sizeof(half));
            const int exponent = (half >> 10) & 0x1f;
            const float magnitude = exponent == 0
                ? std::ldexp(static_cast<float>(half & 0x3ff), -24)
                : std::ldexp(static_cast<float>((half & 0x3ff) | 0x400), exponent - 25);
            const float value = (half & 0x8000) != 0 ? 0.f : std::min(magnitude, 1.f);
            result[index] = static_cast<std::byte>(std::lround(value * 255.f));
        }
        return result;
    }

    /// @param depth View z over x and y.
    TransparencySurface makeLayer(osg::Program& program, const osg::Vec4f& colour, float halfWidth, float halfHeight,
        const std::function<float(float, float)>& depth, bool blended = true, bool writesDepth = false,
        GLenum destination = GL_ONE_MINUS_SRC_ALPHA)
    {
        TransparencySurface result = makeColdSurface(program, 0.f, colour.a());
        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = vertex.x() < 12.f ? -halfWidth : halfWidth;
            vertex.y() = vertex.y() < 0.f ? -halfHeight : halfHeight;
            vertex.z() = depth(vertex.x(), vertex.y());
        }
        vertices.dirty();
        result.mGeometry->dirtyBound();
        osg::StateSet* state = result.mGeometry->getOrCreateStateSet();
        auto* material = dynamic_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
        material->setDiffuse({ 0.f, 0.f, 0.f, colour.a() });
        material->setAmbient({ 0.f, 0.f, 0.f, 1.f });
        material->setEmission({ colour.r(), colour.g(), colour.b(), 1.f });
        if (!blended)
            return result;
        state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, destination), osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, writesDepth), osg::StateAttribute::ON);
        state->setRenderBinDetails(MWRender::RenderBin_DepthSorted, "DepthSortedBin");
        return result;
    }

    struct LayerScene
    {
        Scene mScene;
        osg::ref_ptr<osgUtil::SceneView> mView;
        std::vector<TransparencySurface> mSurfaces;
        unsigned int mFrame = 1;
        bool mWireframe = false;
        bool mReadsDepth = false;
        bool mChunkSwaps = false;
        /// Runs between the cull and the recording.
        std::function<void(unsigned int)> mCulled;

        explicit LayerScene(Device& value, const Shader::ShaderManager::DefineMap& extra = {})
            : mScene(value, extra)
        {
        }

        void add(TransparencySurface surface)
        {
            mScene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
            mScene.mScene->getNode()->addChild(surface.mRoot);
            mSurfaces.push_back(std::move(surface));
        }

        /// True when the last frame stored a bucket as layers.
        bool stores()
        {
            const std::vector<std::uint16_t>& kinds = GpuSceneVkFixture::device(*mScene.mScene).mLayerable;
            return std::any_of(kinds.begin(), kinds.end(), [](std::uint16_t kind) { return kind != 0; });
        }

        std::vector<std::byte> render(Device& value, const DepthTargets& targets, bool layers,
            VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, std::vector<std::byte>* depth = nullptr,
            const BeforePass& before = {}, const BeforePass& after = {})
        {
            if (mView == nullptr)
                mView = makeDepthView(*mScene.mScene->getNode());
            mFrame += 2;
            return renderLayers(value, mScene, *mScene.mScene->getNode(), *mView, mFrame - 2, targets, samples, layers,
                depth, before, after, mWireframe, mReadsDepth, 2, mChunkSwaps, nullptr, nullptr, 0.f, mCulled);
        }
    };

    bool layersSupported(Device& value)
    {
        const Vulkan::VulkanCaps& caps = value.mDevice->caps();
        return caps.mLayerAtomics && caps.mPixelInterlock;
    }

    osg::ref_ptr<SceneUtil::PositionAttitudeTransform> makeLayerActor(const TransparencySurface& surface)
    {
        osg::ref_ptr<osg::Vec3Array> normals
            = new osg::Vec3Array(surface.mGeometry->getVertexArray()->getNumElements());
        std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
        surface.mGeometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setName("rig");
        rig->setSourceGeometry(surface.mGeometry);
        rig->setStateSet(surface.mGeometry->getStateSet());
        SceneUtil::RigGeometry::BoneInfo info;
        info.mName = "bone";
        info.mInvBindMatrix.makeIdentity();
        info.mBoundSphere = surface.mGeometry->getBound();
        rig->setBoneInfo({ info });
        rig->setInfluences(std::vector<SceneUtil::RigGeometry::BoneWeights>(
            surface.mGeometry->getVertexArray()->getNumElements(), { { 0, 1.f } }));
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        skeleton->addChild(rig);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        return actor;
    }

    TEST_F(MWRenderGpuSceneVk, draws_layered_wireframe_edges)
    {
        Device& value = shared();
        if (!layersSupported(value) || !value.mDevice->caps().mFillModeNonSolid)
            GTEST_SKIP() << "No layered wireframe support";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
        ASSERT_NE(program, nullptr);
        scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }));
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            if ((value.mDevice->caps().mSampleCounts & samples) == 0)
                continue;
            SCOPED_TRACE(samples);
            scene.mWireframe = false;
            const auto filled = scene.render(value, targets, true, samples);
            ASSERT_TRUE(scene.stores());
            scene.mWireframe = true;
            const auto edges = scene.render(value, targets, true, samples);
            ASSERT_EQ(edges.size(), filled.size());
            unsigned int filledPixels = 0;
            unsigned int edgePixels = 0;
            for (std::size_t index = 0; index < edges.size(); index += 4)
            {
                filledPixels += std::to_integer<unsigned int>(filled[index]) > 0;
                edgePixels += std::to_integer<unsigned int>(edges[index]) > 0;
            }
            EXPECT_GT(edgePixels, 20u);
            EXPECT_GT(filledPixels, edgePixels * 3);
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, recycles_layer_routes)
    {
        Device& value = shared();
        if (!layersSupported(value) || (value.mDevice->caps().mStencilSampleCounts & VK_SAMPLE_COUNT_1_BIT) == 0)
            GTEST_SKIP() << "No stencil layers support";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT_S8_UINT);
        for (const bool dynamic : { false, true })
        {
            SCOPED_TRACE(dynamic);
            LayerScene scene(value);
            auto program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            osg::Group& root = *scene.mScene.mScene->getNode();
            auto view = makeDepthView(root);
            Clockwork::PassProfile profile;
            profile.mColourFormat = targets.mColour.mFormat;
            profile.mDepthFormat = targets.mDepth.mFormat;
            scene.mScene.mScene->setPassProfile(profile);
            unsigned int frame = 1;
            const auto render = [&] {
                GpuSceneVkFixture::update(*scene.mScene.mScene, frame);
                return renderLayers(value, scene.mScene, root, *view, frame++, targets, VK_SAMPLE_COUNT_1_BIT, true,
                    nullptr, {}, {}, false, false, 1);
            };
            GpuScene::Id reused = GpuScene::sInvalid;
            // Both directions and another eligible material reuse the slot.
            for (const bool stencil : { false, true, false, false })
            {
                SCOPED_TRACE(stencil);
                auto surface
                    = makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; });
                surface.mGeometry->getOrCreateStateSet()->setMode(
                    GL_STENCIL_TEST, stencil ? osg::StateAttribute::ON : osg::StateAttribute::OFF);
                const auto materials = collectMaterials(*surface.mRoot, scene.mScene.mShaders,
                    scene.mScene.mScene->getMaterialMode(), true, false, {}, true);
                ASSERT_EQ(materials.size(), 1u);
                ASSERT_TRUE(scene.mScene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
                auto& table = *scene.mScene.mScene->pipelines();
                ASSERT_TRUE(table.waitDone(std::chrono::seconds(60)));
                const auto queued = table.progress().mQueued;
                const auto misses = Clockwork::CompileScope::misses();
                const bool first = reused == GpuScene::sInvalid;
                std::unique_ptr<const GpuTemplate> extracted;
                osg::ref_ptr<osg::Node> node;
                if (dynamic)
                {
                    scene.mScene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
                    node = surface.mRoot;
                }
                else
                {
                    extracted = scene.mScene.mScene->extract(*surface.mRoot, ~0u, false);
                    ASSERT_NE(extracted, nullptr);
                    std::vector<GpuSceneVkFixture::SceneInstance> instances;
                    scene.mScene.mScene->appendInstances(
                        *extracted, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
                    ASSERT_EQ(instances.size(), 1u);
                    node = scene.mScene.mScene->createChunk(
                        std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
                    ASSERT_NE(node, nullptr);
                }
                root.addChild(node);
                {
                    Clockwork::CompileScope gameplay(first);
                    const auto pixels = render();
                    const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene.mScene);
                    const auto active = std::find_if(
                        buckets.begin(), buckets.end(), [](const auto& bucket) { return !bucket.mFree; });
                    ASSERT_NE(active, buckets.end());
                    const auto id = static_cast<GpuScene::Id>(active - buckets.begin());
                    if (first)
                        reused = id;
                    ASSERT_EQ(id, reused);
                    EXPECT_FALSE(scene.stores());
                    EXPECT_LE(distance(colourAt(pixels, 56, 16), Colour{ 128, 0, 0 }), 1);
                    const auto next = render();
                    EXPECT_EQ(scene.stores(), !stencil);
                    EXPECT_LE(distance(colourAt(next, 56, 16), Colour{ 128, 0, 0 }), 1);
                }
                EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
                if (!first)
                {
                    EXPECT_EQ(table.progress().mQueued, queued);
                }
                ASSERT_TRUE(root.removeChild(node));
                node = nullptr;
                surface = {};
                extracted.reset();
                for (unsigned int idle = 0; idle < 12; ++idle)
                    render();
                ASSERT_GT(GpuSceneVkFixture::freeBuckets(*scene.mScene.mScene), 0u);
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_spell_transparency)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No layers support";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        scene.render(value, targets, true);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["alphaFunc"] = "516";
        object.mDefines["adjustCoverage"] = "1";
        object.mDefines["alphaToCoverage"] = "0";
        auto program = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        auto surface = makeLayer(
            *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, false);
        setUnitAlpha(surface);
        osg::StateSet& state = *surface.mGeometry->getOrCreateStateSet();
        state.removeMode(GL_BLEND);
        state.removeUniform("alpha");
        state.removeUniform("actorFade");
        state.setTextureAttributeAndModes(
            0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 })), osg::StateAttribute::ON);
        state.addUniform(new osg::Uniform("diffuseMap", 0));
        state.setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.25f), osg::StateAttribute::ON);
        state.getUniform("alphaRef")->set(0.25f);
        state.setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false), osg::StateAttribute::ON);
        osg::StateSet& parent = *surface.mRoot->getOrCreateStateSet();
        setTransparency(parent, 1.f, 1.f, osg::StateAttribute::ON);
        Clockwork::PassProfile profile;
        profile.mColourFormat = targets.mColour.mFormat;
        profile.mDepthFormat = targets.mDepth.mFormat;
        scene.mScene.mScene->setPassProfile(profile);
        scene.mScene.mScene->prepareComposites();
        const auto materials = collectMaterials(
            *surface.mRoot, scene.mScene.mShaders, scene.mScene.mScene->getMaterialMode(), true, false, {}, true);
        ASSERT_EQ(materials.size(), 1u);
        ASSERT_TRUE(scene.mScene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        auto& table = *scene.mScene.mScene->pipelines();
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(60)));
        const auto queued = table.progress().mQueued;
        const auto misses = Clockwork::CompileScope::misses();
        // Spell alpha enables ordinary blending above the model.
        parent.setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
        parent.setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        parent.setRenderBinMode(osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        setTransparency(parent, 0.5f, 1.f, osg::StateAttribute::ON);
        scene.add(std::move(surface));
        EXPECT_NO_THROW({
            Clockwork::CompileScope gameplay(false);
            const auto pixels = scene.render(value, targets, true);
            EXPECT_TRUE(scene.stores());
            EXPECT_LE(distance(colourAt(pixels, 56, 16), Colour{ 128, 0, 0 }), 1);
        });
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, separates_actor_fade_phases)
    {
        Device& value = shared();
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool reverse : { false, true })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            std::array<osg::ref_ptr<SceneUtil::PositionAttitudeTransform>, 2> actors;
            for (const unsigned int index : { 0u, 1u })
            {
                const unsigned int kind = reverse ? 1 - index : index;
                const bool blended = kind != 0;
                auto body = makeLayer(
                    *program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; }, blended, true);
                osg::StateSet& state = *body.mGeometry->getOrCreateStateSet();
                state.setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
                state.setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, true));
                state.setMode(GL_BLEND, blended ? osg::StateAttribute::ON : osg::StateAttribute::OFF);
                state.setRenderBinDetails(MWRender::RenderBin_DepthSorted, "DepthSortedBin");
                actors[kind] = makeLayerActor(body);
                scene.mScene.mScene->captureActor(*actors[kind], *actors[kind]);
                scene.mScene.mScene->getNode()->addChild(actors[kind]);
                scene.mScene.mScene->setActorFade(*actors[kind], 0.5f);
            }
            for (const bool layers : { false, true })
                for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
                    for (const unsigned int shown : { 0u, 1u })
                    {
                        SCOPED_TRACE(testing::Message() << reverse << ',' << layers << ',' << samples << ',' << shown);
                        actors[shown]->setPosition(osg::Vec3f());
                        actors[1 - shown]->setPosition(osg::Vec3f(100.f, 0.f, 0.f));
                        const auto frame = scene.render(value, targets, layers, samples);
                        EXPECT_LE(distance(colourAt(frame, 56, 16), Colour{ shown == 0 ? 128 : 64, 0, 0 }), 2);
                    }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, fades_opaque_textures_consistently)
    {
        Device& value = shared();

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        struct Surface
        {
            bool mBlended;
            bool mCutout;
            unsigned char mAlpha;
        };
        for (const Surface surface :
            { Surface{ false, false, 0 }, Surface{ true, false, 128 }, Surface{ false, true, 0 } })
        {
            SCOPED_TRACE(testing::Message() << surface.mBlended << ',' << surface.mCutout);
            LayerScene scene(value);
            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
            object.mDefines["diffuseMap"] = "1";
            object.mDefines["alphaFunc"] = surface.mCutout ? "516" : "519";
            object.mDefines["alphaToCoverage"] = "0";
            object.mDefines["disableNormals"] = "1";
            object.mDefines["softParticles"] = "0";
            object.mDefines["useTreeAnim"] = "0";
            const auto program
                = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
            ASSERT_NE(program, nullptr);
            auto body = makeLayer(
                *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, surface.mBlended, true);
            osg::StateSet* state = body.mGeometry->getOrCreateStateSet();
            state->setTextureAttributeAndModes(
                0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, surface.mAlpha })), osg::StateAttribute::ON);
            state->addUniform(new osg::Uniform("diffuseMap", 0));
            if (surface.mCutout)
            {
                state->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.5f), osg::StateAttribute::ON);
                state->getUniform("alphaRef")->set(0.5f);
            }
            auto actor = makeLayerActor(body);
            scene.mScene.mScene->captureActor(*actor, *actor);
            scene.mScene.mScene->getNode()->addChild(actor);
            scene.add(makeLayer(
                *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                const auto render = [&](float fade) {
                    scene.mScene.mScene->setActorFade(*actor, fade);
                    return scene.render(value, targets, false, samples);
                };
                const auto whole = render(1.f);
                const auto gone = render(0.f);
                for (const float fade : { 0.5f, 0.26591289f, 0.49414819f })
                {
                    const auto faded = render(fade);
                    for (const std::size_t column : { 42u, 56u, 70u })
                    {
                        const Colour shown = colourAt(whole, column, 16);
                        const Colour hidden = colourAt(gone, column, 16);
                        const Colour partial = colourAt(faded, column, 16);
                        const int red = surface.mCutout ? 0 : surface.mBlended ? surface.mAlpha : 255;
                        EXPECT_LE(distance(shown, Colour{ red, 255 - red, 0 }), 2);
                        EXPECT_LE(distance(hidden, Colour{ 0, 255, 0 }), 2);
                        for (std::size_t channel = 0; channel < 3; ++channel)
                            EXPECT_NEAR(partial[channel], shown[channel] * fade + hidden[channel] * (1.f - fade), 2)
                                << samples << ' ' << fade << ' ' << column << ',' << channel;
                    }
                }
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, fades_blended_actor_parts)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const float partAlpha : { 1.f, 0.999f, 254.f / 255.f, 0.5f })
            for (const float partDepth : { -5.f, -15.f })
                for (const float paneAlpha : { 0.f, 0.25f })
                {
                    if (paneAlpha != 0.f && partAlpha != 0.5f)
                        continue;
                    LayerScene scene(value);
                    osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                    ASSERT_NE(program, nullptr);
                    auto actor = makeLayerActor(makeLayer(
                        *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, false));
                    const auto part = makeLayer(
                        *program, { 0.f, 0.f, 1.f, partAlpha }, 4.f, 4.f,
                        [partDepth](float, float) { return partDepth; }, true, true);
                    actor->addChild(part.mRoot);
                    scene.mScene.mScene->captureActor(*actor, *actor);
                    scene.mScene.mScene->getNode()->addChild(actor);
                    scene.add(makeLayer(
                        *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
                    if (paneAlpha != 0.f)
                        scene.add(makeLayer(
                            *program, { 1.f, 1.f, 0.f, paneAlpha }, 6.f, 6.f, [](float, float) { return -7.f; }, true));
                    for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
                        for (const bool layers : { false, true })
                        {
                            SCOPED_TRACE(testing::Message() << partAlpha << ' ' << partDepth << ' ' << paneAlpha << ' '
                                                            << samples << ' ' << layers);
                            const auto render = [&](float fade) {
                                scene.mScene.mScene->setActorFade(*actor, fade);
                                return scene.render(value, targets, layers, samples);
                            };
                            const auto whole = render(1.f);
                            const auto gone = render(0.f);
                            const auto half = render(0.5f);
                            // A whole actor's parts draw sorted; fading parts store layers.
                            const bool interleaved = paneAlpha != 0.f && partDepth > -10.f;
                            // The sorted part hides stored panes behind it.
                            const float paneShown = interleaved && layers ? 0.f : paneAlpha;
                            for (const std::size_t column : { 42u, 56u, 70u })
                            {
                                const Colour shown = colourAt(whole, column, 16);
                                const Colour hidden = colourAt(gone, column, 16);
                                const Colour partial = colourAt(half, column, 16);
                                const float frontAlpha = partDepth > -10.f ? partAlpha : 0.f;
                                const Colour expectedShown{ static_cast<int>(std::lround(255.f * (1.f - frontAlpha))),
                                    static_cast<int>(std::lround(255.f * paneShown * (1.f - frontAlpha))),
                                    static_cast<int>(std::lround(255.f * frontAlpha)) };
                                const Colour expectedHidden{ static_cast<int>(std::lround(255.f * paneAlpha)), 255, 0 };
                                for (std::size_t channel = 0; channel < 3; ++channel)
                                {
                                    EXPECT_NEAR(shown[channel], expectedShown[channel], 2) << column << ',' << channel;
                                    EXPECT_NEAR(hidden[channel], expectedHidden[channel], 2)
                                        << column << ',' << channel;
                                    if (!interleaved)
                                    {
                                        EXPECT_NEAR(partial[channel], (shown[channel] + hidden[channel]) * 0.5f, 2)
                                            << column << ',' << channel;
                                    }
                                }
                            }
                        }
                }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, fades_stacked_actor_parts)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        const osg::Vec4f pane{ 1.f, 1.f, 0.f, 0.25f };
        // Part alphas near to far, in front of the body.
        const std::vector<std::vector<float>> stacks{ { 0.5f, 0.5f }, { 0.75f, 0.4f, 0.5f } };
        // Without a pane the actor is its bin's only layer.
        const std::array<std::optional<float>, 5> panes{ std::nullopt, -3.f, -5.f, -9.f, -15.f };
        for (const std::vector<float>& alphas : stacks)
            for (const std::optional<float> paneDepth : panes)
            {
                LayerScene scene(value);
                osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                ASSERT_NE(program, nullptr);
                std::vector<std::pair<float, osg::Vec4f>> own{ { -10.f, { 1.f, 0.f, 0.f, 1.f } } };
                auto actor = makeLayerActor(makeLayer(
                    *program, own[0].second, 8.f, 8.f, [](float, float) { return -10.f; }, false));
                for (std::size_t i = 0; i < alphas.size(); ++i)
                {
                    own.emplace_back(-4.f - 2.f * static_cast<float>(i), osg::Vec4f(0.f, 0.f, 1.f, alphas[i]));
                    const float depth = own.back().first;
                    actor->addChild(makeLayer(
                        *program, own.back().second, 4.f, 4.f, [depth](float, float) { return depth; }, true, true)
                                        .mRoot);
                }
                scene.mScene.mScene->captureActor(*actor, *actor);
                scene.mScene.mScene->getNode()->addChild(actor);
                if (paneDepth.has_value())
                    scene.add(makeLayer(
                        *program, pane, 6.f, 6.f, [depth = *paneDepth](float, float) { return depth; }, true));
                scene.add(makeLayer(
                    *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
                // Whole parts draw sorted and hide stored panes behind them.
                const bool hides = paneDepth.has_value() && *paneDepth < own[1].first;
                const auto composite = [&](bool present) {
                    std::vector<std::pair<float, osg::Vec4f>> layers{ { -20.f, { 0.f, 1.f, 0.f, 1.f } } };
                    if (paneDepth.has_value() && !(present && hides))
                        layers.emplace_back(*paneDepth, pane);
                    if (present)
                        layers.insert(layers.end(), own.begin(), own.end());
                    std::sort(layers.begin(), layers.end(),
                        [](const auto& left, const auto& right) { return left.first > right.first; });
                    osg::Vec3f colour;
                    float through = 1.f;
                    for (const auto& [depth, layer] : layers)
                    {
                        colour += osg::Vec3f(layer.r(), layer.g(), layer.b()) * layer.a() * through;
                        through *= 1.f - layer.a();
                    }
                    return Colour{ static_cast<int>(std::lround(255.f * colour.x())),
                        static_cast<int>(std::lround(255.f * colour.y())),
                        static_cast<int>(std::lround(255.f * colour.z())) };
                };
                for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
                {
                    SCOPED_TRACE(
                        testing::Message() << alphas.size() << ' ' << paneDepth.value_or(0.f) << ' ' << samples);
                    const auto render = [&](float fade) {
                        scene.mScene.mScene->setActorFade(*actor, fade);
                        return scene.render(value, targets, true, samples);
                    };
                    const auto whole = render(1.f);
                    const auto gone = render(0.f);
                    const auto half = render(0.5f);
                    for (const std::size_t column : { 42u, 56u, 70u })
                    {
                        const Colour shown = colourAt(whole, column, 16);
                        const Colour hidden = colourAt(gone, column, 16);
                        const Colour partial = colourAt(half, column, 16);
                        EXPECT_LE(distance(shown, composite(true)), 2) << column;
                        EXPECT_LE(distance(hidden, composite(false)), 2) << column;
                        if (hides)
                            continue;
                        for (std::size_t channel = 0; channel < 3; ++channel)
                            EXPECT_NEAR(partial[channel], (shown[channel] + hidden[channel]) * 0.5f, 2)
                                << column << ',' << channel;
                    }
                }
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, layers_behind_fading_actors)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const float slope : { 0.f, 0.2f })
            for (const bool layerable : { false, true })
                for (const float layerDepth : { -5.f, -15.f })
                    for (const bool layers : { false, true })
                    {
                        SCOPED_TRACE(
                            testing::Message() << slope << ' ' << layerable << ' ' << layerDepth << ' ' << layers);
                        LayerScene scene(value);
                        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                        ASSERT_NE(program, nullptr);
                        auto actor = makeLayerActor(makeLayer(
                            *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f,
                            [slope](float x, float) { return -10.f + slope * x; }, false));
                        actor->addChild(makeLayer(
                            *program, { 1.f, 1.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -12.f; }, false)
                                            .mRoot);
                        scene.mScene.mScene->captureActor(*actor, *actor);
                        scene.mScene.mScene->getNode()->addChild(actor);
                        const auto pane = makeLayer(*program, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f,
                            [layerDepth](float, float) { return layerDepth; });
                        if (!layerable)
                            pane.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                                new osg::ColorMask(true, false, true, true), osg::StateAttribute::ON);
                        scene.add(pane);
                        scene.add(makeLayer(
                            *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
                        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
                        {
                            std::array<std::vector<std::byte>, 3> depths;
                            const auto render = [&](float fade, std::vector<std::byte>& depth) {
                                scene.mScene.mScene->setActorFade(*actor, fade);
                                return scene.render(value, targets, layers, samples, &depth);
                            };
                            const auto whole = render(1.f, depths[0]);
                            const auto gone = render(0.f, depths[1]);
                            const auto half = render(0.5f, depths[2]);
                            EXPECT_EQ(scene.stores(), layers && layerable);
                            for (std::size_t at = 0; at < depths[0].size(); at += sizeof(float))
                            {
                                float shown, partial;
                                std::memcpy(&shown, depths[0].data() + at, sizeof(float));
                                std::memcpy(&partial, depths[2].data() + at, sizeof(float));
                                if (shown == partial)
                                    continue;
                                EXPECT_EQ(partial, shown) << "pixel " << at / sizeof(float) << " samples " << samples;
                                break;
                            }
                            for (const std::size_t column : { 42u, 56u, 70u })
                            {
                                const Colour shown = colourAt(whole, column, 16);
                                const Colour hidden = colourAt(gone, column, 16);
                                const Colour partial = colourAt(half, column, 16);
                                const Colour expected
                                    = layerDepth > -10.f ? Colour{ 128, 0, 128 } : Colour{ 255, 0, 0 };
                                EXPECT_LE(distance(shown, expected), 2);
                                EXPECT_LE(distance(hidden, Colour{ 0, layerable ? 128 : 255, 128 }), 2);
                                for (std::size_t channel = 0; channel < 3; ++channel)
                                    EXPECT_NEAR(partial[channel], (shown[channel] + hidden[channel]) * 0.5f, 2)
                                        << layerDepth << ' ' << samples << ' ' << column << ',' << channel;
                            }
                        }
                    }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_occluded_actor_edges)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
        ASSERT_NE(program, nullptr);
        auto actor = makeLayerActor(makeLayer(
            *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, false));
        scene.mScene.mScene->captureActor(*actor, *actor);
        scene.mScene.mScene->getNode()->addChild(actor);
        scene.add(makeLayer(*program, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return -15.f; }));
        scene.add(makeLayer(
            *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
        auto foreground = makeLayer(
            *program, { 1.f, 1.f, 1.f, 1.f }, 4.f, 4.f, [](float, float) { return -5.f; }, false);
        auto& vertices = *static_cast<osg::Vec3Array*>(foreground.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            if (vertex.x() < 0.f)
                vertex.x() = 0.07f + 0.4f * vertex.y();
        vertices.dirty();
        foreground.mGeometry->dirtyBound();
        scene.add(std::move(foreground));
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            SCOPED_TRACE(samples);
            const auto render = [&](float fade) {
                scene.mScene.mScene->setActorFade(*actor, fade);
                return scene.render(value, targets, true, samples);
            };
            const auto whole = render(1.f);
            const auto gone = render(0.f);
            const auto half = render(0.5f);
            EXPECT_TRUE(scene.stores());
            std::size_t visible = 0;
            std::size_t occluded = 0;
            std::size_t edges = 0;
            for (std::size_t row = 12; row <= 20; ++row)
                for (std::size_t column = 42; column <= 70; ++column)
                {
                    const Colour shown = colourAt(whole, column, row);
                    const Colour hidden = colourAt(gone, column, row);
                    const Colour partial = colourAt(half, column, row);
                    EXPECT_NEAR(shown[0], 255, 2);
                    EXPECT_NEAR(shown[1], shown[2], 2);
                    if (shown[1] <= 2)
                    {
                        ++visible;
                        EXPECT_LE(distance(hidden, Colour{ 0, 128, 128 }), 2);
                    }
                    else if (shown[1] >= 253)
                    {
                        ++occluded;
                        EXPECT_LE(distance(hidden, Colour{ 255, 255, 255 }), 2);
                    }
                    else
                        ++edges;
                    const float covered = shown[1] / 255.f;
                    const std::array<float, 3> absent{ 255.f * covered, 128.f + 127.f * covered,
                        128.f + 127.f * covered };
                    for (std::size_t channel = 0; channel < 3; ++channel)
                        EXPECT_NEAR(partial[channel], (shown[channel] + absent[channel]) * 0.5f, 2)
                            << column << ',' << row << ',' << channel;
                }
            EXPECT_GT(visible, 0);
            EXPECT_GT(occluded, 0);
            if (samples == VK_SAMPLE_COUNT_4_BIT)
            {
                EXPECT_GT(edges, 0);
            }
            actor->setPosition(osg::Vec3f(-14.f, 0.f, 0.f));
            const auto distantWhole = render(1.f);
            const auto distantHalf = render(0.5f);
            EXPECT_LE(distance(colourAt(distantWhole, 10, 16), Colour{ 255, 0, 0 }), 2);
            EXPECT_LE(distance(colourAt(distantHalf, 10, 16), Colour{ 128, 0, 0 }), 2);
            for (std::size_t row = 12; row <= 20; ++row)
                for (std::size_t column = 42; column <= 70; ++column)
                {
                    const Colour shown = colourAt(distantWhole, column, row);
                    const Colour partial = colourAt(distantHalf, column, row);
                    EXPECT_LE(distance(shown, colourAt(gone, column, row)), 2);
                    for (std::size_t channel = 0; channel < 3; ++channel)
                        EXPECT_NEAR(partial[channel], shown[channel], 2)
                            << "distant actor " << column << ',' << row << ',' << channel;
                }
            actor->setPosition(osg::Vec3f());
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, front_layers_cover_edges)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
        ASSERT_NE(program, nullptr);
        // Storm dust before a beam that partly hides a banner.
        scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 4.f, 4.f, [](float, float) { return -5.f; }));
        auto beam = makeLayer(
            *program, { 0.f, 0.f, 1.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, false);
        auto& vertices = *static_cast<osg::Vec3Array*>(beam.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            if (vertex.x() < 0.f)
                vertex.x() = 0.07f + 0.4f * vertex.y();
        vertices.dirty();
        beam.mGeometry->dirtyBound();
        scene.add(std::move(beam));
        scene.add(makeLayer(
            *program, { 0.f, 1.f, 0.f, 1.f }, 12.f, 12.f, [](float, float) { return -15.f; }, true, true));
        const std::vector<std::byte> frame = scene.render(value, targets, true, VK_SAMPLE_COUNT_4_BIT);
        EXPECT_TRUE(scene.stores());
        std::size_t edges = 0;
        for (std::size_t row = 12; row <= 20; ++row)
            for (std::size_t column = 42; column <= 70; ++column)
            {
                const Colour shown = colourAt(frame, column, row);
                // Every sample keeps half the dust's red.
                EXPECT_NEAR(shown[0], 128, 2) << column << ',' << row;
                EXPECT_NEAR(shown[1] + shown[2], 128, 3) << column << ',' << row;
                edges += shown[1] > 4 && shown[2] > 4;
            }
        EXPECT_GT(edges, 0u);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, fades_over_full_stacks)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
        ASSERT_NE(program, nullptr);
        // Storm layers fill every slot behind the actor.
        scene.add(makeLayer(
            *program, { 0.f, 1.f, 0.f, 1.f }, 12.f, 12.f, [](float, float) { return -20.f; }, false));
        scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 0.6f }, 11.f, 11.f, [](float, float) { return -19.f; }));
        for (int pane = 0; pane < 7; ++pane)
        {
            const float z = -18.f + static_cast<float>(pane);
            scene.add(makeLayer(*program, { 1.f, 1.f, 1.f, 0.1f }, 11.f, 11.f, [z](float, float) { return z; }));
        }
        auto actor = makeLayerActor(makeLayer(
            *program, { 0.f, 0.f, 1.f, 1.f }, 3.f, 4.f, [](float, float) { return -10.f; }, false));
        actor->setPosition(osg::Vec3f(2.f, 0.f, 0.f));
        scene.mScene.mScene->captureActor(*actor, *actor);
        scene.mScene.mScene->getNode()->addChild(actor);
        const auto render = [&](float fade) {
            scene.mScene.mScene->setActorFade(*actor, fade);
            return scene.render(value, targets, true, VK_SAMPLE_COUNT_4_BIT);
        };
        const auto whole = render(1.f);
        const auto gone = render(0.f);
        const auto again = render(0.f);
        EXPECT_TRUE(scene.stores());
        for (std::size_t row = 2; row < sHeight - 2; ++row)
            for (std::size_t column = 2; column < sWidth - 2; ++column)
            {
                // Triangle edges keep every sample whatever draws first.
                EXPECT_LE(distance(colourAt(again, column, row), colourAt(gone, column, row)), 3)
                    << "repeat " << column << ',' << row;
            }
        for (const float fade : { 0.05f, 0.5f })
        {
            const auto faded = render(fade);
            for (std::size_t row = 2; row < sHeight - 2; ++row)
                for (std::size_t column = 2; column < sWidth - 2; ++column)
                {
                    const Colour shown = colourAt(whole, column, row);
                    const Colour hidden = colourAt(gone, column, row);
                    const Colour partial = colourAt(faded, column, row);
                    for (std::size_t channel = 0; channel < 3; ++channel)
                        EXPECT_NEAR(partial[channel], shown[channel] * fade + hidden[channel] * (1.f - fade), 3)
                            << fade << ' ' << column << ',' << row << ',' << channel;
                }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, gathers_actors_after_water)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
        ASSERT_NE(program, nullptr);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["alphaFunc"] = "519";
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        const auto bodyProgram
            = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(bodyProgram, nullptr);
        auto body = makeLayer(
            *bodyProgram, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return 8.f; }, false);
        body.mGeometry->getOrCreateStateSet()->setTextureAttributeAndModes(
            0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 0 })), osg::StateAttribute::ON);
        body.mGeometry->getOrCreateStateSet()->addUniform(new osg::Uniform("diffuseMap", 0));
        auto actor = makeLayerActor(body);
        scene.mScene.mScene->captureActor(*actor, *actor);
        scene.mScene.mScene->getNode()->addChild(actor);
        scene.add(makeLayer(*program, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return 3.f; }));
        scene.add(makeLayer(
            *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -2.f; }, false));
        auto water = makeLayer(
            *program, { 1.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return 0.f; }, true);
        water.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
            new osg::ColorMask(true, false, true, true), osg::StateAttribute::ON);
        scene.mScene.mScene->setWaterSurface(water.mGeometry.get());
        scene.add(std::move(water));
        scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
        scene.mView->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -18.0));
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            const auto render = [&](float fade) {
                scene.mScene.mScene->setActorFade(*actor, fade);
                return scene.render(value, targets, true, samples);
            };
            const auto whole = render(1.f);
            const auto gone = render(0.f);
            const auto half = render(0.5f);
            EXPECT_TRUE(scene.stores());
            const auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
            ASSERT_TRUE(device.mLayerSplit);
            const auto& ordered = device.mOrderedItems[device.mTally.mMainView];
            const auto surface = std::find_if(ordered.begin(), ordered.end(),
                [](const auto& item) { return item.mSide == GpuSceneVkFixture::WaterSide::Surface; });
            ASSERT_NE(surface, ordered.end());
            std::vector<GpuSceneVkFixture::Range> ranges;
            GpuSceneVkFixture::ranges(
                *scene.mScene.mScene, device.mTally.mMainView, false, ranges, Clockwork::DrawPhase::AfterResolve);
            ASSERT_FALSE(ranges.empty());
            EXPECT_EQ(ranges.front().mBucket, surface->mBucket);
            EXPECT_EQ(ranges.front().mLayer, GpuSceneVkFixture::LayerRound::None);
            EXPECT_TRUE(std::any_of(ranges.begin(), ranges.end(), [](const auto& range) {
                return range.mFade == decltype(range.mFade)::Layer
                    && range.mLayer != GpuSceneVkFixture::LayerRound::None;
            }));
            for (const std::size_t column : { 42u, 56u, 70u })
            {
                EXPECT_LE(distance(colourAt(whole, column, 16), Colour{ 255, 0, 0 }), 2);
                EXPECT_LE(distance(colourAt(gone, column, 16), Colour{ 64, 128, 191 }), 2);
                EXPECT_LE(distance(colourAt(half, column, 16), Colour{ 160, 64, 96 }), 2)
                    << samples << ' ' << column << ' ' << testing::PrintToString(colourAt(half, column, 16));
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_unsupported_actor_blends)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool writesDepth : { false, true })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            auto actor = makeLayerActor(makeLayer(
                *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, false));
            scene.mScene.mScene->captureActor(*actor, *actor);
            scene.mScene.mScene->getNode()->addChild(actor);
            const auto pane = makeLayer(
                *program, { 0.f, 1.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return -5.f; }, true, writesDepth);
            pane.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                new osg::ColorMask(true, false, true, true), osg::StateAttribute::ON);
            scene.add(pane);
            scene.add(makeLayer(*program, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return -3.f; }));
            scene.add(makeLayer(
                *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -20.f; }, false));
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                const auto render = [&](float fade) {
                    scene.mScene.mScene->setActorFade(*actor, fade);
                    return scene.render(value, targets, true, samples);
                };
                const auto whole = render(1.f);
                const auto gone = render(0.f);
                const auto half = render(0.5f);
                EXPECT_TRUE(scene.stores());
                const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene.mScene);
                const auto& kinds = GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerKinds;
                bool excluded = false;
                for (std::size_t index = 0; index < buckets.size(); ++index)
                {
                    const auto* mask = dynamic_cast<const osg::ColorMask*>(
                        buckets[index].mStateSet->getAttribute(osg::StateAttribute::COLORMASK));
                    if (mask == nullptr || mask->getGreenMask())
                        continue;
                    ASSERT_LT(index, kinds.size());
                    EXPECT_EQ(kinds[index], 0);
                    excluded = true;
                }
                EXPECT_TRUE(excluded);
                for (const std::size_t column : { 42u, 56u, 70u })
                {
                    EXPECT_LE(distance(colourAt(whole, column, 16), Colour{ 64, 0, 191 }), 2);
                    EXPECT_LE(distance(colourAt(gone, column, 16), Colour{ 0, 128, 191 }), 2);
                    EXPECT_LE(distance(colourAt(half, column, 16), Colour{ 32, 64, 191 }), 2)
                        << writesDepth << ' ' << samples << ' ' << column;
                }
            }
        }
        dropTargets(value, targets);
    }

    const osg::Vec4f sRed{ 1.f, 0.f, 0.f, 0.5f };
    const osg::Vec4f sBlue{ 0.f, 0.f, 1.f, 0.5f };

    /// Red at z -10; blue tilts through it along x.
    void addCrossing(LayerScene& scene, osg::Program& program, bool redFirst, bool writesDepth = false)
    {
        const auto red = [&] {
            scene.add(makeLayer(
                program, sRed, 8.f, 8.f, [](float, float) { return -10.f; }, true, writesDepth));
        };
        const auto blue = [&] {
            scene.add(makeLayer(
                program, sBlue, 8.f, 6.f, [](float x, float) { return -10.f + 0.5f * x; }, true, writesDepth));
        };
        if (redFirst)
        {
            red();
            blue();
        }
        else
        {
            blue();
            red();
        }
    }

    TEST_F(MWRenderGpuSceneVk, composites_crossing_layers_whichever_draws_first)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        std::array<std::vector<std::byte>, 2> frames;
        for (const bool redFirst : { true, false })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            addCrossing(scene, *program, redFirst);
            frames[redFirst ? 0 : 1] = scene.render(value, targets, true);
            ASSERT_TRUE(scene.stores());
        }
        dropTargets(value, targets);

        // Red leads left of the crossing, blue right of it.
        const Colour redOverBlue{ 128, 0, 64 };
        const Colour blueOverRed{ 64, 0, 128 };
        for (const std::vector<std::byte>& frame : frames)
        {
            EXPECT_LE(distance(colourAt(frame, 30, 16), redOverBlue), 2);
            EXPECT_LE(distance(colourAt(frame, 82, 16), blueOverRed), 2);
        }
        std::size_t compared = 0;
        for (std::size_t row = 0; row < sHeight; ++row)
            for (std::size_t column = 0; column < sWidth; ++column)
            {
                EXPECT_LE(distance(colourAt(frames[0], column, row), colourAt(frames[1], column, row)), 1)
                    << column << ',' << row;
                ++compared;
            }
        EXPECT_EQ(compared, std::size_t{ sWidth } * sHeight);
    }

    /// Hides the device's sample coverage caps for one scope.
    class NoSampleCoverage
    {
    public:
        explicit NoSampleCoverage(const Vulkan::Device& device)
            : mCaps(const_cast<Vulkan::VulkanCaps&>(device.caps()))
            , mPostDepth(mCaps.mPostDepthCoverage)
            , mSampleRate(mCaps.mSampleRateShading)
        {
            mCaps.mPostDepthCoverage = false;
            mCaps.mSampleRateShading = false;
        }

        ~NoSampleCoverage()
        {
            mCaps.mPostDepthCoverage = mPostDepth;
            mCaps.mSampleRateShading = mSampleRate;
        }

        NoSampleCoverage(const NoSampleCoverage&) = delete;
        NoSampleCoverage& operator=(const NoSampleCoverage&) = delete;

    private:
        Vulkan::VulkanCaps& mCaps;
        const bool mPostDepth;
        const bool mSampleRate;
    };

    TEST_F(MWRenderGpuSceneVk, sorts_without_sample_coverage)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No layer storage";
        const NoSampleCoverage hidden(*value.mDevice);

        Scene scene(value);
        value.mRing->begin(0);
        scene.mScene->setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        const auto& vk = GpuSceneVkFixture::device(*scene.mScene);
        EXPECT_TRUE(vk.mLayersActive);
        EXPECT_GT(vk.mLayerCount, 0u);
        scene.mScene->setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_4_BIT);
        EXPECT_FALSE(vk.mLayersActive);
        EXPECT_EQ(vk.mLayerCount, 0u);
        EXPECT_EQ(vk.mLayerSlots.mBuffer, VK_NULL_HANDLE);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, sun_volume_follows_layers)
    {
        Device& value = shared();
        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        // The settings' size and samples fit.
        if (!gpu.layersFit(sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT))
            GTEST_SKIP() << "No layers at the test size";
        const auto expected = [&] { return gpu.layersExpected(sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT); };
        EXPECT_EQ(gpu.layersDrawn(), std::nullopt);
        EXPECT_TRUE(expected());

        value.mRing->begin(0);
        gpu.setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(gpu.layersDrawn(), true);
        EXPECT_TRUE(expected());
        // A drawn window beyond any slot budget.
        constexpr std::uint32_t huge = 1u << 15;
        gpu.setLayers(true, huge, huge, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_FALSE(expected());
        gpu.setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_TRUE(expected());

        // A failed slot allocation holds until a resize.
        auto& vk = GpuSceneVkFixture::device(gpu);
        const std::uint32_t wide = sWidth * 2;
        vk.mLayerRefused = { wide, sHeight, vk.layerCountAt(wide, sHeight, VK_SAMPLE_COUNT_1_BIT) };
        for (int frame = 0; frame < 2; ++frame)
        {
            gpu.setLayers(true, wide, sHeight, VK_SAMPLE_COUNT_1_BIT);
            EXPECT_FALSE(vk.mLayersActive) << frame;
            EXPECT_EQ(vk.mLayerSlots.mBuffer, VK_NULL_HANDLE) << frame;
            EXPECT_FALSE(expected()) << frame;
        }
        gpu.setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_TRUE(vk.mLayersActive);
        EXPECT_TRUE(expected());
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, unread_layer_light_takes_no_volume)
    {
        Device& value = shared();
        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        if (!gpu.layersFit(sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT))
            GTEST_SKIP() << "No layers at the test size";
        auto& vk = GpuSceneVkFixture::device(gpu);
        vk.mLayerLightDriven = true;
        value.mRing->begin(0);
        // Classic shadows and weather read no volume.
        gpu.setLayerLight(false);
        gpu.setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_TRUE(vk.mLayersActive);
        EXPECT_EQ(vk.mLayerLight.mImage, VK_NULL_HANDLE);
        EXPECT_FALSE(gpu.buildLayerLight());
        // A reader brings the volume back.
        gpu.setLayerLight(true);
        gpu.setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_NE(vk.mLayerLight.mImage, VK_NULL_HANDLE);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, joins_equal_depth_halves)
    {
        Device& value = shared();
        const auto& caps = value.mDevice->caps();
        if (!layersSupported(value) || !caps.mPostDepthCoverage || (caps.mSampleCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
            GTEST_SKIP() << "No pixel-shaded four-sample layers";

        const auto root = TestingOpenMW::currentTestDirPath();
        std::filesystem::copy(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders", root,
            std::filesystem::copy_options::recursive);
        const auto read = [&](const char* name) {
            std::ifstream stream(root / name);
            return std::string{ std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
        };
        const auto replace = [](std::string& source, const std::string& from, const std::string& to) {
            const auto at = source.find(from);
            if (at == std::string::npos)
                return false;
            source.replace(at, from.size(), to);
            return true;
        };
        auto gather = read("lib/core/layers.glsl");
        ASSERT_TRUE(replace(gather, "#include \"lib/core/layerpack.glsl\"",
            "#include \"lib/core/layerpack.glsl\"\nuint32_t layerTestCoverage = 0u;"));
        ASSERT_TRUE(replace(gather, "return (0x3f800000u - bits) >> 10;", "return 100u;"));
        ASSERT_TRUE(
            replace(gather, "uint32_t mine = 1u << uint32_t(gl_SampleID);", "uint32_t mine = layerTestCoverage;"));
        ASSERT_TRUE(replace(
            gather, "uint32_t mine = uint32_t(gl_SampleMaskIn[0]) & 255u;", "uint32_t mine = layerTestCoverage;"));
        const auto guard = gather.rfind("#endif");
        ASSERT_NE(guard, std::string::npos);
        gather.insert(guard, R"(
void layerTestStore(vec4 colour, uint32_t coverage, vec3 position)
{
    layerTestCoverage = coverage;
#ifdef OPENMW_LAYER_INTERLOCK
    layerStore(layerValue(colour), position);
#else
    layerStore(colour, position);
#endif
}
)");
        std::ofstream(root / "lib/core/layers.glsl") << gather;

        auto objects = read("compatibility/objects.frag");
        const auto store = objects.rfind("#if __VERSION__ >= 450 && @orderIndependent\n");
        const auto end = objects.rfind("\n}");
        ASSERT_NE(store, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        ASSERT_GT(end, store);
        // Sequential insertions remove fragment scheduling from the fixture.
        objects.replace(store, end - store, R"(#if __VERSION__ >= 450
#if @orderIndependent
#ifdef OPENMW_LAYER_INTERLOCK
    beginInvocationInterlockARB();
#endif
    layerTestStore(vec4(1.0, 0.0, 0.0, 128.0 / 255.0), 1u, passViewPos);
    layerTestStore(vec4(0.0, 0.0, 1.0, 128.0 / 255.0), 2u, passViewPos);
    layerTestStore(vec4(1.0, 0.0, 0.0, 128.0 / 255.0), 2u, passViewPos);
#ifdef OPENMW_LAYER_INTERLOCK
    endInvocationInterlockARB();
#endif
    discard;
#endif
#endif
)");
        std::ofstream(root / "compatibility/objects.frag") << objects;

        auto composite = read("clockwork/layers.frag");
        const auto output = composite.rfind('}');
        ASSERT_NE(output, std::string::npos);
        // Check retained records separately from their composition order.
        composite.insert(output, R"(
#if @layerKeyProbe
    const uint64_t red = (100ul << 44) | (3ul << 32) | 0x800000fful;
    const uint64_t blue = (100ul << 44) | (2ul << 32) | 0x80ff0000ul;
    bool same = count == 2u && ((kept[0] == red && kept[1] == blue)
        || (kept[0] == blue && kept[1] == red));
    result = vec4(same ? 1.0 : 0.0, 0.0, 0.0, 0.0);
#endif
)");
        std::ofstream(root / "clockwork/layers.frag") << composite;

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool interlock : { false, true })
            for (const bool probe : { true, false })
            {
                SCOPED_TRACE(testing::Message() << interlock << ' ' << probe);
                LayerScene scene(value);
                GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = interlock;
                scene.mScene.mShaders.setShaderPath(root);
                scene.mScene.mShaders.setSpirvCache(root / "cache");
                auto defines = scene.mScene.mShaders.getGlobalDefines();
                defines["layerKeyProbe"] = probe ? "1" : "0";
                scene.mScene.mShaders.setGlobalDefines(defines);
                const auto program = makeColdProgram(scene.mScene);
                ASSERT_NE(program, nullptr);
                scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 20.f, 20.f, [](float, float) { return -10.f; }));
                const auto pixels = scene.render(value, targets, true, VK_SAMPLE_COUNT_4_BIT);
                ASSERT_TRUE(scene.stores());
                const Colour actual = colourAt(pixels, 28, 16);
                if (probe)
                {
                    EXPECT_EQ(actual, (Colour{ 255, 0, 0 })) << "Retained keys differ";
                }
                else
                {
                    EXPECT_EQ(actual, (Colour{ 48, 0, 32 })) << "Equal-depth blend order differs";
                }
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, spills_layers_beyond_cutoff)
    {
        Device& value = shared();
        if (!layersSupported(value) || !value.mDevice->caps().mPixelInterlock)
            GTEST_SKIP() << "No pixel interlock layers";

        const auto root = TestingOpenMW::currentTestDirPath();
        std::filesystem::copy(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders", root,
            std::filesystem::copy_options::recursive);
        const auto read = [&](const char* name) {
            std::ifstream stream(root / name);
            return std::string{ std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
        };
        const auto replace = [](std::string& source, const std::string& from, const std::string& to) {
            const auto at = source.find(from);
            if (at == std::string::npos)
                return false;
            source.replace(at, from.size(), to);
            return true;
        };
        auto gather = read("lib/core/layers.glsl");
        ASSERT_TRUE(replace(gather, "#include \"lib/core/layerpack.glsl\"",
            "#include \"lib/core/layerpack.glsl\"\nuint32_t layerTestDepth = 0u;"));
        ASSERT_TRUE(replace(gather, "return (0x3f800000u - bits) >> 10;", "return layerTestDepth;"));
        std::ofstream(root / "lib/core/layers.glsl") << gather;

        auto objects = read("compatibility/objects.frag");
        const auto store = objects.rfind("#if __VERSION__ >= 450 && @orderIndependent\n");
        const auto end = objects.rfind("\n}");
        ASSERT_NE(store, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        ASSERT_GT(end, store);
        // One invocation fills the stack before testing its cutoff.
        objects.replace(store, end - store, R"(#if __VERSION__ >= 450
#if @orderIndependent
#ifdef OPENMW_LAYER_INTERLOCK
    beginInvocationInterlockARB();
    for (uint32_t i = 0u; i < 8u; ++i)
    {
        layerTestDepth = 100u + i;
        layerStore(layerValue(vec4(0.0, 0.0, 0.0, 1.0 / 255.0)), passViewPos);
    }
    endInvocationInterlockARB();
    layerTestDepth = 1024u;
    layerSkip(layerValue(vec4(1.0, 0.0, 0.0, 128.0 / 255.0)), passViewPos);
#endif
    discard;
#endif
#endif
)");
        std::ofstream(root / "compatibility/objects.frag") << objects;

        auto composite = read("clockwork/layers.frag");
        const auto output = composite.rfind('}');
        ASSERT_NE(output, std::string::npos);
        composite.insert(output, R"(
#if @layerCutoffProbe
    bool same = count == 8u;
    for (uint i = 0u; i < count; ++i)
        same = same && kept[i] == ((uint64_t(100u + i) << 44) | (1ul << 32) | 0x01000000ul);
    result = vec4(same ? 1.0 : 0.0, 0.0, 0.0, 0.0);
#endif
)");
        std::ofstream(root / "clockwork/layers.frag") << composite;

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool probe : { true, false })
        {
            SCOPED_TRACE(probe);
            LayerScene scene(value);
            scene.mScene.mShaders.setShaderPath(root);
            scene.mScene.mShaders.setSpirvCache(root / "cache");
            auto defines = scene.mScene.mShaders.getGlobalDefines();
            defines["layerCutoffProbe"] = probe ? "1" : "0";
            scene.mScene.mShaders.setGlobalDefines(defines);
            const auto program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 20.f, 20.f, [](float, float) { return -10.f; }));
            const auto pixels = scene.render(value, targets, true);
            ASSERT_TRUE(scene.stores());
            ASSERT_EQ(GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerCount, 8u);
            const Colour actual = colourAt(pixels, 28, 16);
            if (probe)
            {
                EXPECT_EQ(actual, (Colour{ 255, 0, 0 })) << "Retained keys differ";
            }
            else
            {
                EXPECT_EQ(actual, (Colour{ 124, 0, 0 })) << "Early spill colour differs";
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_a_single_layer_as_blending_drew_it)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        std::array<std::vector<std::byte>, 2> frames;
        for (const bool layers : { false, true })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            // An opaque green wall behind a translucent orange pane.
            scene.add(makeLayer(
                *program, { 0.f, 0.8f, 0.2f, 1.f }, 9.f, 9.f, [](float, float) { return -20.f; }, false));
            scene.add(makeLayer(
                *program, { 1.f, 0.6f, 0.1f, 0.35f }, 6.f, 6.f, [](float x, float) { return -12.f + 0.2f * x; }));
            frames[layers ? 1 : 0] = scene.render(value, targets, layers);
            EXPECT_EQ(scene.stores(), layers);
        }
        dropTargets(value, targets);

        const Colour pane = colourAt(frames[0], 56, 16);
        const Colour wall = colourAt(frames[0], 4, 16);
        ASSERT_GT(pane[0], wall[0] + 64);
        for (std::size_t row = 0; row < sHeight; ++row)
            for (std::size_t column = 0; column < sWidth; ++column)
                EXPECT_LE(distance(colourAt(frames[0], column, row), colourAt(frames[1], column, row)), 1)
                    << column << ',' << row;
    }

    /// Twelve panes a unit apart, nearest first; more than slots.
    constexpr float sStackAlpha = 0.3f;
    const std::array<osg::Vec4f, 12> sStack{ {
        { 1.f, 0.f, 0.f, sStackAlpha },
        { 0.f, 1.f, 0.f, sStackAlpha },
        { 0.f, 0.f, 1.f, sStackAlpha },
        { 1.f, 1.f, 0.f, sStackAlpha },
        { 0.f, 1.f, 1.f, sStackAlpha },
        { 1.f, 0.f, 1.f, sStackAlpha },
        { 1.f, 1.f, 1.f, sStackAlpha },
        { 0.f, 0.f, 0.f, sStackAlpha },
        { 1.f, 0.5f, 0.f, sStackAlpha },
        { 0.f, 0.5f, 1.f, sStackAlpha },
        { 0.5f, 1.f, 0.f, sStackAlpha },
        { 1.f, 0.f, 0.5f, sStackAlpha },
    } };

    Colour stackColour()
    {
        std::array<float, 3> colour{};
        float through = 1.f;
        for (const osg::Vec4f& pane : sStack)
        {
            for (std::size_t channel = 0; channel < colour.size(); ++channel)
                colour[channel] += through * pane.a() * pane[static_cast<int>(channel)];
            through *= 1.f - pane.a();
        }
        return { static_cast<int>(std::lround(colour[0] * 255.f)), static_cast<int>(std::lround(colour[1] * 255.f)),
            static_cast<int>(std::lround(colour[2] * 255.f)) };
    }

    TEST_F(MWRenderGpuSceneVk, layers_a_deep_stack_within_its_tail_error)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        std::array<std::vector<std::byte>, 2> frames;
        std::uint32_t slots = 0;
        for (const bool nearFirst : { true, false })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            for (std::size_t i = 0; i < sStack.size(); ++i)
            {
                const std::size_t pane = nearFirst ? i : sStack.size() - 1 - i;
                const float z = -8.f - static_cast<float>(pane);
                scene.add(makeLayer(*program, sStack[pane], 20.f, 20.f, [z](float, float) { return z; }));
            }
            frames[nearFirst ? 0 : 1] = scene.render(value, targets, true);
            ASSERT_TRUE(scene.stores());
            slots = GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerCount;
        }
        dropTargets(value, targets);

        // Kept layers pass the shed ones on as haze.
        ASSERT_LT(slots, sStack.size());
        const Colour expected = stackColour();
        for (const std::vector<std::byte>& frame : frames)
            EXPECT_LE(distance(colourAt(frame, 56, 16), expected), 2);
        // Either draw order keeps and sheds the same layers.
        EXPECT_EQ(colourAt(frames[0], 56, 16), colourAt(frames[1], 56, 16));
    }

    /// Glow and smoke panes over a mask, edges slanted apart.
    void addSpellCloud(LayerScene& scene, osg::Program& program, std::size_t panes)
    {
        scene.add(makeLayer(
            program, { 0.8f, 0.6f, 0.1f, 1.f }, 12.f, 12.f, [](float, float) { return -20.f; }, false));
        for (std::size_t i = 0; i < panes; ++i)
        {
            const bool glow = i % 2 == 0;
            const osg::Vec4f colour = glow ? osg::Vec4f(0.9f, 0.3f + 0.05f * static_cast<float>(i % 4), 0.1f, 0.5f)
                                           : osg::Vec4f(0.05f, 0.04f, 0.03f + 0.1f * static_cast<float>(i % 3), 0.4f);
            const float z = -19.f + 0.5f * static_cast<float>(i);
            auto pane = makeLayer(
                program, colour, 11.f, 11.f, [z](float, float) { return z; }, true, false,
                glow ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
            const float left = -9.f + 0.7f * static_cast<float>(i);
            const float slope = 0.15f * (static_cast<float>(i % 5) - 2.f);
            auto& vertices = *static_cast<osg::Vec3Array*>(pane.mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                if (vertex.x() < 0.f)
                    vertex.x() = left + slope * vertex.y();
            vertices.dirty();
            pane.mGeometry->dirtyBound();
            scene.add(std::move(pane));
        }
    }

    TEST_F(MWRenderGpuSceneVk, renders_a_frozen_frame_identically)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        if ((value.mDevice->caps().mSampleCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
            GTEST_SKIP() << "No four samples";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        // Under the stack, then far past it.
        for (const std::size_t panes : { std::size_t{ 3 }, std::size_t{ 24 } })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            addSpellCloud(scene, *program, panes);
            const std::vector<std::byte> first = scene.render(value, targets, true, VK_SAMPLE_COUNT_4_BIT);
            ASSERT_TRUE(scene.stores());
            // Three panes fit even split at their diagonals.
            const std::uint32_t slots = GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerCount;
            ASSERT_GT(slots, 6u);
            ASSERT_LT(slots, 24u);
            std::size_t changed = 0;
            for (int frame = 1; frame < 8; ++frame)
            {
                const std::vector<std::byte> again = scene.render(value, targets, true, VK_SAMPLE_COUNT_4_BIT);
                ASSERT_EQ(again.size(), first.size());
                for (std::size_t row = 0; row < sHeight; ++row)
                    for (std::size_t column = 0; column < sWidth; ++column)
                        changed += colourAt(again, column, row) != colourAt(first, column, row);
            }
            EXPECT_EQ(changed, 0u) << panes << " panes";
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_crossing_layers_at_every_sample_count)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        std::size_t counts = 0;
        for (const bool interlock : { false, true })
        {
            SCOPED_TRACE(interlock);
            LayerScene scene(value);
            auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
            device.mLayerInterlock = interlock;
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            addCrossing(scene, *program, true);
            const std::vector<std::byte> single = scene.render(value, targets, true);
            ASSERT_TRUE(scene.stores());
            const bool selected = interlock && value.mDevice->caps().mPixelInterlock;
            bool found = false;
            for (const auto& [key, twin] : device.mTwins)
            {
                const std::uint16_t layer = std::get<6>(key);
                if (layer == 0)
                    continue;
                ASSERT_NE(twin, nullptr);
                EXPECT_EQ((layer & 128) != 0, selected);
                ASSERT_TRUE(twin->mDefines.contains("layerInterlock"));
                EXPECT_EQ(twin->mDefines.at("layerInterlock"), selected ? "1" : "0");
                found = true;
            }
            ASSERT_TRUE(found);
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_1_BIT,
                     VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_8_BIT, VK_SAMPLE_COUNT_1_BIT })
            {
                if ((value.mDevice->caps().mSampleCounts & samples) == 0)
                    continue;
                const std::vector<std::byte> sampled = scene.render(value, targets, true, samples);
                if (samples == VK_SAMPLE_COUNT_1_BIT)
                {
                    EXPECT_EQ(sampled, single);
                    continue;
                }
                ++counts;
                std::size_t intermediate = 0;
                for (std::size_t row = 1; row + 1 < sHeight; ++row)
                    for (std::size_t column = 1; column + 1 < sWidth; ++column)
                    {
                        bool uniform = true;
                        for (std::size_t y = row - 1; y <= row + 1; ++y)
                            for (std::size_t x = column - 1; x <= column + 1; ++x)
                                uniform
                                    = uniform && distance(colourAt(single, x, y), colourAt(single, column, row)) <= 1;
                        const int apart = distance(colourAt(sampled, column, row), colourAt(single, column, row));
                        if (uniform)
                            EXPECT_LE(apart, 2) << samples << ": " << column << ',' << row;
                        else if (apart > 2)
                            ++intermediate;
                    }
                // The panes' edges and their crossing blend their samples.
                EXPECT_GT(intermediate, 10u) << samples;
            }
        }
        dropTargets(value, targets);
        EXPECT_GT(counts, 0u);
    }

    float depthAt(const std::vector<std::byte>& depth, std::size_t column, std::size_t row)
    {
        float result = 0.f;
        std::memcpy(&result, depth.data() + (row * sWidth + column) * 4, sizeof(result));
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, sorts_particles_around_arches)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        using Case = std::pair<bool, VkSampleCountFlagBits>;
        for (const auto& [interlock, samples] :
            { Case{ true, VK_SAMPLE_COUNT_1_BIT }, Case{ true, VK_SAMPLE_COUNT_4_BIT },
                Case{ false, VK_SAMPLE_COUNT_1_BIT }, Case{ false, VK_SAMPLE_COUNT_4_BIT } })
            for (const unsigned int particles : { 1u, 12u })
                for (const float particleDepth : { -11.f, -13.f })
                {
                    SCOPED_TRACE(
                        testing::Message() << samples << ',' << particles << ',' << interlock << ',' << particleDepth);
                    std::array<std::vector<std::byte>, 2> frames;
                    for (const bool layers : { false, true })
                    {
                        LayerScene scene(value);
                        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                        device.mLayerInterlock = interlock;
                        auto arch = makeColdProgram(scene.mScene);
                        ASSERT_NE(arch, nullptr);
                        scene.add(makeLayer(
                            *arch, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float x, float) { return -12.f + 0.5f * x; },
                            true, true));
                        // A stored glow in front keeps the composite.
                        auto glow = makeLayer(
                            *arch, { 0.f, 0.2f, 0.f, 0.5f }, 1.f, 1.f, [](float, float) { return -6.f; }, true, false,
                            GL_ONE);
                        for (osg::Vec3f& vertex : *static_cast<osg::Vec3Array*>(glow.mGeometry->getVertexArray()))
                            vertex.y() += 3.f;
                        glow.mGeometry->dirtyBound();
                        scene.add(std::move(glow));
                        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                        object.mDefines["particle"] = "1";
                        object.mDefines["diffuseMap"] = "0";
                        object.mDefines["disableNormals"] = "1";
                        object.mDefines["softParticles"] = "0";
                        object.mDefines["alphaToCoverage"] = "0";
                        auto particle = scene.mScene.mShaders.getProgram(
                            "objects", object.mDefines, nullptr, {}, object.mCapabilities);
                        ASSERT_NE(particle, nullptr);
                        for (unsigned int i = 0; i < particles; ++i)
                            scene.add(makeLayer(
                                *particle, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f,
                                [particleDepth](float, float) { return particleDepth; }, true, false, GL_ONE));
                        frames[layers ? 1 : 0] = scene.render(value, targets, layers, samples);
                        EXPECT_EQ(scene.stores(), layers);
                        // 1.2 front twins demote wherever the device can.
                        const Vulkan::VulkanCaps& caps = value.mDevice->caps();
                        const bool demotes = caps.mEntry == Vulkan::Entry::Vulkan12 && caps.mHelperDemote;
                        const std::vector<std::uint16_t>& kinds = device.mLayerable;
                        EXPECT_TRUE(std::all_of(kinds.begin(), kinds.end(), [demotes](std::uint16_t kind) {
                            return (kind & GpuSceneVkFixture::Device::sLayerFront) == 0
                                || ((kind & GpuSceneVkFixture::Device::sLayerDemote) != 0) == demotes;
                        }));
                        bool found = false;
                        for (const auto& [key, twin] : device.mTwins)
                        {
                            const std::uint16_t layer = std::get<6>(key);
                            if ((layer & GpuSceneVkFixture::Device::sLayerFront) == 0)
                                continue;
                            ASSERT_NE(twin, nullptr);
                            const auto define = twin->mDefines.find("layerDemote");
                            EXPECT_EQ(define != twin->mDefines.end() && define->second == "1", demotes);
                            found = true;
                        }
                        // Only particles sorted after the arch read the layers.
                        if (layers && particleDepth > -12.f)
                        {
                            EXPECT_TRUE(found);
                        }
                    }
                    // The sorted arch draws over particles sorted behind it.
                    std::size_t apart = 0;
                    for (std::size_t row = 0; row < sHeight; ++row)
                        for (std::size_t column = 0; column < sWidth; ++column)
                            apart += distance(colourAt(frames[1], column, row), colourAt(frames[0], column, row)) > 2;
                    EXPECT_EQ(apart, 0u);
                    if (particleDepth > -12.f)
                    {
                        EXPECT_GT(colourAt(frames[1], 40, 16)[0], 200);
                        EXPECT_EQ(colourAt(frames[1], 75, 16)[0], 0);
                    }
                    else
                    {
                        EXPECT_NEAR(colourAt(frames[1], 40, 16)[0], 128, 2);
                        EXPECT_NEAR(colourAt(frames[1], 75, 16)[0], 128, 2);
                    }
                }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, empties_kept_slots)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        static constexpr std::uint64_t empty = ~std::uint64_t{ 0 };
        for (const bool interlock : { false, value.mDevice->caps().mPixelInterlock })
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                SCOPED_TRACE(testing::Message() << samples << ',' << interlock);
                LayerScene scene(value);
                GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                device.mLayerInterlock = interlock;
                auto pane = makeColdProgram(scene.mScene);
                ASSERT_NE(pane, nullptr);
                scene.add(makeLayer(*pane, { 0.f, 0.f, 1.f, 0.5f }, 4.f, 4.f, [](float, float) { return -12.f; }));
                TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                object.mDefines["particle"] = "1";
                object.mDefines["diffuseMap"] = "0";
                object.mDefines["disableNormals"] = "1";
                object.mDefines["softParticles"] = "0";
                object.mDefines["alphaToCoverage"] = "0";
                auto particle
                    = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
                ASSERT_NE(particle, nullptr);
                // A front particle keeps the pane's slots past the composite.
                scene.add(makeLayer(
                    *particle, { 1.f, 0.f, 0.f, 1.f }, 4.f, 4.f, [](float, float) { return -11.f; }, true, false,
                    GL_ONE));
                // Slots after the next frame's reset, then after its pass.
                std::array<GpuSceneVkFixture::Arena, 2> copies;
                for (GpuSceneVkFixture::Arena& copy : copies)
                {
                    copy.mName = "test layer slots";
                    copy.mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    copy.mHost = true;
                }
                VkDeviceSize bytes = 0;
                const auto copySlots = [&](GpuSceneVkFixture::Arena& copy) {
                    GpuSceneVkFixture::Arena* const target = &copy;
                    return [&, target](VkCommandBuffer commands) {
                        bytes = VkDeviceSize{ device.mLayerCount } * device.mLayerWidth * device.mLayerHeight
                            * sizeof(std::uint64_t);
                        if (bytes == 0 || !device.grow(*target, bytes))
                            return;
                        VkMemoryBarrier2 memory{};
                        memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
                        memory.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                        memory.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                        memory.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                        memory.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                        VkDependencyInfo dependency{};
                        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                        dependency.memoryBarrierCount = 1;
                        dependency.pMemoryBarriers = &memory;
                        value.mDevice->commands().pipelineBarrier(commands, &dependency);
                        const VkBufferCopy region{ 0, 0, bytes };
                        vkCmdCopyBuffer(commands, device.mLayerSlots.mBuffer, target->mBuffer, 1, &region);
                        value.mDevice->commands().pipelineBarrier(commands, &dependency);
                    };
                };
                // Stores start once a frame found the layered buckets.
                scene.render(value, targets, true, samples);
                scene.render(value, targets, true, samples, nullptr, copySlots(copies[0]), copySlots(copies[1]));
                ASSERT_GT(bytes, 0u);
                ASSERT_TRUE(device.mLayerKept);
                const std::size_t words = static_cast<std::size_t>(bytes / sizeof(std::uint64_t));
                const auto reset = mapArena<std::uint64_t>(value, copies[0], 0, words);
                const auto drawn = mapArena<std::uint64_t>(value, copies[1], 0, words);
                // The earlier frame kept as many slots as this one.
                const auto kept
                    = std::count_if(drawn.begin(), drawn.end(), [](std::uint64_t slot) { return slot != empty; });
                EXPECT_GT(kept, 0);
                EXPECT_EQ(std::count(reset.begin(), reset.end(), empty), static_cast<std::ptrdiff_t>(words));
                for (GpuSceneVkFixture::Arena& copy : copies)
                    vmaDestroyBuffer(value.mDevice->allocator(), copy.mBuffer, copy.mMemory);
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, blends_particles_behind_three_layers)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            for (const GLenum destination : { GL_ONE_MINUS_SRC_ALPHA, GL_ONE })
            {
                SCOPED_TRACE(testing::Message() << samples << ',' << destination);
                std::array<std::vector<std::byte>, 2> frames;
                for (const bool layers : { false, true })
                {
                    LayerScene scene(value);
                    GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = false;
                    auto cold = makeColdProgram(scene.mScene);
                    ASSERT_NE(cold, nullptr);
                    scene.add(makeLayer(
                        *cold, { 0.2f, 0.4f, 0.6f, 1.f }, 50.f, 50.f, [](float, float) { return -30.f; }, false));
                    // Three nearer panes need a second pass over the slots.
                    scene.add(makeLayer(*cold, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -6.f; }));
                    scene.add(makeLayer(*cold, { 0.f, 1.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -8.f; }));
                    scene.add(makeLayer(*cold, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; }));
                    TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                    object.mDefines["particle"] = "1";
                    object.mDefines["diffuseMap"] = "0";
                    object.mDefines["disableNormals"] = "1";
                    object.mDefines["softParticles"] = "0";
                    object.mDefines["alphaToCoverage"] = "0";
                    auto particle = scene.mScene.mShaders.getProgram(
                        "objects", object.mDefines, nullptr, {}, object.mCapabilities);
                    ASSERT_NE(particle, nullptr);
                    scene.add(makeLayer(
                        *particle, { 0.9f, 0.8f, 0.1f, 0.75f }, 8.f, 8.f, [](float, float) { return -12.f; }, true,
                        false, destination));
                    frames[layers ? 1 : 0] = scene.render(value, targets, layers, samples);
                    EXPECT_EQ(scene.stores(), layers);
                }
                const Colour ordered = colourAt(frames[0], sWidth / 2, sHeight / 2);
                const Colour shown = colourAt(frames[1], sWidth / 2, sHeight / 2);
                EXPECT_LE(distance(shown, ordered), 2)
                    << testing::PrintToString(shown) << " ordered " << testing::PrintToString(ordered);
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, empties_kept_layers_each_frame)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            SCOPED_TRACE(samples);
            LayerScene scene(value);
            GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = false;
            auto arch = makeColdProgram(scene.mScene);
            ASSERT_NE(arch, nullptr);
            scene.add(
                makeLayer(*arch, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float x, float) { return -12.f + 0.5f * x; }));
            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
            object.mDefines["particle"] = "1";
            object.mDefines["diffuseMap"] = "0";
            object.mDefines["disableNormals"] = "1";
            object.mDefines["softParticles"] = "0";
            object.mDefines["alphaToCoverage"] = "0";
            auto particle
                = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
            ASSERT_NE(particle, nullptr);
            scene.add(makeLayer(
                *particle, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -11.f; }, true, false, GL_ONE));
            // Later frames store again over the slots the first left.
            auto view = makeDepthView(*scene.mScene.mScene->getNode());
            const auto frames = renderLayers(value, scene.mScene, *scene.mScene.mScene->getNode(), *view, 1, targets,
                samples, true, nullptr, {}, {}, false, false, 4);
            EXPECT_GT(colourAt(frames, 40, 16)[0], 200);
            EXPECT_LE(distance(colourAt(frames, 75, 16), Colour{ 128, 0, 128 }), 1);
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, streams_ordered_static_ranges)
    {
        Device& value = shared();
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        const DepthTargets normalTargets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["alphaToCoverage"] = "0";
        auto program = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        // Shared corners rasterize equal depth, so draw order decides.
        std::array<TransparencySurface, 2> surfaces{ makeLayer(
                                                         *program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f,
                                                         [](float x, float) { return -10.f + 0.75f * x; }, true, true),
            makeLayer(
                *program, { 0.f, 1.f, 0.f, 0.5f }, 8.f, 8.f, [](float x, float) { return -10.f + 0.75f * x; }, true,
                true) };
        surfaces[1].mGeometry->removePrimitiveSet(0, surfaces[1].mGeometry->getNumPrimitiveSets());
        osg::ref_ptr<osg::DrawElementsUInt> triangle = new osg::DrawElementsUInt(GL_TRIANGLES);
        for (const unsigned int index : { 0u, 1u, 2u })
            triangle->push_back(index);
        surfaces[1].mGeometry->addPrimitiveSet(triangle);
        std::array<std::unique_ptr<const GpuTemplate>, 2> sources;
        for (std::size_t i = 0; i < sources.size(); ++i)
            sources[i] = scene.mScene.mScene->extract(*surfaces[i].mRoot, ~0u, false);
        ASSERT_NE(sources[0], nullptr);
        ASSERT_NE(sources[1], nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        for (unsigned int i = 0; i < 128; ++i)
            scene.mScene.mScene->appendInstances(*sources[i % 2],
                osg::Matrixd::translate(i == 0 ? 1000.f : 0.f, 0.f, 0.f), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 128u);
        ASSERT_EQ(instances[0].mBucket, instances[1].mBucket);
        ASSERT_NE(instances[0].mMaterial, instances[1].mMaterial);
        auto chunk = scene.mScene.mScene->createChunk(
            std::vector(instances), surfaces[0].mGeometry->getBound(), false, GpuProducer::Paged);
        ASSERT_NE(chunk, nullptr);
        osg::Group& root = *scene.mScene.mScene->getNode();
        root.addChild(chunk);
        for (const float z : { -20.f, -3.f })
        {
            auto surface = makeLayer(*program, { 0.f, 0.f, 1.f, 0.125f }, 8.f, 8.f, [z](float, float) { return z; });
            const SurfaceChunk single = makeSurfaceChunk(scene.mScene, surface);
            ASSERT_NE(single.mNode, nullptr);
            root.addChild(single.mNode);
        }
        auto water = makeLayer(*program, { 0.f, 0.f, 1.f, 0.125f }, 20.f, 20.f, [](float, float) { return -10.f; });
        scene.mScene.mScene->setWaterSurface(water.mGeometry.get());
        scene.add(std::move(water));
        auto view = makeDepthView(root);
        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
        using Stage = GpuSceneVkFixture::Device;
        ASSERT_TRUE(device.mRunnable[Stage::StageOrderedStream]);
        unsigned int frame = 1;
        struct Output
        {
            std::vector<std::byte> mColour, mDepth, mNormals;
        };
        const auto render = [&](bool stream) {
            Output out;
            device.mRunnable[Stage::StageOrderedStream] = stream;
            out.mColour = renderLayers(value, scene.mScene, root, *view, frame, targets, VK_SAMPLE_COUNT_1_BIT, false,
                &out.mDepth, {}, {}, false, false, 2, false, &normalTargets.mColour, &out.mNormals, -10.f);
            frame += 2;
            return out;
        };
        const auto equal = [&](const Output& actual, const Output& expected) {
            EXPECT_EQ(actual.mColour, expected.mColour);
            EXPECT_EQ(actual.mDepth, expected.mDepth);
            EXPECT_EQ(actual.mNormals, expected.mNormals);
        };
        const Output original = render(false);
        EXPECT_EQ(device.mStreamRanges, 0u);
        EXPECT_GT(colourAt(original.mColour, 32, 10)[0], 20);
        EXPECT_GT(colourAt(original.mColour, 65, 20)[1], 20);
        EXPECT_GT(depthAt(original.mDepth, 65, 20), 0.f);
        EXPECT_GT(colourAt(original.mNormals, 65, 20)[2], 128);
        const auto misses = Clockwork::CompileScope::misses();
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Rejected);
            equal(render(true), original);
        }
        EXPECT_EQ(device.mStreamRanges, 0u);
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        Clockwork::PassProfile profile;
        profile.mColourFormat = targets.mColour.mFormat;
        profile.mDepthFormat = targets.mDepth.mFormat;
        profile.mNormalsFormat = normalTargets.mColour.mFormat;
        for (const auto& surface : surfaces)
        {
            const auto materials = collectMaterials(
                *surface.mRoot, scene.mScene.mShaders, scene.mScene.mScene->getMaterialMode(), true, false, {}, true);
            ASSERT_FALSE(materials.empty());
            ASSERT_TRUE(scene.mScene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        }
        ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(60)));
        equal(render(true), original);
        EXPECT_GT(device.mStreamRanges, 0u);
        EXPECT_GE(device.mStreamRecords, 64u);
        EXPECT_GT(device.mStreamBytes, 0u);
        EXPECT_TRUE(device.mLayerSplit);
        EXPECT_TRUE(std::any_of(device.mOrderedItems.front().begin(), device.mOrderedItems.front().end(),
            [](const auto& item) { return item.mCrossing; }));
        const auto pulled = std::find_if(device.mTwins.begin(), device.mTwins.end(), [](const auto& twin) {
            return twin.second != nullptr && twin.second->mDefines.contains("OPENMW_PULL_VERTEX");
        });
        ASSERT_NE(pulled, device.mTwins.end());
        auto genericKey = pulled->first;
        std::get<6>(genericKey) &= ~Stage::sStreamVertex;
        const auto generic = device.mTwins.find(genericKey);
        ASSERT_NE(generic, device.mTwins.end());
        ASSERT_NE(generic->second, nullptr);
        EXPECT_EQ(pulled->second->mFragmentHash, generic->second->mFragmentHash);
        EXPECT_NE(pulled->second->mVertexHash, generic->second->mVertexHash);
        ASSERT_TRUE(scene.mScene.mScene->hideInstances(*chunk, 127, 1));
        const Output hidden = render(false);
        EXPECT_NE(hidden.mColour, original.mColour);
        equal(render(true), hidden);
        EXPECT_GT(device.mStreamRanges, 0u);
        equal(render(false), hidden);
        EXPECT_EQ(device.mStreamRanges, 0u);
        ASSERT_TRUE(root.removeChild(chunk));
        instances.resize(63);
        chunk = scene.mScene.mScene->createChunk(
            std::move(instances), surfaces[0].mGeometry->getBound(), false, GpuProducer::Paged);
        ASSERT_NE(chunk, nullptr);
        root.addChild(chunk);
        render(false);
        GpuSceneVkFixture::fadeTime(*scene.mScene.mScene) += ChunkFades::sDuration + 1.0;
        const Output small = render(false);
        EXPECT_TRUE(GpuSceneVkFixture::fades(*scene.mScene.mScene).retiring().empty());
        equal(render(true), small);
        EXPECT_EQ(device.mStreamRanges, 0u);
        device.mRunnable[Stage::StageOrderedStream] = true;
        dropTargets(value, normalTargets);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_blended_chunk_opacity)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "Layer atomics unavailable";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool writesDepth : { false, true })
        {
            SCOPED_TRACE(writesDepth);
            LayerScene scene(value);
            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
            object.mDefines["diffuseMap"] = "1";
            object.mDefines["alphaFunc"] = "519";
            object.mDefines["alphaToCoverage"] = "0";
            object.mDefines["disableNormals"] = "1";
            object.mDefines["softParticles"] = "0";
            object.mDefines["useTreeAnim"] = "0";
            const auto program
                = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
            ASSERT_NE(program, nullptr);
            auto leaf = makeLayer(
                *program, { 1.f, 0.f, 0.f, 1.f }, 8.f, 8.f, [](float, float) { return -10.f; }, true, writesDepth);
            osg::StateSet* state = leaf.mGeometry->getOrCreateStateSet();
            state->setTextureAttributeAndModes(0,
                makeTexture(makePixels(2, 1, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 128 })),
                osg::StateAttribute::ON);
            state->addUniform(new osg::Uniform("diffuseMap", 0));
            const auto source = scene.mScene.mScene->extract(*leaf.mRoot, ~0u, false);
            ASSERT_NE(source, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene.mScene->appendInstances(
                *source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            ASSERT_EQ(instances.size(), 1u);
            auto duplicate = instances;
            const auto outgoing = scene.mScene.mScene->createChunk(
                std::move(instances), leaf.mGeometry->getBound(), false, GpuProducer::Paged);
            const auto incoming = scene.mScene.mScene->createChunk(
                std::move(duplicate), leaf.mGeometry->getBound(), false, GpuProducer::Paged);
            const auto* oldChunk = dynamic_cast<const GpuChunkNode*>(outgoing.get());
            const auto* newChunk = dynamic_cast<const GpuChunkNode*>(incoming.get());
            ASSERT_NE(oldChunk, nullptr);
            ASSERT_NE(newChunk, nullptr);
            const ChunkFades::Key oldKey{ oldChunk->getSlot(), oldChunk->getGeneration() };
            const ChunkFades::Key newKey{ newChunk->getSlot(), newChunk->getGeneration() };
            osg::Group* root = scene.mScene.mScene->getNode();
            root->addChild(outgoing);
            scene.add(makeLayer(
                *program, { 0.f, 1.f, 0.f, 1.f }, 20.f, 20.f, [](float, float) { return -20.f; }, false));
            auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
            device.mVisible.mHost = true;
            scene.mChunkSwaps = writesDepth;
            std::vector<std::byte> wholeDepth;
            const auto whole = scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &wholeDepth);
            // Depth-writing blends draw sorted.
            ASSERT_EQ(scene.stores(), !writesDepth);
            for (const std::size_t first : { 24u, 80u })
                for (std::size_t row = 12; row < 20; ++row)
                    for (std::size_t column = first; column < first + 8; ++column)
                    {
                        const int alpha = first == 24 ? 255 : 128;
                        const Colour expected{ alpha, 255 - alpha, 0 };
                        ASSERT_LE(distance(colourAt(whole, column, row), expected), 2)
                            << column << ',' << row << ':' << testing::PrintToString(colourAt(whole, column, row));
                    }
            if (writesDepth)
            {
                const auto steadyCount = [&] {
                    const auto keys = device.mGraphics->keys();
                    return std::count_if(
                        keys.begin(), keys.end(), [](const auto& key) { return key.mBlend && !key.mFadeHoles; });
                };
                EXPECT_EQ(steadyCount(), 0);
                scene.mChunkSwaps = false;
                scene.mScene.mPipelines = Clockwork::PipelineMode::Async;
                std::vector<std::byte> fallbackDepth;
                const auto misses = Clockwork::CompileScope::misses();
                {
                    Clockwork::CompileScope gameplay(Clockwork::Compiles::Rejected);
                    const auto fallback = scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &fallbackDepth);
                    EXPECT_EQ(fallback, whole);
                }
                EXPECT_EQ(fallbackDepth, wholeDepth);
                EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
                EXPECT_EQ(steadyCount(), 0);
                scene.mScene.mPipelines = Clockwork::PipelineMode::Build;
                std::vector<std::byte> steadyDepth;
                EXPECT_EQ(scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &steadyDepth), whole);
                EXPECT_EQ(steadyDepth, wholeDepth);
                EXPECT_GT(steadyCount(), 0);
            }
            root->removeChild(outgoing);
            root->addChild(incoming);
            auto& fades = GpuSceneVkFixture::fades(*scene.mScene.mScene);
            auto& clock = GpuSceneVkFixture::fadeTime(*scene.mScene.mScene);
            clock = 1.0;
            scene.render(value, targets, true);
            EXPECT_TRUE(fades.holds(oldKey));
            EXPECT_EQ(fades.transparency(newKey, clock), -1.f);
            for (const double share : { 0.25, 0.5, 0.75 })
            {
                SCOPED_TRACE(share);
                clock = 1.0 + ChunkFades::sDuration * share;
                std::vector<std::byte> depth;
                const auto pixels = scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &depth);
                EXPECT_GT(fades.transparency(oldKey, clock), 0.f);
                EXPECT_LT(fades.transparency(newKey, clock), 0.f);
                EXPECT_FLOAT_EQ(fades.transparency(oldKey, clock) - fades.transparency(newKey, clock), 1.f);
                ASSERT_NE(device.mVisible.mMapped, nullptr);
                std::map<std::uint32_t, std::uint32_t> bits;
                for (const auto entry : mapArena<std::uint32_t>(value, device.mVisible, 0, device.mSlotCount))
                    bits[entry & 0xffffffu] = entry >> 24;
                const auto& chunks = GpuSceneVkFixture::chunks(*scene.mScene.mScene);
                const auto oldBits = bits[chunks[oldKey.first].mFirstInstance];
                const auto newBits = bits[chunks[newKey.first].mFirstInstance];
                EXPECT_EQ(oldBits & 128u, 0u);
                EXPECT_EQ(newBits & 128u, 128u);
                EXPECT_EQ((oldBits & 127u) + (newBits & 127u), 127u);
                for (const std::size_t first : { 24u, 80u })
                    for (std::size_t row = 12; row < 20; ++row)
                        for (std::size_t column = first; column < first + 8; ++column)
                        {
                            const int alpha = first == 24 ? 255 : 128;
                            const Colour expected{ alpha, 255 - alpha, 0 };
                            EXPECT_LE(distance(colourAt(pixels, column, row), expected), 2)
                                << column << ',' << row << ':' << testing::PrintToString(colourAt(pixels, column, row));
                            EXPECT_EQ(depthAt(depth, column, row), depthAt(wholeDepth, column, row));
                        }
            }
            clock = 1.0 + ChunkFades::sDuration;
            std::vector<std::byte> settledDepth;
            EXPECT_EQ(scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &settledDepth), whole);
            EXPECT_EQ(settledDepth, wholeDepth);
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, selects_steady_dynamic_blends)
    {
        Device& value = shared();
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const bool local : { false, true })
            for (const bool mutableMesh : { false, true })
            {
                SCOPED_TRACE(mutableMesh);
                SCOPED_TRACE(local);
                LayerScene scene(value);
                auto defines = scene.mScene.mShaders.getGlobalDefines();
                if (local)
                    for (const auto& [name, text] : shadowDefines(1))
                        defines[name] = text;
                defines["localShadows"] = local ? "1" : "0";
                scene.mScene.mShaders.setGlobalDefines(defines);
                TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                object.mDefines["alphaToCoverage"] = "0";
                object.mDefines["diffuseMap"] = "0";
                object.mDefines["disableNormals"] = "1";
                object.mDefines["softParticles"] = "0";
                object.mDefines["useTreeAnim"] = "0";
                object.mDefines["forcePPL"] = "1";
                const auto program
                    = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
                ASSERT_NE(program, nullptr);
                auto background
                    = makeLayer(*program, { 0.f, 0.f, 1.f, 1.f }, 20.f, 20.f, [](float, float) { return -20.f; });
                const auto chunk = makeSurfaceChunk(scene.mScene, background);
                ASSERT_EQ(chunk.mInstances, 1u);
                ASSERT_NE(chunk.mNode, nullptr);
                scene.mScene.mScene->getNode()->addChild(chunk.mNode);
                auto foreground = makeLayer(
                    *program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; }, true, true);
                foreground.mGeometry->setDataVariance(mutableMesh ? osg::Object::DYNAMIC : osg::Object::STATIC);
                scene.add(std::move(foreground));
                scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
                cullFrame(*scene.mScene.mScene->getNode(), *scene.mView, 0);
                const auto instances
                    = GpuSceneVkFixture::viewDynamics(*scene.mScene.mScene, 0, scene.mView->getCamera());
                EXPECT_EQ(instances.size(), 1u);
                if (!instances.empty())
                {
                    EXPECT_EQ(instances.front().mKind, mutableMesh ? GpuKind::Mesh : GpuKind::Transform);
                }
                scene.mChunkSwaps = true;
                std::vector<std::byte> genericDepth;
                const auto generic = scene.render(value, targets, false, VK_SAMPLE_COUNT_1_BIT, &genericDepth);
                EXPECT_LE(distance(colourAt(generic, 56, 16), Colour{ 128, 0, 128 }), 1);
                auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(30)));
                EXPECT_EQ(std::any_of(device.mTwins.begin(), device.mTwins.end(),
                              [](const auto& entry) {
                                  return entry.second != nullptr && (entry.second->mFragmentConstants & (1u << 4)) != 0;
                              }),
                    local);
                const auto steadyCount = [&] {
                    const auto keys = device.mGraphics->keys();
                    return std::count_if(keys.begin(), keys.end(), [&](const auto& key) {
                        return key.mBlend && key.mDepthWrite && !key.mFadeHoles && key.mLocalSlots != local;
                    });
                };
                EXPECT_EQ(steadyCount(), 0);
                scene.mChunkSwaps = false;
                std::vector<std::byte> steadyDepth;
                EXPECT_EQ(scene.render(value, targets, false, VK_SAMPLE_COUNT_1_BIT, &steadyDepth), generic);
                EXPECT_EQ(steadyDepth, genericDepth);
                EXPECT_GT(steadyCount(), 0);
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, drops_unreached_world_tests)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "no layer stores";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        LayerScene scene(value, shadowDefines(1));
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = "1";
        const auto program
            = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        // Its bound reaches 11.3 units from the centre.
        const auto surface = makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; });
        const auto chunk = makeSurfaceChunk(scene.mScene, surface);
        ASSERT_EQ(chunk.mInstances, 1u);
        scene.mScene.mScene->getNode()->addChild(chunk.mNode);
        scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
        // One light beside the quad, mapped or not.
        osg::Vec3f at;
        bool mapped = true;
        scene.mCulled = [&](unsigned int frame) {
            GpuSceneVkFixture::Cluster cluster;
            cluster.mProjection = osg::Matrixd::perspective(90.0, 1.0, 1.0, 100.0);
            cluster.mScreenRes = osg::Vec2f(static_cast<float>(sWidth), static_cast<float>(sHeight));
            cluster.mFar = 100.f;
            cluster.mGrid = osg::Vec3i(1, 1, 1);
            cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
            cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
            cluster.mMaskFrame = frame;
            cluster.mMasks.assign(1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords
                    + std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords,
                0u);
            cluster.mMasks.push_back(mapped ? 1u << Vulkan::Bindings::sShadowSlots : 0u);
            cluster.mLightIds.push_back(1);
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(at, 1.f);
            light.mDiffuse = osg::Vec4f(1.f, 1.f, 1.f, 1.f);
            light.mAmbient = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
            light.mSpecular = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
            light.mConstant = 1.f;
            light.mRadius = 1.5f;
            cluster.mLights.push_back(light);
            EXPECT_TRUE(GpuSceneVkFixture::setCluster(
                *scene.mScene.mScene, frame, scene.mView->getCamera(), std::move(cluster)));
        };
        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
        const auto freeKeys = [&] {
            const auto keys = device.mGraphics->keys();
            return std::count_if(keys.begin(), keys.end(),
                [](const Clockwork::PipelineKey& key) { return key.mBlend && !key.mDepthOnly && !key.mLocalWorld; });
        };
        // The mapped light's sphere meets the bound, not the quad.
        at = osg::Vec3f(12.f, 0.f, -10.f);
        const auto reached = scene.render(value, targets, true);
        ASSERT_TRUE(scene.stores());
        ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(30)));
        EXPECT_TRUE(std::any_of(device.mTwins.begin(), device.mTwins.end(), [](const auto& entry) {
            return entry.second != nullptr && (entry.second->mFragmentConstants & (1u << 10)) != 0;
        }));
        EXPECT_EQ(freeKeys(), 0);
        EXPECT_TRUE(std::any_of(
            device.mLayerWorld.begin(), device.mLayerWorld.end(), [](std::uint8_t world) { return world != 0; }));
        at = osg::Vec3f(20.f, 0.f, -10.f);
        EXPECT_EQ(scene.render(value, targets, true), reached);
        ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(30)));
        EXPECT_GT(freeKeys(), 0);
        // The prepared world-free pipeline draws the same pixels.
        EXPECT_EQ(scene.render(value, targets, true), reached);
        at = osg::Vec3f(12.f, 0.f, -10.f);
        mapped = false;
        EXPECT_EQ(scene.render(value, targets, true), reached);
        EXPECT_TRUE(std::all_of(
            device.mLayerWorld.begin(), device.mLayerWorld.end(), [](std::uint8_t world) { return world == 0; }));
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_world_free_stores)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "no layer stores";
        LayerScene scene(value, shadowDefines(1));
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = "1";
        const auto program
            = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        const auto surface = makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; });
        const auto materials = collectMaterials(
            *surface.mRoot, scene.mScene.mShaders, scene.mScene.mScene->getMaterialMode(), true, false, {}, true);
        ASSERT_EQ(materials.size(), 1u);
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
        auto& table = *scene.mScene.mScene->pipelines();
        // The startup scan may run before any frame stores layers.
        device.mLayersActive = false;
        ASSERT_TRUE(scene.mScene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(60)));
        device.mLayersActive = true;
        const GpuScene::Id id
            = GpuSceneVkFixture::bucket(*scene.mScene.mScene, *materials.front().mState, *materials.front().mProgram);
        const GpuSceneVkFixture::Bucket bucket = GpuSceneVkFixture::buckets(*scene.mScene.mScene)[id];
        const std::uint16_t layer = device.layerKind(*scene.mScene.mScene, bucket);
        ASSERT_NE(layer, 0);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.profileKeys(*scene.mScene.mScene, bucket, profile, layer, keys));
        const auto free = std::find_if(keys.begin(), keys.end(), [](const auto& key) { return !key.mKey.mLocalWorld; });
        ASSERT_NE(free, keys.end());
        // Gameplay settle asks for each key; the scan built them.
        const auto misses = Clockwork::CompileScope::misses();
        const auto queued = table.progress().mQueued;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            for (const auto& key : keys)
                EXPECT_NE(table.request(key.mKey, key.mProgram), VK_NULL_HANDLE);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        // The world-free key has a pipeline of its own.
        Clockwork::PipelineKey tested = free->mKey;
        tested.mLocalWorld = true;
        EXPECT_NE(table.find(free->mKey, free->mProgram.get()), table.find(tested, free->mProgram.get()));
    }

    TEST_F(MWRenderGpuSceneVk, reloads_layer_compositors)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const auto root = TestingOpenMW::currentTestDirPath();
        std::filesystem::copy(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders", root,
            std::filesystem::copy_options::recursive);
        const auto fragment = root / "clockwork/layers.frag";
        std::ifstream stream(fragment);
        std::string source{ std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
        const auto end = source.rfind('}');
        ASSERT_NE(end, std::string::npos);
        source.insert(end, "    result.rgb = result.bgr;\n");

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        {
            LayerScene scene(value);
            scene.mScene.mShaders.setShaderPath(root);
            scene.mScene.mShaders.setSpirvCache(root / "cache");
            const auto program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            scene.add(makeLayer(*program, { 1.f, 0.f, 0.f, 0.5f }, 8.f, 8.f, [](float, float) { return -10.f; }));
            Clockwork::PassProfile profile;
            profile.mColourFormat = targets.mColour.mFormat;
            profile.mDepthFormat = targets.mDepth.mFormat;
            scene.mScene.mScene->setPassProfile(profile);
            auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
            const auto materials = collectMaterials(*scene.mSurfaces.front().mRoot, scene.mScene.mShaders,
                scene.mScene.mScene->getMaterialMode(), true, false, {}, true);
            ASSERT_EQ(materials.size(), 1u);
            const auto prepare = [&] {
                value.mRing->begin(0);
                scene.mScene.mScene->setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
                scene.mScene.mScene->prepareCompute(VK_SAMPLE_COUNT_1_BIT);
                scene.mScene.mScene->prepareComposites();
                ASSERT_TRUE(scene.mScene.mScene->prepareMaterials(materials, { &profile, 1 }, VK_FORMAT_D32_SFLOAT));
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
                scene.mScene.mScene->postTwins(true);
                for (unsigned int step = 0; step < 4; ++step)
                {
                    device.rebuildTwins(*scene.mScene.mScene, scene.mScene.mShaders.getDefineGeneration());
                    ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(30)));
                    if (scene.mScene.mScene->twinsCurrent())
                        break;
                }
                ASSERT_TRUE(scene.mScene.mScene->twinsCurrent());
            };
            ASSERT_NO_FATAL_FAILURE(prepare());
            std::vector<std::byte> depth;
            const auto original = scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &depth);
            ASSERT_TRUE(scene.stores());
            ASSERT_LE(distance(colourAt(original, 56, 16), Colour{ 128, 0, 0 }), 1);
            ASSERT_EQ(device.mComposers.size(), 3u);
            const auto prepared = device.mComposers;
            const auto* compiled = device.mComposeProgram.get();
            for (const bool reload : { false, true })
            {
                SCOPED_TRACE(reload);
                const auto generation = scene.mScene.mShaders.getDefineGeneration();
                if (reload)
                {
                    std::ofstream(fragment) << source;
                    std::filesystem::last_write_time(
                        fragment, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));
                    osgViewer::Viewer viewer;
                    scene.mScene.mShaders.triggerShaderReload();
                    scene.mScene.mShaders.update(viewer);
                }
                else
                {
                    auto defines = scene.mScene.mShaders.getGlobalDefines();
                    defines["layerReloadControl"] = "1";
                    scene.mScene.mShaders.setGlobalDefines(defines);
                }
                ASSERT_GT(scene.mScene.mShaders.getDefineGeneration(), generation);
                ASSERT_NO_FATAL_FAILURE(prepare());
                if (!reload)
                {
                    EXPECT_EQ(device.mComposeProgram.get(), compiled);
                    EXPECT_EQ(device.mComposers, prepared);
                }
                const auto misses = Clockwork::CompileScope::misses();
                std::vector<std::byte> drawnDepth;
                {
                    Clockwork::CompileScope gameplay(Clockwork::Compiles::Rejected);
                    const auto pixels = scene.render(value, targets, true, VK_SAMPLE_COUNT_1_BIT, &drawnDepth);
                    EXPECT_LE(
                        distance(colourAt(pixels, 56, 16), reload ? Colour{ 0, 0, 128 } : Colour{ 128, 0, 0 }), 1);
                }
                EXPECT_EQ(drawnDepth, depth);
                EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, writes_sorted_blend_depth)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        // A seen pane, then one too clear for a slot.
        for (const float alpha : { 0.5f, 1.f / 1024.f })
        {
            std::array<std::vector<std::byte>, 2> depths;
            std::array<std::vector<std::byte>, 2> frames;
            for (const bool layers : { false, true })
            {
                LayerScene scene(value);
                osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                ASSERT_NE(program, nullptr);
                // A depth-writing pane before one without.
                scene.add(makeLayer(
                    *program, sBlue, 8.f, 8.f, [](float, float) { return -14.f; }, true, false));
                scene.add(makeLayer(
                    *program, { 1.f, 0.f, 0.f, alpha }, 6.f, 6.f, [](float x, float) { return -10.f + 0.2f * x; }, true,
                    true));
                auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                if (layers)
                {
                    Clockwork::PassProfile profile;
                    profile.mColourFormat = targets.mColour.mFormat;
                    profile.mDepthFormat = targets.mDepth.mFormat;
                    scene.mScene.mScene->setPassProfile(profile);
                    ASSERT_TRUE(device.mComposers.empty());
                    value.mRing->begin(0);
                    scene.mScene.mScene->setLayers(true, sWidth, sHeight, VK_SAMPLE_COUNT_1_BIT);
                    scene.mScene.mScene->prepareComposites();
                    value.mRing->submit({}, {});
                    value.mDevice->waitIdle();
                    ASSERT_TRUE(device.mGraphics->waitDone(std::chrono::seconds(30)));
                    ASSERT_EQ(device.mComposers.size(), 3u);
                    for (const auto& [shape, pipeline] : device.mComposers)
                        ASSERT_NE(pipeline, VK_NULL_HANDLE);
                }
                const auto prepared = device.mComposers;
                frames[layers ? 1 : 0]
                    = scene.render(value, targets, layers, VK_SAMPLE_COUNT_1_BIT, &depths[layers ? 1 : 0]);
                EXPECT_EQ(scene.stores(), layers);
                if (layers)
                {
                    EXPECT_EQ(device.mComposers, prepared);
                }
            }

            std::size_t written = 0;
            for (std::size_t row = 0; row < sHeight; ++row)
                for (std::size_t column = 0; column < sWidth; ++column)
                {
                    const float drawn = depthAt(depths[0], column, row);
                    EXPECT_EQ(depthAt(depths[1], column, row), drawn) << alpha << ':' << column << ',' << row;
                    written += drawn > 0.f;
                }
            EXPECT_GT(written, 100u) << alpha;
            // The sorted pane hides the stored pane behind it.
            const Colour red{ static_cast<int>(std::lround(255.f * alpha)), 0, 0 };
            EXPECT_LE(distance(colourAt(frames[1], 56, 16), red), 1) << alpha;
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, hides_layered_blends_behind_sorted_panes)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        struct Case
        {
            float mDepth;
            bool mPane;
            GLenum mDestination;
            Colour mExpected;
        };
        // Accepted difference from OpenGL: no whole-bin sort.
        const std::array<Case, 5> cases{ {
            // Blends behind a depth-writing sorted pane stay hidden.
            { -14.f, true, GL_ONE_MINUS_SRC_ALPHA, { 128, 0, 0 } },
            { -14.f, true, GL_ONE, { 128, 0, 0 } },
            // In front of it, or without it, they show.
            { -6.f, true, GL_ONE_MINUS_SRC_ALPHA, { 64, 0, 128 } },
            { -6.f, true, GL_ONE, { 128, 0, 128 } },
            { -14.f, false, GL_ONE_MINUS_SRC_ALPHA, { 0, 0, 128 } },
        } };
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const Case& row : cases)
        {
            SCOPED_TRACE(testing::Message() << row.mDepth << ' ' << row.mPane << ' ' << row.mDestination);
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            scene.add(makeLayer(
                *program, sBlue, 8.f, 8.f, [&](float, float) { return row.mDepth; }, true, false, row.mDestination));
            if (row.mPane)
                scene.add(makeLayer(
                    *program, { 1.f, 0.f, 0.f, 0.5f }, 6.f, 6.f, [](float, float) { return -10.f; }, true, true));
            const std::vector<std::byte> frame = scene.render(value, targets, true);
            EXPECT_TRUE(scene.stores());
            const Colour actual = colourAt(frame, 56, 16);
            EXPECT_LE(distance(actual, row.mExpected), 2) << testing::PrintToString(actual);
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_blended_light_past_one)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeFloatTargets(value);
        const auto channel = [](const std::vector<std::byte>& frame, std::size_t index) {
            std::uint16_t half = 0;
            std::memcpy(&half, frame.data() + ((std::size_t{ 16 } * sWidth + 56) * 4 + index) * 2, sizeof(half));
            const int exponent = (half >> 10) & 0x1f;
            return std::ldexp(static_cast<float>((half & 0x3ff) | 0x400), exponent - 25);
        };
        // An added glow, then one laid over the wall.
        for (const GLenum destination : { GLenum{ GL_ONE }, GLenum{ GL_ONE_MINUS_SRC_ALPHA } })
        {
            std::array<std::vector<std::byte>, 2> frames;
            for (const bool layers : { false, true })
            {
                LayerScene scene(value);
                TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                object.mDefines["alphaToCoverage"] = "0";
                object.mDefines["diffuseMap"] = "0";
                object.mDefines["disableNormals"] = "1";
                object.mDefines["softParticles"] = "0";
                object.mDefines["useTreeAnim"] = "0";
                // Lighting past one, as with clamp lighting off.
                object.mDefines["clamp"] = "0";
                osg::ref_ptr<osg::Program> program
                    = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
                ASSERT_NE(program, nullptr);
                scene.add(makeLayer(
                    *program, { 0.2f, 0.2f, 0.2f, 1.f }, 9.f, 9.f, [](float, float) { return -20.f; }, false));
                scene.add(makeLayer(
                    *program, { 1.6f, 0.8f, 0.4f, 0.5f }, 6.f, 6.f, [](float, float) { return -12.f; }, true, false,
                    destination));
                frames[layers ? 1 : 0] = scene.render(value, targets, layers);
                EXPECT_EQ(scene.stores(), layers);
            }
            // Red reaches 1.0 added, 0.9 laid over.
            EXPECT_NEAR(channel(frames[0], 0), destination == GL_ONE ? 1.f : 0.9f, 0.01f);
            for (std::size_t index = 0; index < 3; ++index)
                EXPECT_NEAR(channel(frames[1], index), channel(frames[0], index), 0.01f) << destination << index;
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, draws_later_bins_over_the_layers)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        std::array<std::vector<std::byte>, 2> frames;
        for (const bool layers : { false, true })
        {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            scene.add(makeLayer(*program, sRed, 8.f, 8.f, [](float, float) { return -10.f; }));
            // A sun glare's bin, behind the layer, depth test off.
            TransparencySurface glare = makeLayer(
                *program, { 0.f, 1.f, 0.f, 1.f }, 4.f, 4.f, [](float, float) { return -12.f; }, false);
            osg::StateSet* state = glare.mGeometry->getOrCreateStateSet();
            state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false), osg::StateAttribute::ON);
            state->setRenderBinDetails(MWRender::RenderBin_SunGlare, "RenderBin");
            scene.add(std::move(glare));
            frames[layers ? 1 : 0] = scene.render(value, targets, layers);
            EXPECT_EQ(scene.stores(), layers);
        }
        dropTargets(value, targets);

        // The later bin covers the layer's middle.
        EXPECT_LE(distance(colourAt(frames[0], 56, 16), Colour{ 0, 255, 0 }), 1);
        for (std::size_t row = 0; row < sHeight; ++row)
            for (std::size_t column = 0; column < sWidth; ++column)
                EXPECT_LE(distance(colourAt(frames[1], column, row), colourAt(frames[0], column, row)), 1)
                    << column << ',' << row;
    }

    using Pixel = std::pair<std::uint32_t, std::uint32_t>;

    /// Opaque red in each pixel's first slot, shown if composited.
    void strayLayers(
        VkCommandBuffer commands, const GpuSceneVkFixture::Device& device, const std::vector<Pixel>& pixels)
    {
        VkMemoryBarrier2 memory{};
        memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        memory.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &memory;
        shared().mDevice->commands().pipelineBarrier(commands, &dependency);
        for (const auto& [column, row] : pixels)
            vkCmdFillBuffer(commands, device.mLayerSlots.mBuffer,
                (VkDeviceSize{ row } * device.mLayerWidth + column) * sizeof(std::uint64_t), sizeof(std::uint64_t),
                0xff0000ffu);
        shared().mDevice->commands().pipelineBarrier(commands, &dependency);
    }

    TEST_F(MWRenderGpuSceneVk, composites_only_stored_pixels)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        // Away from every pane; the middle lies between the halves'.
        const std::vector<Pixel> strays{ { 1, 1 }, { 110, 1 }, { 56, 3 }, { 1, 30 }, { 110, 30 }, { 56, 28 },
            { 56, 16 } };
        // Per fragment, then interlocked where offered.
        for (const bool interlock : { false, value.mDevice->caps().mPixelInterlock })
            for (const bool split : { false, true })
                for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
                {
                    SCOPED_TRACE(testing::Message()
                        << "interlock " << interlock << " split " << split << " samples " << samples);
                    // Sorted, stored, then stored over stray slots.
                    std::array<std::vector<std::byte>, 3> frames;
                    for (const bool layers : { false, true })
                    {
                        LayerScene scene(value);
                        GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = interlock;
                        osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                        ASSERT_NE(program, nullptr);
                        const auto surface
                            = [&](const osg::Vec4f& colour, osg::Vec3f centre, osg::Vec2f half, bool blended) {
                                  TransparencySurface result = makeLayer(
                                      *program, colour, half.x(), half.y(), [&](float, float) { return centre.z(); },
                                      blended);
                                  auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
                                  for (osg::Vec3f& vertex : vertices)
                                      vertex += osg::Vec3f(centre.x(), centre.y(), 0.f);
                                  vertices.dirty();
                                  result.mGeometry->dirtyBound();
                                  return result;
                              };
                        scene.add(surface({ 0.f, 1.f, 0.f, 1.f }, { 0.f, 0.f, -10.f }, { 40.f, 40.f }, false));
                        // Beyond the water, then before it.
                        scene.add(surface({ 1.f, 0.f, 0.f, 0.5f }, { -12.f, 0.f, -6.f }, { 3.f, 6.f }, true));
                        if (split)
                        {
                            scene.add(surface({ 0.f, 0.f, 1.f, 0.5f }, { 6.f, 0.f, 6.f }, { 1.5f, 3.f }, true));
                            TransparencySurface water
                                = surface({ 1.f, 0.f, 1.f, 0.5f }, { 0.f, 0.f, 0.f }, { 40.f, 40.f }, true);
                            water.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                                new osg::ColorMask(true, false, true, true), osg::StateAttribute::ON);
                            scene.mScene.mScene->setWaterSurface(water.mGeometry.get());
                            scene.add(std::move(water));
                        }
                        // Over the top strays; stored only while fading.
                        auto actor
                            = makeLayerActor(surface({ 1.f, 1.f, 1.f, 1.f }, { 0.f, 9.f, 8.f }, { 12.f, 3.5f }, false));
                        scene.mScene.mScene->captureActor(*actor, *actor);
                        scene.mScene.mScene->getNode()->addChild(actor);
                        scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
                        scene.mView->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -18.0));
                        const auto render = [&](float fade, const BeforePass& before = {}) {
                            scene.mScene.mScene->setActorFade(*actor, fade);
                            return scene.render(value, targets, layers, samples, nullptr, before);
                        };
                        frames[layers ? 1 : 0] = render(1.f);
                        EXPECT_EQ(scene.stores(), layers);
                        if (!layers)
                            continue;
                        const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                        EXPECT_EQ(device.mLayerSplit, split);
                        // The faded strip widens that frame's rectangles.
                        render(0.5f);
                        frames[2]
                            = render(1.f, [&](VkCommandBuffer commands) { strayLayers(commands, device, strays); });
                    }
                    std::size_t composited = 0;
                    std::size_t unlike = 0;
                    for (std::size_t row = 0; row < sHeight; ++row)
                        for (std::size_t column = 0; column < sWidth; ++column)
                        {
                            composited
                                += distance(colourAt(frames[2], column, row), colourAt(frames[1], column, row)) > 1;
                            unlike += distance(colourAt(frames[1], column, row), colourAt(frames[0], column, row)) > 2;
                        }
                    // Stray slots stay outside every composite.
                    EXPECT_EQ(composited, 0u);
                    // Stored layers land as sorted blending drew them.
                    EXPECT_EQ(unlike, 0u);
                    const Colour floor = colourAt(frames[1], 56, 16);
                    EXPECT_GT(distance(colourAt(frames[1], 28, 16), floor), 64);
                    if (split)
                    {
                        EXPECT_GT(distance(colourAt(frames[1], 84, 16), floor), 64);
                    }
                }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, composites_only_flagged_blocks)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        // Between the panes' blocks, in blocks neither touches.
        const std::vector<Pixel> strays{ { 40, 8 }, { 40, 24 }, { 56, 4 }, { 56, 28 }, { 72, 8 }, { 72, 24 } };
        for (const bool interlock : { false, value.mDevice->caps().mPixelInterlock })
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                SCOPED_TRACE(testing::Message() << "interlock " << interlock << " samples " << samples);
                // Sorted, stored, then stored over stray slots.
                std::array<std::vector<std::byte>, 3> frames;
                for (const bool layers : { false, true })
                {
                    LayerScene scene(value);
                    GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = interlock;
                    osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
                    ASSERT_NE(program, nullptr);
                    const auto surface = [&](const osg::Vec4f& colour, osg::Vec3f centre, osg::Vec2f half,
                                             bool blended) {
                        TransparencySurface result = makeLayer(
                            *program, colour, half.x(), half.y(), [&](float, float) { return centre.z(); }, blended);
                        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
                        for (osg::Vec3f& vertex : vertices)
                            vertex += osg::Vec3f(centre.x(), centre.y(), 0.f);
                        vertices.dirty();
                        result.mGeometry->dirtyBound();
                        return result;
                    };
                    scene.add(surface({ 0.f, 1.f, 0.f, 1.f }, { 0.f, 0.f, -10.f }, { 40.f, 40.f }, false));
                    // Each pane lies within one corner block, either flip.
                    scene.add(surface({ 1.f, 0.f, 0.f, 0.5f }, { -13.7f, -12.f, -6.f }, { 1.7f, 6.f }, true));
                    scene.add(surface({ 0.f, 0.f, 1.f, 0.5f }, { 13.7f, 12.f, -6.f }, { 1.7f, 6.f }, true));
                    scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
                    scene.mView->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -18.0));
                    frames[layers ? 1 : 0] = scene.render(value, targets, layers, samples);
                    EXPECT_EQ(scene.stores(), layers);
                    if (!layers)
                        continue;
                    const GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
                    frames[2] = scene.render(value, targets, layers, samples, nullptr,
                        [&](VkCommandBuffer commands) { strayLayers(commands, device, strays); });
                }
                std::size_t composited = 0;
                std::size_t unlike = 0;
                for (std::size_t row = 0; row < sHeight; ++row)
                    for (std::size_t column = 0; column < sWidth; ++column)
                    {
                        composited += distance(colourAt(frames[2], column, row), colourAt(frames[1], column, row)) > 1;
                        unlike += distance(colourAt(frames[1], column, row), colourAt(frames[0], column, row)) > 2;
                    }
                // Blocks without stores stay out of the composite.
                EXPECT_EQ(composited, 0u);
                // Flagged blocks land as sorted blending drew them.
                EXPECT_EQ(unlike, 0u);
                EXPECT_GT(distance(colourAt(frames[0], 24, 8), colourAt(frames[0], 24, 24)), 64);
            }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, splits_the_water_bins_layers_into_rounds)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        // Water, one layer beside it, one in a loose bin.
        osg::ref_ptr<osg::StateSet> waterState = makeBin(MWRender::RenderBin_DepthSorted, "DepthSortedBin", true);
        osg::ref_ptr<osg::StateSet> nearState = makeBin(MWRender::RenderBin_DepthSorted, "DepthSortedBin", true);
        nearState->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        osg::ref_ptr<osg::StateSet> looseState = makeBin(MWRender::RenderBin_DepthSorted, "DepthSortedBin", false);
        const GpuScene::Id water = GpuSceneVkFixture::bucket(*scene.mScene, *waterState, *program);
        const GpuScene::Id inBin = GpuSceneVkFixture::bucket(*scene.mScene, *nearState, *program);
        const GpuScene::Id loose = GpuSceneVkFixture::bucket(*scene.mScene, *looseState, *program);
        ASSERT_EQ(std::set<GpuScene::Id>({ water, inBin, loose }).size(), 3u);
        for (const GpuScene::Id bucket : { inBin, loose })
            GpuSceneVkFixture::buckets(*scene.mScene)[bucket].mCommandCount = 1;

        osg::ref_ptr<osg::Geometry> surface = makeBound(0.f);
        std::vector<GpuSceneVkFixture::Mesh>& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        meshes.resize(1);
        meshes[0].mGeometry = surface.get();
        meshes[0].mKey = surface.get();
        meshes[0].mIndexCount = 3;
        meshes[0].mVertexCount = 2;
        meshes[0].mGeneration = 1;
        scene.mScene->setWaterSurface(surface.get());
        std::vector<std::vector<GpuSceneVkFixture::Dynamic>> dynamic(1);
        GpuSceneVkFixture::Dynamic item;
        item.mGeometry = surface;
        item.mCenter = osg::Vec3f(50.f, 0.f, -100.f);
        item.mMesh = 0;
        item.mGeneration = 1;
        item.mBucket = water;
        dynamic[0].push_back(std::move(item));

        device.mLayersActive = true;
        device.mLayerable.assign(3, 0);
        device.mLayerable[inBin] = 1;
        device.mLayerable[loose] = 1;
        device.mTally.mMainView = 0;
        value.mRing->begin(0);
        std::vector<std::vector<GpuSceneVkFixture::Item>> items(1);
        EXPECT_TRUE(device.resizeViews(1, 1, 0));
        GpuSceneVkFixture::dynamic(*scene.mScene, dynamic, { osg::Vec4f(-1.f, 0.f, 0.f, 0.f) }, 0, items);
        GpuSceneVkFixture::order(*scene.mScene, items, 0);
        EXPECT_TRUE(GpuSceneVkFixture::stream(*scene.mScene, items));
        device.mOrderedItems = items;
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        using Round = GpuSceneVkFixture::LayerRound;
        const auto rounds = [&](Clockwork::DrawPhase phase) {
            std::vector<GpuSceneVkFixture::Range> ranges;
            GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges, phase);
            std::vector<std::pair<GpuScene::Id, Round>> result;
            result.reserve(ranges.size());
            for (const GpuSceneVkFixture::Range& range : ranges)
                result.emplace_back(range.mBucket, range.mLayer);
            return result;
        };
        using Rounds = std::vector<std::pair<GpuScene::Id, Round>>;
        // Beyond the water before the opaque copy, the rest after.
        EXPECT_EQ(rounds(Clockwork::DrawPhase::BeforeResolve), (Rounds{ { inBin, Round::Far } }));
        EXPECT_EQ(rounds(Clockwork::DrawPhase::AfterResolve),
            (Rounds{ { water, Round::None }, { inBin, Round::Near }, { loose, Round::All } }));
        EXPECT_EQ(rounds(Clockwork::DrawPhase::TransparentDepth),
            (Rounds{ { water, Round::None }, { inBin, Round::None }, { loose, Round::None } }));
    }

    /// Fragment shader invocations between begin and end.
    class Invocations
    {
    public:
        explicit Invocations(Device& value)
            : mDevice(value.mDevice->handle())
        {
            VkQueryPoolCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            info.queryCount = 1;
            info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            if (vkCreateQueryPool(mDevice, &info, nullptr, &mPool) != VK_SUCCESS)
                mPool = VK_NULL_HANDLE;
        }

        ~Invocations() { vkDestroyQueryPool(mDevice, mPool, nullptr); }

        Invocations(const Invocations&) = delete;
        Invocations& operator=(const Invocations&) = delete;

        bool valid() const { return mPool != VK_NULL_HANDLE; }

        void begin(VkCommandBuffer commands) const
        {
            vkCmdResetQueryPool(commands, mPool, 0, 1);
            vkCmdBeginQuery(commands, mPool, 0, 0);
        }

        void end(VkCommandBuffer commands) const { vkCmdEndQuery(commands, mPool, 0); }

        std::uint64_t read() const
        {
            std::uint64_t result = 0;
            if (vkGetQueryPoolResults(mDevice, mPool, 0, 1, sizeof(result), &result, sizeof(result),
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                != VK_SUCCESS)
                return 0;
            return result;
        }

    private:
        VkDevice mDevice = VK_NULL_HANDLE;
        VkQueryPool mPool = VK_NULL_HANDLE;
    };

    TEST_F(MWRenderGpuSceneVk, shades_a_layer_only_on_its_water_side)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        if (!value.mDevice->caps().mPipelineStatistics)
            GTEST_SKIP() << "No pipeline statistics";

        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        const Invocations invocations(value);
        ASSERT_TRUE(invocations.valid());
        // A pane above the water, seen from above.
        const auto shaded = [&](bool layers, bool water, bool pane, VkSampleCountFlagBits samples) -> std::uint64_t {
            LayerScene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene.mScene);
            if (program == nullptr)
                return 0;
            scene.add(makeLayer(
                *program, { 0.f, 1.f, 0.f, 1.f }, 10.f, 10.f, [](float, float) { return -2.f; }, false));
            if (pane)
                scene.add(makeLayer(*program, { 0.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return 3.f; }));
            if (water)
            {
                auto surface = makeLayer(*program, { 1.f, 0.f, 1.f, 0.5f }, 8.f, 8.f, [](float, float) { return 0.f; });
                surface.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
                    new osg::ColorMask(true, false, true, true), osg::StateAttribute::ON);
                scene.mScene.mScene->setWaterSurface(surface.mGeometry.get());
                scene.add(std::move(surface));
            }
            scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
            scene.mView->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -18.0));
            scene.render(
                value, targets, layers, samples, nullptr,
                [&](VkCommandBuffer commands) { invocations.begin(commands); },
                [&](VkCommandBuffer commands) { invocations.end(commands); });
            EXPECT_EQ(GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerSplit, water);
            return invocations.read();
        };
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            // Blended once, then stored without and with the water's rounds.
            const std::uint64_t pane = shaded(false, false, true, samples) - shaded(false, false, false, samples);
            const std::uint64_t plain = shaded(true, false, true, samples) - shaded(true, false, false, samples);
            const std::uint64_t split = shaded(true, true, true, samples) - shaded(true, true, false, samples);
            EXPECT_GT(pane, 0u) << samples;
            // The round beyond the water shades none of it.
            EXPECT_LT(split, plain + pane / 4) << samples << " pane " << pane << " plain " << plain;
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, sorts_moving_depth_writers)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            LayerScene scene(value);
            auto program = makeColdProgram(scene.mScene);
            ASSERT_NE(program, nullptr);
            scene.add(makeLayer(
                *program, { 0.f, 0.25f, 0.f, 1.f }, 50.f, 50.f, [](float, float) { return -30.f; }, false));
            scene.add(makeLayer(
                *program, sRed, 20.f, 20.f, [](float x, float) { return -12.f + 0.25f * x; }, true, true));
            scene.add(makeLayer(
                *program, sBlue, 20.f, 20.f, [](float x, float) { return -12.f - 0.25f * x; }, true, true));
            // A stored glow in front keeps the composite.
            auto glow = makeLayer(
                *program, { 0.f, 0.1f, 0.f, 0.5f }, 1.f, 1.f, [](float, float) { return -6.f; }, true, false, GL_ONE);
            for (osg::Vec3f& vertex : *static_cast<osg::Vec3Array*>(glow.mGeometry->getVertexArray()))
                vertex.y() += 3.f;
            glow.mGeometry->dirtyBound();
            scene.add(std::move(glow));
            scene.mView = makeDepthView(*scene.mScene.mScene->getNode());
            for (const bool reverse : { false, true })
                for (int step = -8; step <= 8; ++step)
                {
                    const float eye = static_cast<float>(reverse ? -step : step);
                    SCOPED_TRACE(testing::Message() << samples << ',' << eye << ',' << reverse);
                    scene.mView->setViewMatrix(osg::Matrixd::translate(-eye, 0.f, 0.f));
                    // Depth-writing panes draw as the sorted path draws them.
                    const auto sorted = scene.render(value, targets, false, samples);
                    const auto frame = scene.render(value, targets, true, samples);
                    std::size_t apart = 0;
                    for (std::size_t row = 0; row < sHeight; ++row)
                        for (std::size_t column = 0; column < sWidth; ++column)
                            apart += distance(colourAt(frame, column, row), colourAt(sorted, column, row)) > 2;
                    EXPECT_EQ(apart, 0u);
                    EXPECT_GT(colourAt(frame, 56, 16)[0] + colourAt(frame, 56, 16)[2], 100);
                }
        }
        dropTargets(value, targets);
    }

    void checkParticleLayers(GLenum source, GLenum destination, bool soft, bool interlock = true)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            for (const unsigned int paneKind : { 0u, 1u, 2u })
                for (const bool inFront : { false, true })
                    for (const bool reverse : { false, true })
                    {
                        const float alpha = source == GL_ONE ? 1.f : 0.25f * (soft ? 0.845f : 1.f);
                        SCOPED_TRACE(testing::Message()
                            << samples << ',' << source << ',' << destination << ',' << soft << ',' << paneKind << ','
                            << inFront << ',' << reverse << ',' << interlock);
                        std::array<std::vector<std::byte>, 2> frames;
                        for (const bool layers : { false, true })
                        {
                            LayerScene scene(value);
                            GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = interlock;
                            scene.mReadsDepth = soft;
                            auto cold = makeColdProgram(scene.mScene);
                            ASSERT_NE(cold, nullptr);
                            scene.add(makeLayer(
                                *cold, { 0.2f, 0.4f, 0.6f, 1.f }, 50.f, 50.f, [](float, float) { return -30.f; },
                                false));
                            scene.add(makeLayer(
                                *cold, { 0.f, 0.5f, 0.f, 1.f }, 0.6f, 0.6f, [](float, float) { return -4.f; }, false));
                            auto glow = makeLayer(
                                *cold, { 0.f, 0.1f, 0.f, 0.5f }, 1.f, 1.f, [](float, float) { return -20.f; }, true,
                                false, GL_ONE);
                            for (osg::Vec3f& vertex : *static_cast<osg::Vec3Array*>(glow.mGeometry->getVertexArray()))
                                vertex.x() += 12.f;
                            glow.mGeometry->dirtyBound();
                            scene.add(std::move(glow));
                            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                            object.mDefines["particle"] = "1";
                            object.mDefines["diffuseMap"] = "0";
                            object.mDefines["disableNormals"] = "1";
                            object.mDefines["softParticles"] = soft ? "1" : "0";
                            object.mDefines["alphaToCoverage"] = "0";
                            const auto program = scene.mScene.mShaders.getProgram(
                                "objects", object.mDefines, nullptr, {}, object.mCapabilities);
                            ASSERT_NE(program, nullptr);
                            auto surface = makeLayer(
                                *program, { 0.6f, 0.2f, 0.1f, 0.25f }, 8.f, 8.f, [](float, float) { return -12.f; });
                            auto* state = surface.mGeometry->getOrCreateStateSet();
                            state->addUniform(new osg::Uniform("particleSize", 8.f));
                            state->addUniform(new osg::Uniform("particleFade", false));
                            state->addUniform(new osg::Uniform("softFalloffDepth", 100.f));
                            state->setAttributeAndModes(new osg::BlendFunc(source, destination));
                            osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
                            particles->setCullingActive(false);
                            particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
                            particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
                            particles->setUseVertexArray(false);
                            particles->setUseShaders(false);
                            particles->setStateSet(state);
                            osgParticle::Particle& shape = particles->getDefaultParticleTemplate();
                            shape.setShape(osgParticle::Particle::QUAD);
                            shape.setLifeTime(100.f);
                            shape.setSizeRange(osgParticle::rangef(8.f, 8.f));
                            shape.setAlphaRange(osgParticle::rangef(1.f, 1.f));
                            shape.setColorRange(
                                osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, 1.f), osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
                            particles->createParticle(nullptr);
                            osg::ref_ptr<osg::Geode> geode = new osg::Geode;
                            geode->addDrawable(particles);
                            osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater
                                = new osgParticle::ParticleSystemUpdater;
                            updater->addParticleSystem(particles);
                            osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform;
                            // Keep the particle outside the sheet's soft crossing.
                            root->setMatrix(osg::Matrixd::translate(0.f, 0.f, inFront ? (soft ? -5.f : -6.f) : -12.f));
                            root->addChild(geode);
                            root->addChild(updater);
                            const auto addPane = [&] {
                                auto pane = makeLayer(
                                    *cold, { 0.f, 0.f, 0.8f, paneKind == 2 ? 1.f : 0.5f }, 6.4f, 6.4f,
                                    [](float, float) { return -8.f; }, paneKind != 2, paneKind != 0);
                                if (paneKind == 2)
                                {
                                    auto actor = makeLayerActor(pane);
                                    scene.mScene.mScene->captureActor(*actor, *actor);
                                    scene.mScene.mScene->getNode()->addChild(actor);
                                    scene.mScene.mScene->setActorFade(*actor, 0.5f);
                                }
                                else
                                    scene.add(std::move(pane));
                            };
                            if (reverse)
                                addPane();
                            scene.mScene.mScene->capture(*root, GpuProducer::Animation);
                            scene.mScene.mScene->getNode()->addChild(root);
                            if (!reverse)
                                addPane();
                            frames[layers ? 1 : 0] = scene.render(value, targets, layers, samples);
                        }
                        const std::array<float, 3> particle{ 0.6f, 0.2f, 0.1f };
                        const bool multiply = source == GL_DST_COLOR || destination == GL_SRC_COLOR;
                        const auto expectedFor = [&](bool drawn) {
                            std::array<float, 3> expected{ 0.2f, 0.4f, 0.6f };
                            const auto blendParticle = [&] {
                                for (std::size_t channel = 0; channel < expected.size(); ++channel)
                                    expected[channel] = multiply ? expected[channel] * particle[channel]
                                                                 : particle[channel] * alpha
                                            + expected[channel] * (destination == GL_ONE ? 1.f : 1.f - alpha);
                            };
                            if (!inFront && drawn)
                                blendParticle();
                            for (std::size_t channel = 0; channel < expected.size(); ++channel)
                                expected[channel] = expected[channel] * 0.5f + (channel == 2 ? 0.4f : 0.f);
                            if (inFront)
                                blendParticle();
                            return Colour{ static_cast<int>(std::lround(expected[0] * 255.f)),
                                static_cast<int>(std::lround(expected[1] * 255.f)),
                                static_cast<int>(std::lround(expected[2] * 255.f)) };
                        };
                        for (std::size_t arm = 0; arm < frames.size(); ++arm)
                        {
                            SCOPED_TRACE(arm);
                            // A stored multiply behind a sorted pane stays hidden.
                            const Colour colour = expectedFor(arm == 0 || !multiply || paneKind != 1);
                            const auto actual = colourAt(frames[arm], 35, 16);
                            EXPECT_LE(distance(actual, colour), 2)
                                << testing::PrintToString(actual) << " expected " << testing::PrintToString(colour);
                            EXPECT_LE(distance(colourAt(frames[arm], 56, 16), Colour{ 0, 128, 0 }), 1);
                        }
                    }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, softens_particle_layer_crossings)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";
        const DepthTargets targets = makeTargets(value, sWidth, sHeight, VK_FORMAT_D32_SFLOAT);
        for (const float opacity : { 0.f, 0.01f, 0.5f })
        {
            LayerScene scene(value);
            scene.mReadsDepth = true;
            auto cold = makeColdProgram(scene.mScene);
            ASSERT_NE(cold, nullptr);
            scene.add(makeLayer(
                *cold, { 0.2f, 0.4f, 0.6f, 1.f }, 50.f, 50.f, [](float, float) { return -30.f; }, false));
            scene.add(makeLayer(*cold, { 0.f, 0.f, 0.8f, opacity }, 20.f, 20.f, [](float, float) { return -8.f; }));
            scene.add(makeLayer(*cold, { 0.6f, 0.5f, 0.f, 0.25f }, 50.f, 50.f, [](float, float) { return -16.f; }));
            const auto expected = [](bool inFront, float alpha) {
                std::array<float, 3> result{ 0.3f, 0.425f, 0.45f };
                const auto particle = [&] {
                    const std::array<float, 3> colour{ 0.6f, 0.2f, 0.1f };
                    for (std::size_t channel = 0; channel < result.size(); ++channel)
                        result[channel] = colour[channel] * 0.4225f + result[channel] * 0.5775f;
                };
                if (!inFront)
                    particle();
                for (std::size_t channel = 0; channel < result.size(); ++channel)
                    result[channel] = result[channel] * (1.f - alpha) + (channel == 2 ? 0.8f * alpha : 0.f);
                if (inFront)
                    particle();
                return Colour{ static_cast<int>(std::lround(result[0] * 255.f)),
                    static_cast<int>(std::lround(result[1] * 255.f)),
                    static_cast<int>(std::lround(result[2] * 255.f)) };
            };
            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
            object.mDefines["particle"] = "1";
            object.mDefines["diffuseMap"] = "0";
            object.mDefines["disableNormals"] = "1";
            object.mDefines["softParticles"] = "1";
            object.mDefines["alphaToCoverage"] = "0";
            const auto program
                = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
            ASSERT_NE(program, nullptr);
            auto surface = makeLayer(*program, { 0.6f, 0.2f, 0.1f, 0.5f }, 8.f, 8.f, [](float, float) { return -8.f; });
            auto* state = surface.mGeometry->getOrCreateStateSet();
            state->addUniform(new osg::Uniform("particleSize", 8.f));
            state->addUniform(new osg::Uniform("particleFade", false));
            state->addUniform(new osg::Uniform("softFalloffDepth", 100.f));
            osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
            particles->setCullingActive(false);
            particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
            particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
            particles->setUseVertexArray(false);
            particles->setUseShaders(false);
            particles->setStateSet(state);
            osgParticle::Particle& shape = particles->getDefaultParticleTemplate();
            shape.setShape(osgParticle::Particle::QUAD);
            shape.setLifeTime(100.f);
            shape.setSizeRange(osgParticle::rangef(8.f, 8.f));
            shape.setAlphaRange(osgParticle::rangef(1.f, 1.f));
            shape.setColorRange(osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, 1.f), osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
            particles->createParticle(nullptr);
            osg::ref_ptr<osg::Geode> geode = new osg::Geode;
            geode->addDrawable(particles);
            osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
            updater->addParticleSystem(particles);
            osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform;
            root->addChild(geode);
            root->addChild(updater);
            scene.mScene.mScene->capture(*root, GpuProducer::Animation);
            scene.mScene.mScene->getNode()->addChild(root);
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                std::optional<Colour> previous;
                for (int step = -5; step <= 5; ++step)
                {
                    SCOPED_TRACE(testing::Message() << opacity << ',' << samples << ',' << step);
                    root->setMatrix(osg::Matrixd::translate(0.f, 0.f, -8.f + step * 0.02f));
                    const auto frame = scene.render(value, targets, true, samples);
                    const Colour current = colourAt(frame, 35, 16);
                    if (previous)
                    {
                        EXPECT_LE(distance(current, *previous), 3);
                    }
                    if (opacity <= 0.01f)
                    {
                        EXPECT_LE(distance(current, expected(true, 0.f)), 2);
                    }
                    previous = current;
                }
            }
            for (const bool inFront : { false, true })
            {
                root->setMatrix(osg::Matrixd::translate(0.f, 0.f, inFront ? -5.f : -12.f));
                const auto frame = scene.render(value, targets, true);
                EXPECT_LE(distance(colourAt(frame, 35, 16), expected(inFront, opacity)), 2);
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_alpha)
    {
        checkParticleLayers(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_soft_alpha)
    {
        checkParticleLayers(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, true);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_alpha_add)
    {
        checkParticleLayers(GL_SRC_ALPHA, GL_ONE, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_add)
    {
        checkParticleLayers(GL_ONE, GL_ONE, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_alpha_without_interlock)
    {
        checkParticleLayers(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_alpha_add_without_interlock)
    {
        checkParticleLayers(GL_SRC_ALPHA, GL_ONE, false, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_add_without_interlock)
    {
        checkParticleLayers(GL_ONE, GL_ONE, false, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_multiply)
    {
        checkParticleLayers(GL_ZERO, GL_SRC_COLOR, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_multiply_without_interlock)
    {
        checkParticleLayers(GL_ZERO, GL_SRC_COLOR, false, false);
    }

    TEST_F(MWRenderGpuSceneVk, particles_through_mixed_layers_destination_multiply)
    {
        checkParticleLayers(GL_DST_COLOR, GL_ZERO, false);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_zero_alpha_particles)
    {
        Device& value = shared();
        if (!layersSupported(value))
            GTEST_SKIP() << "No 64-bit fragment atomics";

        // Plain blends meet the scene's float colour unclamped.
        const DepthTargets targets = makeFloatTargets(value);
        struct Case
        {
            GLenum mSource;
            GLenum mDestination;
            bool mDepth;
            bool mSoft;
            float mAlpha;
        };
        // Per fragment, then interlocked where offered.
        const bool interlocked = value.mDevice->caps().mPixelInterlock;
        for (const auto& [interlock, samples] :
            { std::pair{ false, VK_SAMPLE_COUNT_1_BIT }, std::pair{ false, VK_SAMPLE_COUNT_4_BIT },
                std::pair{ interlocked, VK_SAMPLE_COUNT_1_BIT }, std::pair{ interlocked, VK_SAMPLE_COUNT_4_BIT } })
        {
            if ((value.mDevice->caps().mSampleCounts & samples) == 0)
                continue;
            for (const Case item : { Case{ GL_SRC_ALPHA, GL_ONE, false, false, 0.125f },
                     Case{ GL_ONE, GL_ONE, false, false, 0.125f }, Case{ GL_SRC_ALPHA, GL_ONE, true, false, 0.125f },
                     Case{ GL_SRC_ALPHA, GL_ONE, false, true, 0.125f }, Case{ GL_SRC_ALPHA, GL_ONE, false, false, 0.f },
                     Case{ GL_SRC_ALPHA, GL_ONE, false, false, 1.f / 1024.f },
                     Case{ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false, false, 0.125f },
                     Case{ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, true, false, 0.125f },
                     Case{ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false, true, 0.125f },
                     Case{ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false, false, 0.f },
                     Case{ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, false, false, 1.f / 1024.f } })
            {
                SCOPED_TRACE(testing::Message()
                    << interlock << ',' << samples << ',' << item.mSource << ',' << item.mDestination << ','
                    << item.mDepth << ',' << item.mSoft << ',' << item.mAlpha);
                std::array<std::vector<std::byte>, 2> frames;
                std::array<std::vector<std::byte>, 2> depths;
                for (const bool particle : { false, true })
                {
                    LayerScene scene(value);
                    GpuSceneVkFixture::device(*scene.mScene.mScene).mLayerInterlock = interlock;
                    osg::ref_ptr<osg::Program> cold = makeColdProgram(scene.mScene);
                    ASSERT_NE(cold, nullptr);
                    scene.add(makeLayer(
                        *cold, { 0.f, 0.125f, 0.f, 1.f }, 50.f, 50.f, [](float, float) { return -30.f; }, false));
                    TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
                    object.mDefines["particle"] = particle ? "1" : "0";
                    object.mDefines["diffuseMap"] = "1";
                    object.mDefines["alphaFunc"] = "519";
                    object.mDefines["alphaToCoverage"] = "0";
                    object.mDefines["disableNormals"] = "1";
                    object.mDefines["softParticles"] = item.mSoft ? "1" : "0";
                    object.mDefines["clamp"] = "0";
                    for (const char* define : { "simpleLighting", "forcePPL", "localShadows", "shadows_enabled",
                             "surfaceWeather", "skyLight", "skyVisibility", "ambientOcclusion", "useTreeAnim",
                             "exponentialFog", "radialFog", "aerialPerspective", "skyBlending" })
                        object.mDefines[define] = "0";
                    const auto program = scene.mScene.mShaders.getProgram(
                        "objects", object.mDefines, nullptr, {}, object.mCapabilities);
                    ASSERT_NE(program, nullptr);
                    // Over blends stay within the layered store's range of eight.
                    const float red = item.mDestination == GL_ONE ? 128.f : 8.f;
                    auto pane = makeLayer(
                        *program, { red, 0.f, 0.f, item.mAlpha }, 8.f, 8.f,
                        [](float x, float) { return -12.f + x * 0.15f; }, true, item.mDepth, GL_ONE);
                    osg::StateSet* state = pane.mGeometry->getOrCreateStateSet();
                    state->setAttributeAndModes(
                        new osg::BlendFunc(item.mSource, item.mDestination), osg::StateAttribute::ON);
                    osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(8, 1, GL_RGBA,
                        { 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 1, 255, 255, 255, 1, 255, 255, 255, 128,
                            255, 255, 255, 128, 255, 255, 255, 255, 255, 255, 255, 255 }));
                    texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR);
                    texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::LINEAR);
                    state->setTextureAttributeAndModes(0, texture, osg::StateAttribute::ON);
                    state->addUniform(new osg::Uniform("diffuseMap", 0));
                    state->addUniform(new osg::Uniform("particleSize", 8.f));
                    state->addUniform(new osg::Uniform("particleFade", true));
                    state->addUniform(new osg::Uniform("softFalloffDepth", 100.f));
                    scene.add(std::move(pane));
                    scene.add(makeLayer(
                        *cold, sBlue, 6.4f, 6.4f, [](float, float) { return -8.f; }, true));
                    scene.add(makeLayer(
                        *cold, { 0.f, 0.5f, 0.f, 1.f }, 0.6f, 0.6f, [](float, float) { return -4.f; }, false));
                    const std::size_t at = particle ? 1 : 0;
                    frames[at] = roundColour(scene.render(
                        value, targets, true, samples, samples == VK_SAMPLE_COUNT_1_BIT ? &depths[at] : nullptr));
                    EXPECT_TRUE(scene.stores());
                }
                ASSERT_EQ(frames[0].size(), frames[1].size());
                std::size_t differences = 0;
                std::size_t redPixels = 0;
                int largest = 0;
                for (std::size_t row = 0; row < sHeight; ++row)
                    for (std::size_t column = 0; column < sWidth; ++column)
                    {
                        const int error = distance(colourAt(frames[0], column, row), colourAt(frames[1], column, row));
                        redPixels += colourAt(frames[0], column, row)[0] != 0;
                        largest = std::max(largest, error);
                        differences += error != 0;
                    }
                if (item.mSource == GL_SRC_ALPHA
                    && (item.mAlpha == 0.f
                        || (item.mDestination == GL_ONE_MINUS_SRC_ALPHA && item.mAlpha == 1.f / 1024.f)))
                    EXPECT_EQ(redPixels, 0u);
                else
                    EXPECT_GT(redPixels, 10u);
                // Layers round colour to eight bits; plain blends do not.
                EXPECT_LE(largest, 2) << differences << " pixels differ";
                if (samples == VK_SAMPLE_COUNT_1_BIT)
                {
                    EXPECT_EQ(depths[0], depths[1]);
                }
            }
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, skips_glow_local_losses)
    {
        Device& value = shared();

        LayerScene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        for (const auto& [define, setting] : { std::pair{ "particle", "1" }, std::pair{ "additiveBlending", "1" },
                 std::pair{ "localShadows", "1" }, std::pair{ "particlePointLighting", "1" },
                 std::pair{ "simpleLighting", "0" }, std::pair{ "forcePPL", "0" } })
            object.mDefines[define] = setting;
        const auto program
            = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        const Shader::SpirvCompiler compiler;
        // Stored or in front, additive particles skip local shadow losses.
        for (const std::uint16_t layer :
            { std::uint16_t{ 0 }, std::uint16_t{ 2 }, std::uint16_t{ GpuSceneVkFixture::Device::sLayerFront | 2 } })
        {
            SCOPED_TRACE(layer);
            const auto twin = device.twin(*scene.mScene.mScene, *program, false, false, false, false, {}, layer);
            ASSERT_NE(twin, nullptr);
            for (const auto& [stage, call] :
                { std::pair{ Shader::SpirvStage::Vertex, "particleShadowLoss(screenCoord," },
                    std::pair{ Shader::SpirvStage::Fragment, "localLightingLoss(gl_FragCoord.xy," } })
            {
                const std::optional<std::string> source = scene.mScene.mShaders.getSpirvSource(*twin, stage);
                ASSERT_TRUE(source.has_value());
                std::optional<std::string> tokens = compiler.preprocess(stage, twin->mTarget, *source);
                ASSERT_TRUE(tokens.has_value());
                std::erase_if(*tokens, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
                EXPECT_EQ(tokens->find(call) != std::string::npos, layer == 0) << call;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, demotes_dropped_front_texels)
    {
        Device& value = shared();

        LayerScene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene.mScene);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        for (const auto& [define, setting] : { std::pair{ "particle", "1" }, std::pair{ "softParticles", "1" },
                 std::pair{ "diffuseMap", "1" }, std::pair{ "alphaToCoverage", "0" }, std::pair{ "forcePPL", "1" } })
            object.mDefines[define] = setting;
        const auto program
            = scene.mScene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        const Shader::SpirvCompiler compiler;
        const bool older = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12;
        using Front = GpuSceneVkFixture::Device;
        // Drops precede lighting; the fallback discards at the end.
        for (const int kind : { 1, 2 })
            for (const bool demote : { false, true })
            {
                const auto layer
                    = static_cast<std::uint16_t>(kind | Front::sLayerFront | (demote ? Front::sLayerDemote : 0));
                SCOPED_TRACE(layer);
                const auto twin = device.twin(*scene.mScene.mScene, *program, false, false, false, false, {}, layer);
                ASSERT_NE(twin, nullptr);
                const std::optional<std::string> source
                    = scene.mScene.mShaders.getSpirvSource(*twin, Shader::SpirvStage::Fragment);
                ASSERT_TRUE(source.has_value());
                std::optional<std::string> tokens
                    = compiler.preprocess(Shader::SpirvStage::Fragment, twin->mTarget, *source);
                ASSERT_TRUE(tokens.has_value());
                std::erase_if(*tokens, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
                const std::size_t main = tokens->find("voidmain(){");
                ASSERT_NE(main, std::string::npos);
                const std::string body = tokens->substr(main);
                const std::size_t lighting = body.find("doLighting(");
                ASSERT_NE(lighting, std::string::npos);
                const bool early = !older || demote;
                const std::string drop
                    = std::string(kind == 1 ? "if(osg_FragColor.a<0.5/255.0)" : "if(osg_FragColor.a==0.0)")
                    + (older ? "demote;" : "discard;");
                EXPECT_EQ(body.find(drop) < lighting, early) << drop;
                EXPECT_EQ(tokens->find("if(openmwDiscard)discard;") != std::string::npos, !early);
                if (kind == 1)
                {
                    EXPECT_EQ(body.find("osg_FragColor.a*=calcSoftParticleFade(") < lighting, early);
                }
            }
    }
}
