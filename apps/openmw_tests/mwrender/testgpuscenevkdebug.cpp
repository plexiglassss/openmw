#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/debugpass.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/guipass.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/statspass.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/debug/debugdraw.hpp>
#include <components/sceneutil/detourdebugdraw.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/Matrixf>
#include <osg/PolygonMode>
#include <osg/Program>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::uint32_t sDebugSize = 8;

    /// A cull view whose debug nodes reach a collector.
    struct DebugScene
    {
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<osg::Group> mDebug = new osg::Group;
        osg::ref_ptr<osgUtil::SceneView> mView;
        Clockwork::DebugCollector mCollector;
        unsigned int mFrame = 0;

        DebugScene()
        {
            mDebug->setNodeMask(Mask_Debug);
            mRoot->addChild(mDebug);
            mView = makeCullView(*mRoot);
            mView->setCullVisitor(GpuScene::makeCullVisitor());
            GpuScene::setDebugSink(*mView->getCullVisitor(), &mCollector, mView->getCamera());
        }

        DebugScene(const DebugScene&) = delete;

        DebugScene& operator=(const DebugScene&) = delete;

        Clockwork::DebugFrame collect()
        {
            cullFrame(*mRoot, *mView, ++mFrame);
            Clockwork::DebugFrame frame;
            mCollector.finish(frame);
            return frame;
        }
    };

    osg::ref_ptr<osg::Geometry> debugGeometry(
        GLenum mode, std::initializer_list<osg::Vec3f> points, const osg::Vec4f& colour)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array(points.begin(), points.end());
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array;
        colours->assign(vertices->size(), colour);
        geometry->setVertexArray(vertices);
        geometry->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(new osg::DrawArrays(mode, 0, static_cast<GLsizei>(vertices->size())));
        return geometry;
    }

    struct DebugRender
    {
        std::vector<std::byte> mColour;
        std::vector<float> mDepth;
        bool mRecorded = false;
    };

    /// Clears colour and depth, draws the frame, reads both back.
    DebugRender renderDebug(Device& value, Clockwork::DebugPass& pass, const Clockwork::DebugFrame& frame,
        float depthClear, std::size_t slot = 0, std::span<const Clockwork::DebugHudMap> hud = {})
    {
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sDebugSize;
        options.mHeight = sDebugSize;
        const Vulkan::ImageHandle colour = Vulkan::createTarget(*value.mDevice, options, "debug test colour");
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        const Vulkan::ImageHandle depth = Vulkan::createTarget(*value.mDevice, options, "debug test depth");

        value.mRing->begin(slot);
        pass.prepare(frame);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, colour.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_ASPECT_DEPTH_BIT);
        const VkClearColorValue black{ { 0.f, 0.f, 0.f, 1.f } };
        const VkImageSubresourceRange colourRange{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(commands, colour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &colourRange);
        const VkClearDepthStencilValue cleared{ depthClear, 0 };
        const VkImageSubresourceRange depthRange{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(
            commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cleared, 1, &depthRange);
        imageBarrier(
            commands, colour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

        Clockwork::DebugTarget target;
        target.mColour = colour.mView;
        target.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        target.mDepth = depth.mView;
        target.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        target.mSize = { sDebugSize, sDebugSize };
        DebugRender result;
        result.mRecorded = pass.draw(frame, guiShaders(), target, hud);

        imageBarrier(commands, colour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        imageBarrier(commands, depth.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mColour = readLevel(value, next, colour, 0, sDebugSize * sDebugSize * 4);
        const std::vector<std::byte> depthBytes
            = readLevel(value, next, depth, 0, sDebugSize * sDebugSize * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        result.mDepth.resize(std::size_t{ sDebugSize } * sDebugSize);
        std::memcpy(result.mDepth.data(), depthBytes.data(), depthBytes.size());
        Vulkan::destroyTarget(*value.mDevice, colour);
        Vulkan::destroyTarget(*value.mDevice, depth);
        return result;
    }

    std::array<int, 4> debugPixel(const DebugRender& render, std::size_t column, std::size_t row)
    {
        const std::size_t base = (row * sDebugSize + column) * 4;
        return { std::to_integer<int>(render.mColour[base]), std::to_integer<int>(render.mColour[base + 1]),
            std::to_integer<int>(render.mColour[base + 2]), std::to_integer<int>(render.mColour[base + 3]) };
    }

    std::uint32_t liveAllocations(Device& value)
    {
        VmaTotalStatistics statistics{};
        vmaCalculateStatistics(value.mDevice->allocator(), &statistics);
        return statistics.total.statistics.allocationCount;
    }

    const osg::Vec4f sDebugRed(1.f, 0.f, 0.f, 1.f);
    const osg::Vec4f sDebugGreen(0.f, 1.f, 0.f, 1.f);
    const osg::Vec4f sDebugBlue(0.f, 0.f, 1.f, 1.f);

    TEST_F(MWRenderGpuSceneVk, draws_debug_lines_and_triangles_against_scene_depth)
    {
        Device& value = shared();

        DebugScene scene;
        // Cleared depth 0.5; z 50 reads 0.75, -50 reads 0.25.
        scene.mDebug->addChild(debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 50.f }, { 300.f, -100.f, 50.f }, { -100.f, 300.f, 50.f } }, sDebugRed));
        scene.mDebug->addChild(
            debugGeometry(GL_LINES, { { -100.f, 62.5f, 60.f }, { 100.f, 62.5f, 60.f } }, sDebugBlue));
        scene.mDebug->addChild(
            debugGeometry(GL_LINES, { { -100.f, -62.5f, -50.f }, { 100.f, -62.5f, -50.f } }, sDebugGreen));
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 3u);

        Clockwork::DebugPass pass(sceneDevice(value));
        const DebugRender result = renderDebug(value, pass, frame, 0.5f);
        EXPECT_TRUE(result.mRecorded);
        EXPECT_EQ(debugPixel(result, 4, 4), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(debugPixel(result, 4, 1), (std::array<int, 4>{ 0, 0, 255, 255 }));
        // The green line lies behind the scene.
        EXPECT_EQ(debugPixel(result, 4, 6), (std::array<int, 4>{ 255, 0, 0, 255 }));
        for (const float depth : result.mDepth)
            EXPECT_EQ(depth, 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, pulls_navigation_meshes_toward_the_eye)
    {
        // The detour state's forward offset, on reversed depth.
        DebugScene scene;
        osg::ref_ptr<osg::Geometry> triangle = debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 0.f }, { 100.f, -100.f, 0.f }, { -100.f, 100.f, 0.f } }, sDebugRed);
        scene.mDebug->setStateSet(SceneUtil::makeDetourGroupStateSet());
        scene.mDebug->addChild(triangle);
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 1u);
        const Clockwork::PipelineKey& key = frame.mDraws[0].mKey;
        EXPECT_TRUE(key.mOffset);
        EXPECT_GT(key.mOffsetUnits, 0.f);
        EXPECT_GT(key.mOffsetFactor, 0.f);
    }

    TEST_F(MWRenderGpuSceneVk, copies_list_arrays_as_their_elements)
    {
        // Five vertices, three colours; the rest fall back to white.
        const auto make = [](osg::PrimitiveSet* set, osg::Array::Binding binding) {
            osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
            osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
            for (int i = 0; i < 5; ++i)
            {
                const float x = static_cast<float>(i);
                vertices->push_back(osg::Vec3f(x, 2.f * x, 3.f * x));
            }
            osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array;
            colours->push_back(sDebugRed);
            colours->push_back(sDebugGreen);
            colours->push_back(sDebugBlue);
            geometry->setVertexArray(vertices);
            geometry->setColorArray(colours, binding);
            geometry->addPrimitiveSet(set);
            geometry->setDataVariance(osg::Object::DYNAMIC);
            return geometry;
        };
        const auto elements = [](GLenum mode, unsigned int first, unsigned int count) {
            osg::ref_ptr<osg::DrawElementsUInt> set = new osg::DrawElementsUInt(mode);
            for (unsigned int index = first; index < first + count; ++index)
                set->push_back(index);
            return set;
        };
        DebugScene scene;
        // Seven line indices: the third line indexes outside the array.
        scene.mDebug->addChild(make(new osg::DrawArrays(GL_LINES, 0, 7), osg::Array::BIND_PER_VERTEX));
        scene.mDebug->addChild(make(elements(GL_LINES, 0, 7).get(), osg::Array::BIND_PER_VERTEX));
        scene.mDebug->addChild(make(new osg::DrawArrays(GL_TRIANGLES, 1, 5), osg::Array::BIND_OVERALL));
        scene.mDebug->addChild(make(elements(GL_TRIANGLES, 1, 5).get(), osg::Array::BIND_OVERALL));
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 4u);
        ASSERT_EQ(frame.mVertices.size(), 14u);
        const auto bytes = [&](std::size_t draw) {
            const Clockwork::DebugDraw& value = frame.mDraws[draw];
            std::vector<std::array<std::uint8_t, sizeof(Clockwork::DebugVertex)>> result(value.mCount);
            std::memcpy(result.data(), frame.mVertices.data() + value.mFirst, value.mCount * sizeof(result[0]));
            return result;
        };
        for (std::size_t draw = 0; draw < 4; draw += 2)
        {
            EXPECT_EQ(frame.mDraws[draw].mKey.mTopology, frame.mDraws[draw + 1].mKey.mTopology);
            EXPECT_EQ(bytes(draw), bytes(draw + 1));
        }
        const auto colour = [](const Clockwork::DebugVertex& vertex) {
            return std::array<int, 4>{ vertex.mColour[0], vertex.mColour[1], vertex.mColour[2], vertex.mColour[3] };
        };
        ASSERT_EQ(frame.mDraws[0].mCount, 4u);
        const Clockwork::DebugVertex& fourth = frame.mVertices[frame.mDraws[0].mFirst + 3];
        EXPECT_EQ(fourth.mPosition[1], 6.f);
        EXPECT_EQ(colour(fourth), (std::array<int, 4>{ 255, 255, 255, 255 }));
        ASSERT_EQ(frame.mDraws[2].mCount, 3u);
        const Clockwork::DebugVertex& corner = frame.mVertices[frame.mDraws[2].mFirst + 2];
        EXPECT_EQ(corner.mPosition[0], 3.f);
        EXPECT_EQ(colour(corner), (std::array<int, 4>{ 255, 0, 0, 255 }));
    }

    TEST_F(MWRenderGpuSceneVk, draws_line_polygons_as_their_edges)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mFillModeNonSolid)
            GTEST_SKIP() << "no fillModeNonSolid";

        // The edges run through pixel centres.
        DebugScene scene;
        osg::ref_ptr<osg::Geometry> triangle = debugGeometry(
            GL_TRIANGLES, { { -87.5f, -87.5f, 0.f }, { 87.5f, -87.5f, 0.f }, { -87.5f, 87.5f, 0.f } }, sDebugRed);
        triangle->getOrCreateStateSet()->setAttributeAndModes(
            new osg::PolygonMode(osg::PolygonMode::FRONT_AND_BACK, osg::PolygonMode::LINE));
        scene.mDebug->addChild(triangle);
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 1u);
        EXPECT_TRUE(frame.mDraws[0].mKey.mPolygonLine);

        Clockwork::DebugPass pass(sceneDevice(value));
        const DebugRender edges = renderDebug(value, pass, frame, 0.f);
        EXPECT_EQ(debugPixel(edges, 0, 4), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(debugPixel(edges, 4, 7), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(debugPixel(edges, 2, 5), (std::array<int, 4>{ 0, 0, 0, 255 }));

        // Replacing the state set resolves the key again.
        triangle->setStateSet(nullptr);
        const DebugRender filled = renderDebug(value, pass, scene.collect(), 0.f);
        EXPECT_EQ(debugPixel(filled, 2, 5), (std::array<int, 4>{ 255, 0, 0, 255 }));
    }

    TEST_F(MWRenderGpuSceneVk, uploads_static_debug_geometry_once)
    {
        Device& value = shared();

        DebugScene scene;
        osg::ref_ptr<osg::Geometry> triangle = debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 0.f }, { 100.f, -100.f, 0.f }, { -100.f, 100.f, 0.f } }, sDebugRed);
        scene.mDebug->addChild(triangle);
        Clockwork::DebugPass pass(sceneDevice(value));
        const std::uint32_t before = liveAllocations(value);

        std::uint64_t first = 0;
        for (std::size_t frame = 0; frame < 3; ++frame)
        {
            const Clockwork::DebugFrame collected = scene.collect();
            ASSERT_EQ(collected.mDraws.size(), 1u);
            if (frame == 0)
                first = collected.mDraws[0].mMesh->mId;
            EXPECT_EQ(collected.mDraws[0].mMesh->mId, first);
            renderDebug(value, pass, collected, 0.f, frame % Vulkan::sFramesInFlight);
            EXPECT_EQ(pass.meshes(), 1u);
            EXPECT_EQ(liveAllocations(value), before + 1);
        }

        // A dirtied array converts and uploads again.
        triangle->getVertexArray()->dirty();
        const Clockwork::DebugFrame dirtied = scene.collect();
        ASSERT_EQ(dirtied.mDraws.size(), 1u);
        EXPECT_NE(dirtied.mDraws[0].mMesh->mId, first);
        const DebugRender result = renderDebug(value, pass, dirtied, 0.f);
        EXPECT_EQ(debugPixel(result, 1, 6), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pass.meshes(), 1u);
        EXPECT_EQ(scene.mCollector.cached(), 1u);
    }

    TEST_F(MWRenderGpuSceneVk, frees_debug_buffers_after_frames_in_flight)
    {
        Device& value = shared();

        DebugScene scene;
        scene.mDebug->addChild(debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 0.f }, { 100.f, -100.f, 0.f }, { -100.f, 100.f, 0.f } }, sDebugRed));
        Clockwork::DebugPass pass(sceneDevice(value));
        const std::uint32_t before = liveAllocations(value);
        renderDebug(value, pass, scene.collect(), 0.f);
        ASSERT_EQ(liveAllocations(value), before + 1);

        // The geometry dies with its node.
        scene.mDebug->removeChildren(0, scene.mDebug->getNumChildren());
        const Clockwork::DebugFrame empty = scene.collect();
        EXPECT_TRUE(empty.mDraws.empty());
        EXPECT_EQ(scene.mCollector.cached(), 0u);

        value.mRing->begin(0);
        pass.prepare(empty);
        EXPECT_EQ(pass.meshes(), 0u);
        // Retired, not destroyed, until the timeline passes.
        EXPECT_EQ(liveAllocations(value), before + 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        value.mRing->pollRetired();
        EXPECT_EQ(liveAllocations(value), before);
    }

    TEST_F(MWRenderGpuSceneVk, records_no_debug_pass_while_every_mode_is_off)
    {
        Device& value = shared();
        // Earlier tests leave retired allocations on the shared ring.
        value.mDevice->waitIdle();
        value.mRing->pollRetired();

        DebugScene scene;
        const Clockwork::DebugFrame frame = scene.collect();
        EXPECT_TRUE(frame.mDraws.empty());
        Clockwork::DebugPass pass(sceneDevice(value));
        const std::uint32_t before = liveAllocations(value);
        EXPECT_FALSE(renderDebug(value, pass, frame, 0.f).mRecorded);
        EXPECT_EQ(pass.pipelines(), 0u);
        EXPECT_EQ(pass.meshes(), 0u);
        EXPECT_EQ(liveAllocations(value), before);

        // Only the main camera collects.
        scene.mDebug->addChild(debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 0.f }, { 100.f, -100.f, 0.f }, { -100.f, 100.f, 0.f } }, sDebugRed));
        osg::ref_ptr<osg::Camera> other = new osg::Camera;
        GpuScene::setDebugSink(*scene.mView->getCullVisitor(), &scene.mCollector, other);
        EXPECT_TRUE(scene.collect().mDraws.empty());
        GpuScene::setDebugSink(*scene.mView->getCullVisitor(), &scene.mCollector, scene.mView->getCamera());
        EXPECT_EQ(scene.collect().mDraws.size(), 1u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_opaque_debug_geometry_first)
    {
        DebugScene scene;
        osg::ref_ptr<osg::Geometry> blended
            = debugGeometry(GL_LINES, { { -100.f, 0.f, 0.f }, { 100.f, 0.f, 0.f } }, sDebugBlue);
        blended->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
        scene.mDebug->addChild(blended);
        scene.mDebug->addChild(debugGeometry(GL_LINES, { { 0.f, -100.f, 0.f }, { 0.f, 100.f, 0.f } }, sDebugRed));
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 2u);
        EXPECT_FALSE(frame.mDraws[0].mKey.mBlend);
        EXPECT_TRUE(frame.mDraws[1].mKey.mBlend);
    }

    TEST_F(MWRenderGpuSceneVk, draws_debug_shapes_from_instance_data)
    {
        Device& value = shared();

        DebugScene scene;
        osg::ref_ptr<Debug::DebugDrawer> drawer = new Debug::DebugDrawer(guiShaders());
        scene.mDebug->addChild(drawer);
        // The first cull picks the side a writer fills.
        EXPECT_TRUE(scene.collect().mDraws.empty());
        drawer->drawCube(osg::Vec3f(50.f, 50.f, 0.f), osg::Vec3f(50.f, 50.f, 50.f), osg::Vec3f(1.f, 0.f, 0.f));
        const Clockwork::DebugFrame frame = scene.collect();
        ASSERT_EQ(frame.mDraws.size(), 1u);
        EXPECT_TRUE(frame.mDraws[0].mKey.mDebugShape);
        EXPECT_EQ(frame.mDraws[0].mInstances, 1u);
        ASSERT_EQ(frame.mInstances.size(), 1u);

        Clockwork::DebugPass pass(sceneDevice(value));
        const DebugRender result = renderDebug(value, pass, frame, 0.f);
        // The top face lit as the classic program lights it.
        for (const auto& [column, row] : { std::pair(5, 1), std::pair(6, 2) })
        {
            const std::array<int, 4> pixel = debugPixel(result, column, row);
            EXPECT_NEAR(pixel[0], 239, 1);
            EXPECT_EQ(pixel[1], 0);
            EXPECT_EQ(pixel[2], 0);
        }
        EXPECT_EQ(debugPixel(result, 1, 6), (std::array<int, 4>{ 0, 0, 0, 255 }));
        // The read side empties once drawn.
        EXPECT_TRUE(scene.collect().mDraws.empty());
    }

    TEST_F(MWRenderGpuSceneVk, streams_dynamic_debug_lists_every_frame)
    {
        Device& value = shared();

        DebugScene scene;
        osg::ref_ptr<osg::Geometry> triangle = debugGeometry(
            GL_TRIANGLES, { { -100.f, -100.f, 0.f }, { 0.f, -100.f, 0.f }, { -100.f, 0.f, 0.f } }, sDebugRed);
        triangle->setDataVariance(osg::Object::DYNAMIC);
        scene.mDebug->addChild(triangle);
        Clockwork::DebugPass pass(sceneDevice(value));

        const Clockwork::DebugFrame first = scene.collect();
        ASSERT_EQ(first.mDraws.size(), 1u);
        EXPECT_EQ(first.mDraws[0].mMesh, nullptr);
        EXPECT_EQ(first.mVertices.size(), 3u);
        const DebugRender before = renderDebug(value, pass, first, 0.f);
        EXPECT_EQ(debugPixel(before, 1, 6), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(debugPixel(before, 5, 2), (std::array<int, 4>{ 0, 0, 0, 255 }));

        // The next frame reads the moved triangle.
        auto& vertices = static_cast<osg::Vec3Array&>(*triangle->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            vertex += osg::Vec3f(100.f, 100.f, 0.f);
        vertices.dirty();
        triangle->dirtyBound();
        const DebugRender after = renderDebug(value, pass, scene.collect(), 0.f, 1);
        EXPECT_EQ(debugPixel(after, 1, 6), (std::array<int, 4>{ 0, 0, 0, 255 }));
        EXPECT_EQ(debugPixel(after, 5, 2), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(pass.meshes(), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_the_scene_as_edges_in_wireframe)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mFillModeNonSolid)
            GTEST_SKIP() << "no fillModeNonSolid";

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -72.f, 0.25f);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // Pixel 20, 5 lies inside the quad, off its edges.
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene filled = renderScene(value, scene, *view, 0, 0);
        EXPECT_EQ(filled.mDraws, 1u);
        expectAlpha(filled, 20, 5, 0.25f);

        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const RenderedScene edges = renderScene(value, scene, *view, 1, 1, false, false, true);
        EXPECT_EQ(edges.mDraws, 1u);
        expectAlpha(edges, 20, 5, 0.73f);
    }

    TEST_F(MWRenderGpuSceneVk, draws_the_shadow_hud_over_its_rectangle)
    {
        Device& value = shared();

        // Row zero holds the light's top, as a cascade does.
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = 2;
        options.mHeight = 2;
        const Vulkan::ImageHandle map = Vulkan::createTarget(*value.mDevice, options, "hud test map");
        value.mRing->begin(0);
        const std::array<float, 4> depths{ 0.25f, 0.25f, 0.5f, 0.5f };
        const Vulkan::StagingAllocation staging = value.mRing->allocate(sizeof(depths), 4);
        std::memcpy(staging.mMapped, depths.data(), sizeof(depths));
        imageBarrier(value.mRing->commands(), map.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.bufferOffset = staging.mOffset;
        region.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
        region.imageExtent = { 2, 2, 1 };
        VkCopyBufferToImageInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
        copy.srcBuffer = staging.mBuffer;
        copy.dstImage = map.mImage;
        copy.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyBufferToImage(value.mRing->commands(), &copy);
        imageBarrier(value.mRing->commands(), map.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // A square frustum at depth 0.5 through pixel centres.
        Clockwork::DebugFrame frame;
        frame.mHud = true;
        frame.mHasFrustum = true;
        for (std::size_t corner = 0; corner < frame.mFrustum.size(); ++corner)
        {
            const float x = corner % 4 == 1 || corner % 4 == 2 ? 0.375f : -0.375f;
            const float y = corner % 4 >= 2 ? 0.375f : -0.375f;
            frame.mFrustum[corner] = osg::Vec3f(x, y, 0.5f);
        }
        std::array<Clockwork::DebugHudMap, 1> hud{};
        hud[0].mView = map.mView;
        hud[0].mRect = { { 0, 0 }, { sDebugSize, sDebugSize } };
        hud[0].mViewProjection = osg::Matrixf::identity();

        Clockwork::DebugPass pass(sceneDevice(value));
        {
            Clockwork::CompileScope gameplay(false);
            EXPECT_THROW(pass.preparePipelines(guiShaders(), VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT),
                Clockwork::PreparationError);
        }
        ASSERT_TRUE(pass.preparePipelines(guiShaders(), VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT));
        const auto builds = value.mCache->stats().mCreated;
        const DebugRender result = [&] {
            Clockwork::CompileScope gameplay(false);
            return renderDebug(value, pass, frame, 0.f, 1, hud);
        }();
        EXPECT_EQ(value.mCache->stats().mCreated, builds);
        EXPECT_TRUE(result.mRecorded);
        // The classic colours of depth 0.25 and 0.5.
        const std::array<int, 4> quarter{ 126, 42, 168, 255 };
        const std::array<int, 4> half{ 168, 84, 84, 255 };
        EXPECT_EQ(debugPixel(result, 0, 0), quarter);
        EXPECT_EQ(debugPixel(result, 0, 7), half);
        EXPECT_EQ(debugPixel(result, 3, 3), quarter);
        EXPECT_EQ(debugPixel(result, 2, 3), half);
        Vulkan::destroyTarget(*value.mDevice, map);
    }

    TEST_F(MWRenderGpuSceneVk, leaves_debug_nodes_out_of_the_capture)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Group> debug = new osg::Group;
        debug->setNodeMask(Mask_Debug);
        osg::ref_ptr<osg::Geometry> hidden
            = debugGeometry(GL_TRIANGLES, { { 0.f, 0.f, 0.f }, { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f } }, sDebugRed);
        osg::ref_ptr<osg::Geometry> shown
            = debugGeometry(GL_TRIANGLES, { { 0.f, 0.f, 0.f }, { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f } }, sDebugRed);
        debug->addChild(hidden);
        root->addChild(debug);
        root->addChild(shown);
        scene.mScene->capture(*root, GpuProducer::Object);
        EXPECT_EQ(hidden->getCullCallback(), nullptr);
        EXPECT_NE(shown->getCullCallback(), nullptr);
    }

    constexpr std::uint32_t sStatsSize = 16;

    /// 4x4 cells; '#' lights its top half only.
    Resource::StatsAtlas statsAtlas()
    {
        Resource::StatsAtlas atlas;
        atlas.mCellWidth = 4;
        atlas.mCellHeight = 4;
        atlas.mAscent = 4;
        atlas.mAdvance = 4;
        atlas.mPixels = 4;
        atlas.mImage = new osg::Image;
        atlas.mImage->allocateImage(
            4 * Resource::StatsAtlas::sColumns, 4 * Resource::StatsAtlas::sRows, 1, GL_LUMINANCE, GL_UNSIGNED_BYTE);
        std::fill_n(atlas.mImage->data(), atlas.mImage->getTotalSizeInBytes(), static_cast<unsigned char>(0));
        const int cell = '#' - 32;
        for (int row = 0; row < 2; ++row)
            std::fill_n(atlas.mImage->data(cell * 4, row), 4, static_cast<unsigned char>(255));
        return atlas;
    }

    /// Clears to black, draws the frame, reads back.
    std::vector<std::byte> renderStats(Device& value, Clockwork::StatsPass& pass, const Clockwork::StatsFrame& frame)
    {
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sStatsSize;
        options.mHeight = sStatsSize;
        const Vulkan::ImageHandle target = Vulkan::createTarget(*value.mDevice, options, "stats test");

        value.mRing->begin(0);
        pass.prepare(frame);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{ { 0.f, 0.f, 0.f, 1.f } };
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        imageBarrier(
            commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        Clockwork::GuiTarget where;
        where.mView = target.mView;
        where.mFormat = options.mFormat;
        where.mSize = { sStatsSize, sStatsSize };
        pass.draw(frame, guiShaders(), where);

        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        pass.release(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        std::vector<std::byte> pixels = readLevel(value, 1, target, 0, sStatsSize * sStatsSize * 4);
        Vulkan::destroyTarget(*value.mDevice, target);
        return pixels;
    }

    std::array<int, 4> statsPixel(const std::vector<std::byte>& pixels, std::size_t column, std::size_t row)
    {
        const std::size_t base = (row * sStatsSize + column) * 4;
        return { std::to_integer<int>(pixels[base]), std::to_integer<int>(pixels[base + 1]),
            std::to_integer<int>(pixels[base + 2]), std::to_integer<int>(pixels[base + 3]) };
    }

    TEST_F(MWRenderGpuSceneVk, draws_stats_text_from_its_atlas)
    {
        Device& value = shared();

        // One unit is one pixel; the second layer starts left.
        Resource::StatsGrid grid;
        grid.addRow(
            2.f, 8.f, Resource::packColour(osg::Vec4f(1.f, 1.f, 1.f, 1.f)), Resource::StatsLayer::Profiler, "#.#");
        grid.addRect(
            0.f, 0.f, 2.f, 2.f, Resource::packColour(osg::Vec4f(1.f, 0.f, 0.f, 1.f)), Resource::StatsLayer::Resources);
        const std::array<Resource::StatsProjection, 2> layers{ { { 0.f, 0.f, 1.f }, { -1.f, 0.f, 1.f } } };

        Clockwork::StatsPass pass(sceneDevice(value));
        ASSERT_TRUE(pass.preparePipelines(guiShaders(), VK_FORMAT_R8G8B8A8_UNORM));
        const auto builds = value.mCache->stats().mCreated;
        Clockwork::StatsFrame frame;
        pass.collect(grid, statsAtlas(), 1, layers, frame);
        EXPECT_EQ(frame.mQuads, 4u);
        const std::vector<std::byte> pixels = renderStats(value, pass, frame);
        const std::array<int, 4> white{ 255, 255, 255, 255 };
        const std::array<int, 4> black{ 0, 0, 0, 255 };
        // Cells span four columns from the pen; baseline row 12.
        EXPECT_EQ(statsPixel(pixels, 2, 4), white);
        EXPECT_EQ(statsPixel(pixels, 5, 5), white);
        EXPECT_EQ(statsPixel(pixels, 5, 6), black);
        EXPECT_EQ(statsPixel(pixels, 7, 4), black);
        EXPECT_EQ(statsPixel(pixels, 10, 4), white);
        EXPECT_EQ(statsPixel(pixels, 13, 5), white);
        EXPECT_EQ(statsPixel(pixels, 14, 4), black);
        EXPECT_EQ(statsPixel(pixels, 1, 15), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(statsPixel(pixels, 0, 15), black);
        EXPECT_EQ(statsPixel(pixels, 1, 13), black);
        pass.close();
        EXPECT_EQ(value.mCache->stats().mCreated, builds);
    }

    TEST_F(MWRenderGpuSceneVk, draws_the_stats_timeline_and_graph_from_its_rings)
    {
        Device& value = shared();

        // One unit is one pixel, rows counted from the bottom.
        const std::uint32_t red = Resource::packColour(osg::Vec4f(1.f, 0.f, 0.f, 1.f));
        const std::uint32_t green = Resource::packColour(osg::Vec4f(0.f, 1.f, 0.f, 1.f));
        const std::uint32_t blue = Resource::packColour(osg::Vec4f(0.f, 0.f, 1.f, 1.f));
        constexpr Resource::StatsLayer layer = Resource::StatsLayer::Profiler;
        Resource::StatsGrid grid;
        grid.addRect(0.f, 0.f, 16.f, 2.f, red, layer, Resource::StatsFill::Blocks, 0);
        grid.addRect(0.f, 4.f, 16.f, 6.f, green, layer, Resource::StatsFill::Markers);
        grid.addRect(0.f, 8.f, 10.f, 14.f, blue, layer, Resource::StatsFill::Graph, 0);
        const std::array<Resource::StatsProjection, 2> layers{ { { 0.f, 0.f, 1.f }, { 0.f, 0.f, 1.f } } };

        Clockwork::StatsPass pass(sceneDevice(value));
        Resource::StatsRings rings;
        rings.attach(pass.rings());
        ASSERT_TRUE(rings.attached());
        // Frames 7 to 10 start six units apart.
        for (unsigned frame = 8; frame <= 10; ++frame)
            rings.setStep(frame, 6.f);
        rings.setBlock(0, 7, 1.f, 3.f, 3.f);
        rings.setBlock(0, 8, 1.f, 3.f, 3.f);
        // Too narrow: widened at its top only.
        rings.setBlock(0, 9, 1.f, 1.f, 3.f);
        for (std::uint32_t sample = 0; sample < 12; ++sample)
        {
            // Sample 7 shows at unit 5 of the ten kept.
            const std::array<float, 1> fraction{ sample == 7 ? 1.f : 0.5f };
            rings.pushSamples(fraction);
        }

        Clockwork::StatsFrame frame;
        pass.collect(grid, statsAtlas(), 1, layers, frame);
        frame.mRings = pass.ringAddress();
        frame.mNewest = 9;
        frame.mBlocks = 3;
        frame.mSamples = rings.samples();
        const std::vector<std::byte> pixels = renderStats(value, pass, frame);
        const std::array<int, 4> black{ 0, 0, 0, 255 };
        const auto at = [&](std::size_t column, std::size_t row) { return statsPixel(pixels, column, 15 - row); };
        const std::array<int, 4> redPixel{ 255, 0, 0, 255 };
        EXPECT_EQ(at(1, 0), redPixel);
        EXPECT_EQ(at(2, 1), redPixel);
        EXPECT_EQ(at(0, 0), black);
        EXPECT_EQ(at(3, 0), black);
        EXPECT_EQ(at(7, 0), redPixel);
        EXPECT_EQ(at(9, 0), black);
        EXPECT_EQ(at(13, 0), black);
        EXPECT_EQ(at(13, 1), redPixel);
        EXPECT_EQ(at(14, 1), black);

        const std::array<int, 4> greenPixel{ 0, 255, 0, 255 };
        EXPECT_EQ(at(0, 4), greenPixel);
        EXPECT_EQ(at(6, 5), greenPixel);
        EXPECT_EQ(at(12, 4), greenPixel);
        EXPECT_EQ(at(3, 4), black);
        EXPECT_EQ(at(6, 6), black);

        // Half height is unit 11; unit 5 climbs to 14.
        const std::array<int, 4> bluePixel{ 0, 0, 255, 255 };
        EXPECT_EQ(at(8, 10), bluePixel);
        EXPECT_EQ(at(8, 11), black);
        EXPECT_EQ(at(5, 12), bluePixel);
        EXPECT_EQ(at(5, 10), black);
        EXPECT_EQ(at(11, 10), black);

        pass.close();
    }
}
