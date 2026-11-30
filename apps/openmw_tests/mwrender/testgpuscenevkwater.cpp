#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/blockrecord.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>

#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcache.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/ClipNode>
#include <osg/ClipPlane>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Program>
#include <osg/Texture2D>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::uint32_t sWaterWidth = 64;
    constexpr std::uint32_t sWaterHeight = 32;

    /// A blended quad in the water's bin.
    TransparencySurface makeWaterSurface(osg::Program& program, float x, float z)
    {
        TransparencySurface result = makeColdSurface(program, 0.f, 1.f);
        placeSurface(result, x, z);
        osg::StateSet* state = result.mGeometry->getOrCreateStateSet();
        state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
        state->setRenderBinDetails(10, "DepthSortedBin");
        return result;
    }

    /// Scene values both kinds of pass share.
    Clockwork::DrawPass makePass()
    {
        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 0.3f, 0.3f, 0.3f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 1000.f;
        pass.mScene.mFogEnd = 2000.f;
        pass.mScene.mUnderwaterFogStart = 1000.f;
        pass.mScene.mUnderwaterFogEnd = 2000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 100.f;
        return pass;
    }

    Clockwork::DrawPass makeWaterPass(const DepthTargets& targets)
    {
        Clockwork::DrawPass pass = makePass();
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        return pass;
    }

    struct WaterFrame
    {
        std::vector<std::byte> mColour;
        std::vector<std::byte> mOpaque;
        std::uint32_t mDraws = 0;
    };

    /// One main pass; the opaque colour starts magenta.
    WaterFrame renderWaterFrame(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, const DepthTargets& targets, const Vulkan::ImageHandle& opaque,
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT)
    {
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, opaque.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue magenta{};
        magenta.float32[0] = 1.f;
        magenta.float32[2] = 1.f;
        magenta.float32[3] = 1.f;
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(commands, opaque.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);
        imageBarrier(
            commands, opaque.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        const Clockwork::DrawPass pass = makeWaterPass(targets);
        const VkClearColorValue clear{};
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(value, targets, samples);
        const Clockwork::MainSamples drawn = sampled.samples();
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, clear, pass, false,
            false, &opaque, nullptr, samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr);
        const std::uint32_t draws = GpuSceneVkFixture::drawCount(*scene.mScene);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        const std::uint32_t bytes = targets.mColour.mWidth * targets.mColour.mHeight * 4;
        WaterFrame result;
        result.mColour = readLevel(value, next, targets.mColour, 0, bytes);
        result.mOpaque = readLevel(value, next, opaque, 0, bytes);
        result.mDraws = draws;
        dropSampledTargets(value, sampled);
        return result;
    }

    std::array<int, 4> pixel(const std::vector<std::byte>& pixels, std::size_t column, std::size_t row)
    {
        std::array<int, 4> result{};
        for (std::size_t channel = 0; channel < result.size(); ++channel)
            result[channel] = std::to_integer<int>(pixels[(row * sWaterWidth + column) * 4 + channel]);
        return result;
    }

    /// Above one sample the first half resolves it.
    void expectOpaqueColour(VkSampleCountFlagBits samples)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        osg::ref_ptr<osg::Program> water = makeWaterProgram(scene, true);
        ASSERT_NE(cold, nullptr);
        ASSERT_NE(water, nullptr);
        TransparencySurface floor = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(floor, 0.f, -20.f, -0.8f, 0.8f);
        TransparencySurface surface = makeWaterSurface(*water, 0.f, -10.f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(floor.mRoot);
        captured->addChild(surface.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Water);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        view->setViewport(0, 0, sWaterWidth, sWaterHeight);

        const DepthTargets targets = makeTargets(value, sWaterWidth, sWaterHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions options;
        options.mFormat = targets.mColour.mFormat;
        options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        options.mWidth = sWaterWidth;
        options.mHeight = sWaterHeight;
        const Vulkan::ImageHandle opaque = Vulkan::createTarget(*value.mDevice, options, "water test opaque colour");
        constexpr std::size_t column = sWaterWidth / 2;
        constexpr std::size_t row = sWaterHeight / 2;

        // Without water nothing reads the copy.
        surface.mRoot->setNodeMask(0);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const WaterFrame dry = renderWaterFrame(value, scene, *view, 0, 0, targets, opaque, samples);
        const std::array<int, 4> floorColour = pixel(dry.mColour, column, row);
        EXPECT_EQ(pixel(dry.mOpaque, column, row), (std::array<int, 4>{ 255, 0, 255, 255 }));

        surface.mRoot->setNodeMask(~0u);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const WaterFrame wet = renderWaterFrame(value, scene, *view, 1, 1, targets, opaque, samples);
        const std::array<int, 4> copied = pixel(wet.mOpaque, column, row);
        for (std::size_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(copied[channel], floorColour[channel], 1) << channel;
        // The water drew over the copied floor.
        EXPECT_EQ(wet.mDraws, dry.mDraws + 1);

        Vulkan::destroyTarget(*value.mDevice, opaque);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, copies_the_opaque_colour_under_the_water)
    {
        expectOpaqueColour(VK_SAMPLE_COUNT_1_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, resolves_the_opaque_colour_under_the_water)
    {
        expectOpaqueColour(VK_SAMPLE_COUNT_4_BIT);
    }

    void expectReflectionVisibility(VkSampleCountFlagBits samples)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        osg::ref_ptr<osg::Program> water = makeWaterProgram(scene, true);
        ASSERT_NE(cold, nullptr);
        ASSERT_NE(water, nullptr);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mCommand.mHost = true;
        device.mDynamicCommand.mHost = true;
        for (auto& arena : device.mReflectionSamples)
            arena.mHost = true;
        osg::Group* const root = scene.mScene->getNode();

        // Static ordered and unordered commands must both return.
        for (float alpha : { 1.f, 0.5f })
        {
            TransparencySurface surface = makeColdSurface(*cold, 0.f, alpha);
            placeSurface(surface, alpha == 1.f ? -0.6f : 0.6f, -12.f);
            if (alpha < 1.f)
            {
                osg::StateSet* state = surface.mGeometry->getOrCreateStateSet();
                state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
                state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
                state->setRenderBinDetails(10, "DepthSortedBin");
            }
            const auto source = scene.mScene->extract(*surface.mRoot, ~0u, false);
            ASSERT_NE(source, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
            osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
                std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
            ASSERT_NE(chunk, nullptr);
            root->addChild(chunk);
        }
        TransparencySurface surface = makeWaterSurface(*water, 0.f, -10.f);
        scene.mScene->setWaterSurface(surface.mGeometry.get());
        TransparencySurface wall = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(wall, 0.f, -5.f, -1.f, 1.f);
        auto& vertices = *static_cast<osg::Vec3Array*>(wall.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            vertex.x() = vertex.x() < 0.f ? -2.f : 2.f;
        vertices.dirty();
        wall.mGeometry->dirtyBound();
        osg::ref_ptr<osg::MatrixTransform> blocker = new osg::MatrixTransform;
        blocker->addChild(wall.mRoot);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(surface.mRoot);
        captured->addChild(blocker);
        scene.mScene->capture(*captured, GpuProducer::Water);
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> main = makeDepthView(*root);
        osg::ref_ptr<osgUtil::SceneView> reflection = makeDepthView(*root);
        for (osgUtil::SceneView* view : { main.get(), reflection.get() })
            view->setViewport(0, 0, sWaterWidth, sWaterHeight);
        reflection->getCamera()->setName(std::string(Clockwork::sReflectionCamera));
        scene.mScene->setPrepassCamera(main->getCamera());

        const DepthTargets targets = makeTargets(value, sWaterWidth, sWaterHeight, VK_FORMAT_D32_SFLOAT);
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(value, targets, samples);
        const Vulkan::ImageHandle& depth = samples == VK_SAMPLE_COUNT_1_BIT ? targets.mDepth : sampled.mDepth;
        const Vulkan::ImageHandle* colour
            = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && samples != VK_SAMPLE_COUNT_1_BIT
            ? &sampled.mColour
            : nullptr;
        std::array<std::vector<VkDrawIndexedIndirectCommand>, 3> mainCommands;
        const auto original = device.twin(*scene.mScene, *water);
        ASSERT_NE(original, nullptr);
        const auto source = scene.mShaders.getSpirvSource(*original, Shader::SpirvStage::Vertex);
        ASSERT_TRUE(source.has_value());
        std::vector<std::shared_ptr<Shader::SpirvProgram>> readers;
        constexpr std::array inputs{ Vulkan::Bindings::sPassReflection, Vulkan::Bindings::sPassOpaqueColor,
            Vulkan::Bindings::sPassOpaqueDepth };
        // Alternate coverage, then test an edge inside a pixel.
        for (unsigned int frame = 0; frame < 8 + inputs.size(); ++frame)
        {
            SCOPED_TRACE(frame);
            const std::size_t slot = frame % Vulkan::sFramesInFlight;
            const bool hidden = frame == 0 || frame == 2;
            blocker->setNodeMask(frame == 1 || frame == 3 ? 0 : ~0u);
            blocker->setMatrix(osg::Matrixd::translate(frame == 4 ? -1.96 : 0., 0., 0.));
            scene.mScene->setWaterSurface(frame == 5 ? nullptr : surface.mGeometry.get());
            cullFrame(*root, *main, frame);
            cullFrame(*root, *reflection, frame);
            scene.mScene->sealFrame(frame);
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot);
            ASSERT_EQ(device.mDispatched, 2u);
            Clockwork::DrawPass pass = makeWaterPass(targets);
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            Clockwork::drawPrepass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, depth,
                { sWaterWidth, sWaterHeight }, pass, true, colour);
            pass.mScene.mWireframe = frame == 6;
            if (frame >= 8)
            {
                std::string vertex = *source;
                const std::string position = "gl_Position = modelToClip(vertex);";
                const std::size_t at = vertex.find(position);
                ASSERT_NE(at, std::string::npos);
                vertex.insert(at + position.size(), "\n    gl_Position.x += textureLod(probeInput, vec2(0.5), 0.0).x;");
                vertex.insert(vertex.find("void main("),
                    "layout(set = 2, binding = " + std::to_string(inputs[frame - 8])
                        + ") uniform sampler2D probeInput;\n");
                const auto module = scene.mShaders.compileSpirv(
                    Shader::SpirvStage::Vertex, original->mTarget, vertex, "water-pass-input");
                ASSERT_TRUE(module.has_value());
                ASSERT_TRUE(Clockwork::readsBinding(*module, 2, inputs[frame - 8]));
                std::vector<GpuSceneVkFixture::Range> ranges;
                GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges);
                unsigned int replaced = 0;
                for (const auto& range : ranges)
                {
                    const auto current = device.twin(*scene.mScene, *range.mProgram);
                    if (current == nullptr || current->mTemplate != "compatibility/water")
                        continue;
                    auto reader = std::make_shared<Shader::SpirvProgram>(*current);
                    reader->mVertex = *module;
                    reader->mVertexHash = Shader::makeSpirvKey(
                        Shader::SpirvStage::Vertex, original->mTarget, vertex, Shader::getSpirvCompilerVersion())
                                              .mHash;
                    for (auto& [key, twin] : device.mTwins)
                        if (twin == current)
                            twin = reader;
                    ASSERT_TRUE(Clockwork::readsBinding(
                        device.twin(*scene.mScene, *range.mProgram)->mVertex, 2, inputs[frame - 8]));
                    readers.push_back(std::move(reader));
                    ++replaced;
                }
                ASSERT_GT(replaced, 0u);
            }
            const bool queried = frame != 7 && scene.mScene->probeReflection(pass, depth, colour);
            EXPECT_EQ(queried, frame < 5);
            scene.mScene->suppressReflection(reflection->getCamera());
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();

            if (queried)
            {
                const auto count = mapArena<std::uint64_t>(value, device.mReflectionSamples[slot], 0, 1);
                EXPECT_EQ(count[0] == 0, hidden);
            }
            ASSERT_EQ(device.mOrderedSpans.size(), 2u);
            ASSERT_EQ(device.mDynamicSpans.size(), 2u);
            for (std::uint32_t view = 0; view < 2; ++view)
            {
                std::size_t spanIndex = 0;
                const auto expectSpan = [&](GpuSceneVkFixture::Arena& arena,
                                            std::pair<std::uint32_t, std::uint32_t> span) {
                    ASSERT_GT(span.second, 0u);
                    const auto commands = mapArena<VkDrawIndexedIndirectCommand>(value, arena, span.first, span.second);
                    const bool draws = std::any_of(commands.begin(), commands.end(),
                        [](const auto& command) { return command.instanceCount != 0; });
                    EXPECT_EQ(draws, view == 0 || !hidden);
                    if (view == 0 && frame == 0)
                        mainCommands[spanIndex].assign(commands.begin(), commands.end());
                    if (view == 0 && frame >= 7)
                    {
                        ASSERT_EQ(commands.size(), mainCommands[spanIndex].size());
                        EXPECT_EQ(
                            std::memcmp(commands.data(), mainCommands[spanIndex].data(), commands.size_bytes()), 0);
                    }
                    ++spanIndex;
                };
                expectSpan(device.mCommand, { view * device.mCommandCount, device.mCommandCount });
                if (view == device.mSlabView)
                {
                    // Slab draws take their counts from the slab gates.
                    ASSERT_TRUE(device.mSlabsPacked);
                    const auto gates = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand, device.mSlabGate,
                        std::size_t{ GpuSceneVkFixture::sSlabs } * device.mDepthBucketCount);
                    EXPECT_EQ(std::any_of(gates.begin(), gates.end(),
                                  [](const auto& command) { return command.indexCount != 0; }),
                        !hidden);
                    ++spanIndex;
                }
                else
                    expectSpan(device.mCommand, device.mOrderedSpans[view]);
                expectSpan(device.mDynamicCommand, device.mDynamicSpans[view]);
                // A count is zero exactly when its span is empty.
                ASSERT_GT(device.mBucketCount, 0u);
                const auto statics = mapArena<VkDrawIndexedIndirectCommand>(
                    value, device.mCommand, std::size_t{ view } * device.mCommandCount, device.mCommandCount);
                const auto counts = mapArena<VkDrawIndexedIndirectCommand>(
                    value, device.mCommand, device.gate(view + 1, 0), device.mBucketCount);
                const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
                for (std::uint32_t bucket = 0; bucket < device.mBucketCount; ++bucket)
                {
                    const auto first = statics.begin() + buckets[bucket].mCommandOffset;
                    const auto live
                        = static_cast<std::uint32_t>(std::count_if(first, first + buckets[bucket].mCommandCount,
                            [](const auto& command) { return command.instanceCount != 0; }));
                    // Packed draws count only the live commands.
                    const std::uint32_t whole = live != 0 ? buckets[bucket].mCommandCount : 0u;
                    // The main view draws whole spans.
                    const bool packs = device.mPacks && view != device.mPackMainView;
                    EXPECT_EQ(counts[bucket].indexCount, packs ? live : whole) << bucket;
                    if (!packs || live == 0)
                        continue;
                    // The packed copy keeps the live commands' order.
                    const auto packed = mapArena<VkDrawIndexedIndirectCommand>(value, device.mCommand,
                        std::size_t{ device.mCompactCommand } + std::size_t{ view } * device.mCommandCount
                            + buckets[bucket].mCommandOffset,
                        live);
                    std::vector<VkDrawIndexedIndirectCommand> kept;
                    std::copy_if(first, first + buckets[bucket].mCommandCount, std::back_inserter(kept),
                        [](const auto& command) { return command.instanceCount != 0; });
                    EXPECT_EQ(std::memcmp(kept.data(), packed.data(), packed.size_bytes()), 0) << bucket;
                }
            }
        }
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, restores_reflection_commands)
    {
        expectReflectionVisibility(VK_SAMPLE_COUNT_1_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_multisample_reflection_coverage)
    {
        expectReflectionVisibility(VK_SAMPLE_COUNT_4_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, clamps_a_bucket_beyond_the_far_plane)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDepthClamp)
            GTEST_SKIP() << "no depthClamp";

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // Both lie past the far plane at 100.
        TransparencySurface clamped = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(clamped, -0.5f, -150.f);
        TransparencySurface clipped = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(clipped, 0.5f, -150.f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface* surface : { &clamped, &clipped })
        {
            surface->mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
            captured->addChild(surface->mRoot);
        }
        clamped.mGeometry->getOrCreateStateSet()->setMode(GL_DEPTH_CLAMP, osg::StateAttribute::ON);
        scene.mScene->capture(*captured, GpuProducer::Water);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        view->setViewport(0, 0, sWaterWidth, sWaterHeight);

        const DepthTargets targets = makeTargets(value, sWaterWidth, sWaterHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions options;
        options.mFormat = targets.mColour.mFormat;
        options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sWaterWidth;
        options.mHeight = sWaterHeight;
        const Vulkan::ImageHandle opaque = Vulkan::createTarget(*value.mDevice, options, "water test opaque colour");

        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const WaterFrame frame = renderWaterFrame(value, scene, *view, 0, 0, targets, opaque);
        constexpr std::size_t row = sWaterHeight / 2;
        EXPECT_EQ(pixel(frame.mColour, sWaterWidth / 4, row)[3], 255);
        EXPECT_EQ(pixel(frame.mColour, sWaterWidth * 3 / 4, row)[3], 0);

        Vulkan::destroyTarget(*value.mDevice, opaque);
        dropTargets(value, targets);
    }

    struct RippleImages
    {
        std::vector<std::byte> mFirst;
        std::vector<std::byte> mSecond;
        std::uint32_t mSize = 0;

        float red(const std::vector<std::byte>& image, std::uint32_t column, std::uint32_t row) const
        {
            std::uint16_t bits = 0;
            std::memcpy(&bits, image.data() + (std::size_t{ row } * mSize + column) * 8, sizeof(bits));
            return halfToFloat(bits);
        }

        /// Texels from the centre to the farthest moved height.
        std::uint32_t reach(const std::vector<std::byte>& image) const
        {
            std::uint32_t result = 0;
            for (std::uint32_t column = mSize / 2; column < mSize; ++column)
                if (std::abs(red(image, column, mSize / 2)) > 1e-3f)
                    result = column - mSize / 2;
            return result;
        }
    };

    /// One simulation call, then both images read back.
    RippleImages stepRipples(Device& value, Scene& scene, const Clockwork::RippleStep* step, std::size_t slot)
    {
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        scene.mScene->setRipples(step);
        value.mRing->begin(slot);
        device.mSlotIndex = slot;
        device.simulateRipples();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        RippleImages result;
        if (device.mRipples[0].mImage == VK_NULL_HANDLE)
            return result;
        result.mSize = device.mRipples[0].mWidth;
        const std::uint32_t bytes = result.mSize * result.mSize * 8;
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mFirst = readLevel(
            value, next, device.mRipples[0], 0, bytes, VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_GENERAL);
        result.mSecond = readLevel(
            value, next, device.mRipples[1], 0, bytes, VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_GENERAL);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, steps_the_ripples_between_two_images)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageRippleBlob]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageRippleSimulate]);

        // Without shader water the scene creates no ripple images.
        stepRipples(value, scene, nullptr, 0);
        EXPECT_EQ(device.mRipples[0].mImage, VK_NULL_HANDLE);

        Clockwork::RippleStep step;
        const RippleImages rest = stepRipples(value, scene, &step, 1);
        ASSERT_EQ(rest.mSize, 1024u);
        const auto zero = [](const std::vector<std::byte>& image) {
            return std::all_of(image.begin(), image.end(), [](std::byte byte) { return byte == std::byte{ 0 }; });
        };
        EXPECT_TRUE(zero(rest.mFirst));
        EXPECT_TRUE(zero(rest.mSecond));

        // One emitter of four texels at the centre.
        constexpr float size = 4.f;
        const float centre = static_cast<float>(rest.mSize / 2);
        step.mStep = true;
        step.mCount = 1;
        step.mPositions[0] = osg::Vec4f(centre, centre, size, 0.f);
        const RippleImages first = stepRipples(value, scene, &step, 0);

        // The blob lands in image 1, the wave in 0.
        const auto blob = [&](float x, float y) {
            const float distance = std::sqrt(x * x + y * y);
            const float displace = std::clamp(0.2f * std::abs(distance / size - 1.f) + 0.8f, 0.f, 1.f);
            return displace - 1.f;
        };
        const std::uint32_t row = rest.mSize / 2;
        for (std::uint32_t column = row; column < row + 8; ++column)
            EXPECT_NEAR(first.red(first.mSecond, column, row), blob(static_cast<float>(column - row), 0.f), 2e-3f)
                << column;
        // Springs over the blob: neighbours, height, last height.
        const float neighbours = blob(5.f, 0.f) + blob(3.f, 0.f) + 2.f * blob(4.f, 1.f);
        const float expected = 0.28f * neighbours + 0.8f * blob(4.f, 0.f) - 0.96f * blob(4.f, 0.f);
        EXPECT_NEAR(first.red(first.mFirst, row + 4, row), expected, 5e-3f);

        step.mCount = 0;
        RippleImages later = first;
        for (unsigned int frame = 0; frame < 20; ++frame)
            later = stepRipples(value, scene, &step, frame % Vulkan::sFramesInFlight);
        EXPECT_GT(later.reach(later.mFirst), first.reach(first.mFirst) + 4);
    }

    TEST_F(MWRenderGpuSceneVk, describes_the_reflection_camera)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setName(std::string(Clockwork::sReflectionCamera));
        camera->setRenderOrder(osg::Camera::PRE_RENDER);
        camera->setReferenceFrame(osg::Camera::RELATIVE_RF);
        const osg::Matrixd mirror = osg::Matrixd::scale(1, 1, -1) * osg::Matrixd::translate(0, 0, 8);
        camera->setViewMatrix(mirror);
        camera->setViewport(0, 0, 16, 16);
        osg::StateSet* state = camera->getOrCreateStateSet();
        state->setAttribute(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
        state->addUniform(new osg::Uniform("isReflection", true));
        state->addUniform(new osg::Uniform("maximumShadowMapDistance", 0.25f));
        root->addChild(camera);

        const osg::Matrixd placed = osg::Matrixd::translate(0, 0, 3) * osg::Matrixd::scale(1, 1, -1);
        osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform(placed);
        osg::ref_ptr<osg::ClipNode> clip = new osg::ClipNode;
        clip->addClipPlane(new osg::ClipPlane(0, osg::Plane(0, 0, 1, 0)));
        clip->setCullingActive(false);
        transform->addChild(clip);
        camera->addChild(transform);

        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const osg::Matrixd eye = osg::Matrixd::lookAt(osg::Vec3d(5, -40, 20), osg::Vec3d(0, 0, 0), osg::Vec3d(0, 0, 1));
        view->setViewMatrix(eye);
        cullFrame(*root, *view, 0);

        const osgUtil::RenderStage::RenderStageList& stages = view->getRenderStage()->getPreRenderList();
        ASSERT_EQ(stages.size(), 1u);
        const Clockwork::ViewDesc desc
            = Clockwork::describeView(*stages.front().second, camera->getProjectionMatrix(), view->getCamera());
        EXPECT_TRUE(desc.mReflection);
        EXPECT_TRUE(desc.mMirrored);

        // The cull's plane, moved into the view's eye space.
        osg::Plane expected(0, 0, 1, 0);
        expected.transform(placed * mirror * eye);
        for (int i = 0; i < 4; ++i)
            EXPECT_NEAR(desc.mClipPlane[i], expected[i], 1e-4) << i;

        const auto find = [&](std::string_view name) {
            return std::find_if(desc.mUniforms.begin(), desc.mUniforms.end(),
                [&](const Clockwork::ViewUniform& uniform) { return uniform.mName == name; });
        };
        const auto reflection = find("isReflection");
        ASSERT_NE(reflection, desc.mUniforms.end());
        std::uint32_t flag = 0;
        std::memcpy(&flag, reflection->mValue.data(), sizeof(flag));
        EXPECT_EQ(flag, 1u);
        const auto distance = find("maximumShadowMapDistance");
        ASSERT_NE(distance, desc.mUniforms.end());
        float value = 0.f;
        std::memcpy(&value, distance->mValue.data(), sizeof(value));
        EXPECT_FLOAT_EQ(value, 0.25f);
    }

    struct ViewImages
    {
        Clockwork::ViewTarget mTarget;
        std::vector<std::byte> mPixels;
        std::vector<std::byte> mScene;
        std::vector<std::byte> mShadow;
    };

    /// One view pass into its own target.
    ViewImages renderViewPass(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, Clockwork::DrawPass pass, bool reflection = true, std::vector<std::byte>* depth = nullptr)
    {
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = sWaterWidth;
        options.mHeight = sWaterHeight;
        ViewImages result;
        result.mTarget.mColour = Vulkan::createTarget(*value.mDevice, options, "water test view colour");
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        result.mTarget.mDepth = Vulkan::createTarget(*value.mDevice, options, "water test view depth");

        cullFrame(*view.getSceneData(), view, frame);
        scene.mScene->sealFrame(frame);
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot, true, false);
        pass.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        pass.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        pass.mCamera = view.getCamera();
        pass.mReflection = reflection;
        Clockwork::drawViewPass(value.mDevice->commands(), value.mRing->commands(), *scene.mScene, result.mTarget, pass,
            VkClearColorValue{});
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mPixels = readLevel(value, next, result.mTarget.mColour, 0, sWaterWidth * sWaterHeight * 4);
        if (depth != nullptr)
            *depth = readLevel(value, next, result.mTarget.mDepth, 0, sWaterWidth * sWaterHeight * 4,
                VK_IMAGE_ASPECT_DEPTH_BIT, 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        // The uniform slice this pass wrote.
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const std::byte* const slice
            = static_cast<const std::byte*>(device.mUniform.mMapped) + device.uniformBase(Clockwork::drawView(pass));
        result.mScene.assign(
            slice + GpuSceneVkFixture::Device::sSceneOffset, slice + GpuSceneVkFixture::Device::sSceneOffset + 512);
        result.mShadow.assign(
            slice + GpuSceneVkFixture::Device::sShadowOffset, slice + GpuSceneVkFixture::Device::sShadowOffset + 512);
        Vulkan::destroyTarget(*value.mDevice, result.mTarget.mColour);
        Vulkan::destroyTarget(*value.mDevice, result.mTarget.mDepth);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, mirrors_and_clips_the_reflection_view)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // Culled faces make the winding visible.
        TransparencySurface upper = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(upper, -0.4f, -10.f, 0.1f, 0.8f);
        TransparencySurface lower = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(lower, -0.4f, -10.f, -0.8f, -0.1f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface* surface : { &upper, &lower })
        {
            surface->mGeometry->getOrCreateStateSet()->setMode(
                GL_CULL_FACE, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            captured->addChild(surface->mRoot);
        }
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        view->setViewport(0, 0, sWaterWidth, sWaterHeight);
        // The name gives the camera the reflection's slice.
        view->getCamera()->setName(std::string(Clockwork::sReflectionCamera));

        const auto alpha = [](const ViewImages& images, float x, float y) {
            const std::size_t column = static_cast<std::size_t>(x * sWaterWidth);
            const std::size_t row = static_cast<std::size_t>(y * sWaterHeight);
            return std::to_integer<int>(images.mPixels[(row * sWaterWidth + column) * 4 + 3]);
        };
        // Left of centre; mirrored in x they sit right.
        constexpr float upperRow = 0.25f;
        constexpr float lowerRow = 0.75f;

        Clockwork::DrawPass pass = makePass();
        pass.mScene.mWaterHeight = 7.f;
        const std::array<Clockwork::ViewUniform, 2> uniforms = [] {
            std::array<Clockwork::ViewUniform, 2> result;
            result[0].mName = "isReflection";
            result[0].mBytes = 4;
            result[0].mValue[0] = std::byte{ 1 };
            result[1].mName = "maximumShadowMapDistance";
            result[1].mBytes = 4;
            const float distance = 0.25f;
            std::memcpy(result[1].mValue.data(), &distance, sizeof(distance));
            return result;
        }();

        // Neutral: both quads, no clip.
        const ViewImages neutral = renderViewPass(value, scene, *view, 0, 0, pass);
        EXPECT_EQ(alpha(neutral, 0.3f, upperRow), 255);
        EXPECT_EQ(alpha(neutral, 0.3f, lowerRow), 255);

        view->setViewMatrix(osg::Matrixd::scale(-1, 1, 1));
        // Mirrored without the flag: every face turns away.
        const ViewImages flipped = renderViewPass(value, scene, *view, 1, 1, pass);
        EXPECT_EQ(alpha(flipped, 0.7f, upperRow), 0);
        EXPECT_EQ(alpha(flipped, 0.7f, lowerRow), 0);

        pass.mMirrored = true;
        pass.mClipPlane = osg::Vec4f(0.f, 1.f, 0.f, 0.f);
        pass.mUniforms = uniforms;
        const ViewImages mirrored = renderViewPass(value, scene, *view, 2, 0, pass);
        EXPECT_EQ(alpha(mirrored, 0.7f, upperRow), 255);
        EXPECT_EQ(alpha(mirrored, 0.7f, lowerRow), 0);
        EXPECT_EQ(alpha(mirrored, 0.3f, upperRow), 0);

        view->setViewMatrix(osg::Matrixd::identity());
        pass.mMirrored = false;
        const ViewImages clipped = renderViewPass(value, scene, *view, 3, 1, pass);
        EXPECT_EQ(alpha(clipped, 0.3f, upperRow), 255);
        EXPECT_EQ(alpha(clipped, 0.3f, lowerRow), 0);
        pass.mClipPlane = {};
        const ViewImages restored = renderViewPass(value, scene, *view, 4, 0, pass);
        EXPECT_EQ(alpha(restored, 0.3f, upperRow), 255);
        EXPECT_EQ(alpha(restored, 0.3f, lowerRow), 255);

        // The camera's values win, the frame's fill the rest.
        const auto word = [](const std::vector<std::byte>& block, std::size_t offset) {
            std::uint32_t result = 0;
            std::memcpy(&result, block.data() + offset, sizeof(result));
            return result;
        };
        constexpr std::size_t waterHeight = 132;
        constexpr std::size_t isReflection = 144;
        EXPECT_EQ(word(mirrored.mScene, isReflection), 1u);
        EXPECT_EQ(word(neutral.mScene, isReflection), 0u);
        float height = 0.f;
        std::memcpy(&height, mirrored.mScene.data() + waterHeight, sizeof(height));
        EXPECT_FLOAT_EQ(height, 7.f);
        float distance = 0.f;
        constexpr std::size_t maximumDistance = 384;
        std::memcpy(&distance, mirrored.mShadow.data() + maximumDistance, sizeof(distance));
        EXPECT_FLOAT_EQ(distance, 0.25f);
    }

    /// Adds the water plane to the camera's culling, as ClipCullNode.
    struct WaterCull : osg::NodeCallback
    {
        explicit WaterCull(const osg::Plane& plane)
            : mPlane(plane)
        {
        }

        void operator()(osg::Node* node, osg::NodeVisitor* nv) override
        {
            osgUtil::CullVisitor& cv = static_cast<osgUtil::CullVisitor&>(*nv);
            osg::Polytope& frustum = cv.getProjectionCullingStack().back().getFrustum();
            const osg::Polytope::PlaneList planes = frustum.getPlaneList();
            osg::Plane plane = mPlane;
            plane.transform(*cv.getModelViewMatrix());
            frustum.add(plane);
            traverse(node, nv);
            frustum.set(planes);
        }

        osg::Plane mPlane;
    };

    TEST_F(MWRenderGpuSceneVk, culls_below_the_water_in_the_reflection)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        // The view lowers the world by two to the water.
        constexpr float lift = 2.f;
        TransparencySurface below = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(below, -0.5f, -10.f, -0.8f, -0.2f);
        TransparencySurface crossing = makeColdSurface(*cold, 0.f, 1.f);
        placeSurface(crossing, 0.5f, -10.f, -0.6f, 0.6f);
        // Chunk instances cull with the view's planes.
        osg::Group* root = scene.mScene->getNode();
        for (TransparencySurface* surface : { &below, &crossing })
        {
            auto& vertices = *static_cast<osg::Vec3Array*>(surface->mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                vertex.y() += lift;
            vertices.dirty();
            surface->mGeometry->dirtyBound();
            osg::ref_ptr<osg::Node> chunk = makeBornChunk(scene, *surface);
            ASSERT_NE(chunk, nullptr);
            root->addChild(chunk);
        }
        advanceFadeFrames(*scene.mScene, 1.f);
        osg::ref_ptr<osg::Group> water = new osg::Group;
        water->addCullCallback(new WaterCull(osg::Plane(osg::Vec3d(0, 1, 0), osg::Vec3d(0, lift, 0))));
        water->addChild(root);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*water);
        view->setViewport(0, 0, sWaterWidth, sWaterHeight);
        view->setViewMatrix(osg::Matrixd::translate(0, -lift, 0));
        view->getCamera()->setName(std::string(Clockwork::sReflectionCamera));

        // No clip plane: only the cull removes geometry.
        const ViewImages images = renderViewPass(value, scene, *view, 0, 0, makePass());
        const auto alpha = [&](float x, float y) {
            const std::size_t column = static_cast<std::size_t>(x * sWaterWidth);
            const std::size_t row = static_cast<std::size_t>(y * sWaterHeight);
            return std::to_integer<int>(images.mPixels[(row * sWaterWidth + column) * 4 + 3]);
        };
        EXPECT_EQ(alpha(0.25f, 0.75f), 0) << "below the water";
        EXPECT_EQ(alpha(0.75f, 0.3f), 255) << "crossing, above the water";
        EXPECT_EQ(alpha(0.75f, 0.7f), 255) << "crossing, below the water";
    }

    TEST_F(MWRenderGpuSceneVk, demotes_reflected_fade_holes)
    {
        Device& value = shared();
        auto& caps = const_cast<Vulkan::VulkanCaps&>(value.mDevice->caps());
        ASSERT_TRUE(caps.mHelperDemote);
        struct RestoreDemote
        {
            Vulkan::VulkanCaps& mCaps;
            ~RestoreDemote() { mCaps.mHelperDemote = true; }
        } restore{ caps };
        std::array<ViewImages, 2> images;
        std::array<std::vector<std::byte>, 2> depths;
        for (const bool enabled : { false, true })
        {
            caps.mHelperDemote = enabled;
            Scene scene(value);
            osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
            ASSERT_NE(cold, nullptr);
            TransparencySurface surface = makeColdSurface(*cold, 0.f, 1.f);
            auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
            {
                vertex.x() = vertex.x() < 12.f ? -5.f : 5.f;
                vertex.y() = vertex.y() < 0.f ? -8.f : 8.f;
                vertex.z() = -10.f;
            }
            vertices.dirty();
            surface.mGeometry->dirtyBound();
            osg::ref_ptr<osg::Node> chunk = makeBornChunk(scene, surface);
            ASSERT_NE(chunk, nullptr);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(chunk);
            osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
            view->setViewport(0, 0, sWaterWidth, sWaterHeight);
            view->getCamera()->setName(std::string(Clockwork::sReflectionCamera));
            auto& device = GpuSceneVkFixture::device(*scene.mScene);
            const bool demote = enabled && caps.mEntry == Vulkan::Entry::Vulkan12;
            advanceFadeFrames(*scene.mScene, 0.15f);
            renderViewPass(value, scene, *view, 0, 0, makePass());
            const auto activeKeys = scene.mScene->pipelines()->keys();
            const auto active = std::find_if(
                activeKeys.begin(), activeKeys.end(), [](const Clockwork::PipelineKey& key) { return key.mFadeHoles; });
            ASSERT_NE(active, activeKeys.end());
            const auto selected = std::find_if(device.mTwins.begin(), device.mTwins.end(), [&](const auto& entry) {
                return entry.second != nullptr && entry.second->mFragmentHash == active->mFragment;
            });
            ASSERT_NE(selected, device.mTwins.end());
            const auto original = selected->second;
            auto defines = scene.mShaders.getGlobalDefines();
            for (const auto& [name, text] : original->mDefines)
                defines[name] = text;
            EXPECT_EQ(defines.at("layerDemote"), demote ? "1" : "0");
            EXPECT_EQ(defines.at("orderIndependent"), "0");
            EXPECT_EQ(defines.at("layerFront"), "0");
            auto source = scene.mShaders.getSpirvSource(*original, Shader::SpirvStage::Fragment);
            ASSERT_TRUE(source.has_value());
            // The retained OpenGL branch can contain another macro definition
            // after the Vulkan main. Inject at the live standalone invocation.
            const std::size_t end = source->rfind("\n    OPENMW_FINISH_ALPHA\n");
            ASSERT_NE(end, std::string::npos);
            source->insert(end, R"(
    vec2 curved = passViewPos.xy * passViewPos.xy;
    osg_FragColor.rgb = vec3(clamp(abs(dFdx(curved.x)) * 0.5, 0.0, 1.0),
        clamp(abs(dFdy(curved.y)) * 0.5, 0.0, 1.0), 0.25);
)");
            const auto code = scene.mShaders.compileSpirv(
                Shader::SpirvStage::Fragment, original->mTarget, *source, "reflected fade derivatives");
            ASSERT_TRUE(code.has_value());
            auto probe = std::make_shared<Shader::SpirvProgram>(*original);
            probe->mFragment = *code;
            probe->mFragmentHash = Shader::makeSpirvKey(
                Shader::SpirvStage::Fragment, original->mTarget, *source, Shader::getSpirvCompilerVersion())
                                       .mHash;
            for (auto& [key, twin] : device.mTwins)
                if (twin == original)
                    twin = probe;
            images[enabled] = renderViewPass(value, scene, *view, 1, 1, makePass(), true, &depths[enabled]);
            const auto keys = scene.mScene->pipelines()->keys();
            ASSERT_TRUE(std::any_of(keys.begin(), keys.end(), [&](const Clockwork::PipelineKey& key) {
                return key.mFadeHoles && key.mFragment == probe->mFragmentHash;
            }));
        }
        EXPECT_EQ(images[0].mPixels, images[1].mPixels);
        EXPECT_EQ(depths[0], depths[1]);
        std::size_t covered = 0;
        std::size_t holes = 0;
        int low = 255;
        int high = 0;
        for (std::size_t pixel = 0; pixel < std::size_t{ sWaterWidth } * sWaterHeight; ++pixel)
        {
            float depth = 0.f;
            std::memcpy(&depth, depths[1].data() + pixel * sizeof(depth), sizeof(depth));
            const int alpha = std::to_integer<int>(images[1].mPixels[pixel * 4 + 3]);
            if (alpha == 255)
            {
                ++covered;
                EXPECT_GT(depth, 0.f);
                const int red = std::to_integer<int>(images[1].mPixels[pixel * 4]);
                low = std::min(low, red);
                high = std::max(high, red);
                EXPECT_EQ(std::to_integer<int>(images[1].mPixels[pixel * 4 + 2]), 64);
            }
            else
            {
                ++holes;
                EXPECT_EQ(alpha, 0);
                EXPECT_FLOAT_EQ(depth, 0.f);
            }
        }
        EXPECT_GT(covered, 256u);
        EXPECT_GT(holes, 256u);
        EXPECT_GT(high - low, 32);
    }

    TEST_F(MWRenderGpuSceneVk, fades_statics_in_the_reflection)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        TransparencySurface surface = makeColdSurface(*cold, 0.f, 1.f);
        // Half the view wide, most of it tall.
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = vertex.x() < 12.f ? -5.f : 5.f;
            vertex.y() = vertex.y() < 0.f ? -8.f : 8.f;
            vertex.z() = -10.f;
        }
        vertices.dirty();
        surface.mGeometry->dirtyBound();
        osg::ref_ptr<osg::Node> chunk = makeBornChunk(scene, surface);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        view->setViewport(0, 0, sWaterWidth, sWaterHeight);
        view->getCamera()->setName(std::string(Clockwork::sReflectionCamera));

        // No prepass runs for this view.
        advanceFadeFrames(*scene.mScene, 0.15f);
        const ViewImages half = renderViewPass(value, scene, *view, 0, 0, makePass());
        advanceFadeFrames(*scene.mScene, 1.f);
        const ViewImages whole = renderViewPass(value, scene, *view, 1, 1, makePass());

        std::size_t inside = 0;
        std::size_t covered = 0;
        for (std::size_t at = 3; at < whole.mPixels.size(); at += 4)
        {
            if (std::to_integer<int>(whole.mPixels[at]) != 255)
                continue;
            ++inside;
            if (std::to_integer<int>(half.mPixels[at]) == 255)
                ++covered;
        }
        ASSERT_GT(inside, 256u);
        // Half way through its birth, as the main view.
        EXPECT_NEAR(static_cast<float>(covered) / static_cast<float>(inside), 0.5f, 0.1f);
    }

    TEST_F(MWRenderGpuSceneVk, splits_unprepassed_fade_draws)
    {
        Device& value = shared();

        for (const bool reflection : { false, true })
        {
            Scene scene(value);
            osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
            ASSERT_NE(cold, nullptr);
            // A steady quad left of centre, a born one right.
            const auto place = [](TransparencySurface& surface, float from, float to) {
                auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
                for (osg::Vec3f& vertex : vertices)
                {
                    vertex.x() = vertex.x() < 12.f ? from : to;
                    vertex.y() = vertex.y() < 0.f ? -8.f : 8.f;
                    vertex.z() = -10.f;
                }
                vertices.dirty();
                surface.mGeometry->dirtyBound();
            };
            TransparencySurface steady = makeColdSurface(*cold, 0.f, 1.f);
            place(steady, -9.f, -1.f);
            TransparencySurface born = makeColdSurface(*cold, 0.f, 1.f);
            place(born, 1.f, 9.f);
            osg::ref_ptr<osg::Node> grown = makeBornChunk(scene, steady);
            ASSERT_NE(grown, nullptr);
            advanceFadeFrames(*scene.mScene, 1.f);
            osg::ref_ptr<osg::Node> fresh = makeBornChunk(scene, born);
            ASSERT_NE(fresh, nullptr);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(grown);
            root->addChild(fresh);
            osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
            view->setViewport(0, 0, sWaterWidth, sWaterHeight);
            if (reflection)
                view->getCamera()->setName(std::string(Clockwork::sReflectionCamera));

            advanceFadeFrames(*scene.mScene, 0.15f);
            const ViewImages half = renderViewPass(value, scene, *view, 0, 0, makePass(), reflection);
            EXPECT_TRUE(GpuSceneVkFixture::device(*scene.mScene).splits(0));
            // The steady static draws with the early-depth pipeline.
            const std::vector<Clockwork::PipelineKey> keys = scene.mScene->pipelines()->keys();
            const auto drawn = [&](bool holes) {
                return std::any_of(keys.begin(), keys.end(), [&](const Clockwork::PipelineKey& key) {
                    return key.mColourFormat != VK_FORMAT_UNDEFINED && key.mDepthWrite && key.mFadeHoles == holes;
                });
            };
            EXPECT_TRUE(drawn(false));
            EXPECT_TRUE(drawn(true));
            advanceFadeFrames(*scene.mScene, 1.f);
            const ViewImages whole = renderViewPass(value, scene, *view, 1, 1, makePass(), reflection);

            std::array<std::size_t, 2> inside{};
            std::array<std::size_t, 2> covered{};
            for (std::size_t pixel = 0; pixel < std::size_t{ sWaterWidth } * sWaterHeight; ++pixel)
            {
                const std::size_t at = pixel * 4 + 3;
                if (std::to_integer<int>(whole.mPixels[at]) != 255)
                    continue;
                const std::size_t side = pixel % sWaterWidth < sWaterWidth / 2 ? 0 : 1;
                ++inside[side];
                if (std::to_integer<int>(half.mPixels[at]) == 255)
                    ++covered[side];
            }
            ASSERT_GT(inside[0], 128u);
            ASSERT_GT(inside[1], 128u);
            EXPECT_EQ(covered[0], inside[0]);
            EXPECT_NEAR(static_cast<float>(covered[1]) / static_cast<float>(inside[1]), 0.5f, 0.1f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, caps_the_reflection_at_the_main_view)
    {
        const auto extent = [](VkExtent2D texture, VkExtent2D main) {
            const VkExtent2D result = Clockwork::reflectionExtent(texture, main);
            return std::pair(result.width, result.height);
        };
        EXPECT_EQ(extent({ 2048, 2048 }, { 2560, 1440 }), std::pair(2048u, 1440u));
        EXPECT_EQ(extent({ 2048, 2048 }, { 1280, 720 }), std::pair(1280u, 720u));
        EXPECT_EQ(extent({ 512, 512 }, { 2560, 1440 }), std::pair(512u, 512u));
        EXPECT_EQ(extent({ 2048, 2048 }, { 0, 0 }), std::pair(2048u, 2048u));
    }

    TEST_F(MWRenderGpuSceneVk, fits_the_reflection_screen_to_its_texels)
    {
        const auto uniform = [](std::string name, std::vector<float> values) {
            Clockwork::ViewUniform result;
            result.mName = std::move(name);
            result.mBytes = static_cast<std::uint32_t>(values.size() * sizeof(float));
            std::memcpy(result.mValue.data(), values.data(), result.mBytes);
            return result;
        };
        const auto read = [](const Clockwork::ViewUniform& value, std::size_t component) {
            float result = 0.f;
            std::memcpy(&result, value.mValue.data() + component * sizeof(float), sizeof(float));
            return result;
        };
        // The reflection camera names its whole square texture.
        const std::vector<Clockwork::ViewUniform> camera{ uniform("screenRes", { 2048.f, 2048.f }),
            uniform("near", { 1.f }) };
        const std::vector<Clockwork::ViewUniform> uniforms
            = Clockwork::fitScreenRes(camera, Clockwork::reflectionExtent({ 2048, 2048 }, { 2560, 1440 }));
        ASSERT_EQ(uniforms.size(), 2u);
        EXPECT_EQ(read(uniforms[0], 0), 2048.f);
        EXPECT_EQ(read(uniforms[0], 1), 1440.f);
        EXPECT_EQ(read(uniforms[1], 0), 1.f);
    }

    TEST_F(MWRenderGpuSceneVk, releases_a_view_target_with_its_texture)
    {
        Device& value = shared();

        Clockwork::ViewTargets targets(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        osg::ref_ptr<osg::Texture2D> other = new osg::Texture2D;
        const Clockwork::ViewTarget& first
            = targets.acquire(*texture, 32, 16, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        const Clockwork::ViewTarget& second
            = targets.acquire(*other, 32, 16, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        ASSERT_NE(first.mColour.mImage, VK_NULL_HANDLE);
        EXPECT_EQ(first.mColour.mWidth, 32u);
        EXPECT_NE(first.mColour.mImage, second.mColour.mImage);
        // Views of one size share the depth.
        EXPECT_EQ(first.mDepth.mImage, second.mDepth.mImage);
        EXPECT_EQ(targets.find(texture.get()), &first);
        // The writes must flush while the views live.
        value.mSet->update();

        const osg::Texture* const dead = texture.get();
        texture = nullptr;
        targets.sweep();
        EXPECT_EQ(targets.find(dead), nullptr);
        EXPECT_NE(targets.find(other.get()), nullptr);
    }
}
