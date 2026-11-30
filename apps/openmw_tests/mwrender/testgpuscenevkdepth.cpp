#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>

#include <components/nifosg/particle.hpp>
#include <components/sceneutil/extradata.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/material.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/morph.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/AlphaFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/PolygonMode>
#include <osg/Program>
#include <osg/Stencil>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osg/Vec2d>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    void setSoftState(TransparencySurface& surface)
    {
        osg::StateSet* state = surface.mGeometry->getOrCreateStateSet();
        state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
        state->addUniform(new osg::Uniform("particleSize", 30.f));
        state->addUniform(new osg::Uniform("particleFade", false));
        state->addUniform(new osg::Uniform("softFalloffDepth", 100.f));
    }

    void setStencilWrite(TransparencySurface& surface)
    {
        osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
        stencil->setFunction(osg::Stencil::ALWAYS, 3, 0xff);
        stencil->setOperation(osg::Stencil::KEEP, osg::Stencil::KEEP, osg::Stencil::REPLACE);
        stencil->setWriteMask(0xff);
        surface.mGeometry->getOrCreateStateSet()->setAttributeAndModes(stencil, osg::StateAttribute::ON);
    }

    void setStencilRead(TransparencySurface& surface)
    {
        osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
        stencil->setFunction(osg::Stencil::EQUAL, 3, 0xff);
        stencil->setOperation(osg::Stencil::KEEP, osg::Stencil::KEEP, osg::Stencil::KEEP);
        stencil->setWriteMask(0);
        surface.mGeometry->getOrCreateStateSet()->setAttributeAndModes(stencil, osg::StateAttribute::ON);
    }

    /// Captures the group and hangs it under the scene's root.
    osg::Group* captureUnderRoot(Scene& scene, osg::Group& captured)
    {
        scene.mScene->capture(captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(&captured);
        return root;
    }

    void addDepthScene(Scene& scene, osg::Group& captured)
    {
        osg::ref_ptr<osg::Program> depth = makeDepthProgram(scene, false, true);
        osg::ref_ptr<osg::Program> soft = makeDepthProgram(scene, true, false);
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        ASSERT_NE(depth, nullptr);
        ASSERT_NE(soft, nullptr);
        ASSERT_NE(plain, nullptr);

        osg::ref_ptr<osg::Texture2D> solid = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        osg::ref_ptr<osg::Texture2D> hole = makeTexture(
            makePixels(2, 2, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 255 }));
        constexpr std::array<float, 5> x{ -0.8f, -0.4f, 0.f, 0.4f, 0.8f };
        constexpr std::array<float, 5> depthZ{ -10.f, -8.f, -6.f, -6.f, -6.f };
        constexpr std::array<int, 5> bins{ 8, 8, 9, 10, 1 };
        constexpr std::array<bool, 5> nested{ true, true, true, true, false };
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            TransparencySurface source = makeSurface(*depth, i == 0 ? hole.get() : solid.get(), 0.f, 1.f,
                SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.5f, false);
            setUnitAlpha(source);
            placeSurface(source, x[i], depthZ[i]);
            setDepthBin(source, bins[i], nested[i]);
            captured.addChild(source.mRoot);

            TransparencySurface particle
                = makeSurface(*soft, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.f, false);
            setUnitAlpha(particle);
            placeSurface(particle, x[i], -5.f);
            setDepthBin(particle, 2, false);
            setSoftState(particle);
            captured.addChild(particle.mRoot);
        }

        TransparencySurface control
            = makeSurface(*plain, nullptr, 0.f, 0.6f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(control);
        placeSurface(control, x[0], -5.f, 0.6f, 0.76f);
        setDepthBin(control, 3, false);
        setSoftState(control);
        captured.addChild(control.mRoot);
    }

    void addStencilScene(Scene& scene, osg::Group& root)
    {
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        ASSERT_NE(plain, nullptr);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        TransparencySurface writer
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.f, false);
        TransparencySurface reader
            = makeSurface(*plain, nullptr, 0.f, 0.4f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(writer);
        setUnitAlpha(reader);
        placeSurface(writer, -0.4f, -7.f, 0.6f, 0.76f);
        placeSurface(reader, -0.4f, -5.f, 0.6f, 0.76f);
        setDepthBin(writer, 8, true);
        setDepthBin(reader, 3, false);
        setSoftState(reader);
        setStencilWrite(writer);
        setStencilRead(reader);
        for (TransparencySurface* surface : { &writer, &reader })
        {
            captured->addChild(surface->mRoot);
        }
        scene.mScene->capture(*captured, GpuProducer::Animation);
        root.addChild(captured);
    }

    void expectDepthFrame(Device& value, Scene& scene, osg::Node& root, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, const DepthTargets& targets, bool ready, bool stencil)
    {
        SCOPED_TRACE(frame);
        cullFrame(root, view, frame);
        scene.mScene->sealFrame(frame);
        const DepthFrame rendered = renderDepth(value, scene, view, frame, slot, targets, ready);

        ASSERT_EQ(rendered.mPixels.size(), std::size_t{ rendered.mWidth } * rendered.mHeight * 4);
        expectPixel(rendered, 0.07f, 0.25f, 0.845f);
        expectPixel(rendered, 0.07f, 0.75f, 0.3477f);
        expectPixel(rendered, 0.13f, 0.25f, 0.3477f);
        expectPixel(rendered, 0.13f, 0.75f, 0.845f);
        expectPixel(rendered, 0.30f, 0.5f, 0.179f);
        expectPixel(rendered, 0.50f, 0.5f, 0.845f);
        expectPixel(rendered, 0.70f, 0.5f, 0.845f);
        expectPixel(rendered, 0.90f, 0.5f, 0.845f);
        expectPixel(rendered, 0.07f, 0.16f, 0.6f);
        if (stencil)
            expectPixel(rendered, 0.30f, 0.16f, 0.4f);
        EXPECT_EQ(rendered.mDraws, stencil ? 8u : 6u);
    }

    /// A twin whose alpha test discards.
    osg::ref_ptr<osg::Program> makeAlphaProgram(Scene& scene)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["alphaFunc"] = std::to_string(osg::AlphaFunc::GREATER);
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    TransparencySurface makeAlphaSurface(osg::Program& program, osg::Texture2D* texture, float left)
    {
        TransparencySurface result
            = makeSurface(program, texture, left, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.5f, false);
        setUnitAlpha(result);
        result.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
            new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.5f), osg::StateAttribute::ON);
        return result;
    }

    struct PrepassFrame
    {
        std::vector<std::byte> mPixels;
        std::vector<std::byte> mDepth;
        std::uint32_t mDraws = 0;
    };

    Clockwork::DrawPass makePrepassPass(const DepthTargets& targets, float far = 1000.f)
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
        pass.mScene.mFar = far;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        return pass;
    }

    /// @param prepass Lays opaque depth first.
    /// @param wireframe Draws the scene as edges.
    PrepassFrame renderPrepassFrame(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame,
        std::size_t slot, const DepthTargets& targets, bool prepass, bool mainPass = true,
        const osg::Vec3d& lodEye = {}, float far = 1000.f, bool wireframe = false)
    {
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::DrawPass pass = makePrepassPass(targets, far);
        pass.mScene.mLodEye = lodEye;
        pass.mScene.mWireframe = wireframe;
        pass.mScene.mWireframeDepth = wireframe && prepass;
        if (prepass)
        {
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,
                { targets.mColour.mWidth, targets.mColour.mHeight }, pass, true);
            pass.mPhase = Clockwork::DrawPhase::All;
        }
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        if (mainPass)
            Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
                targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, clear, pass,
                false, prepass);
        PrepassFrame result;
        result.mDraws = GpuSceneVkFixture::drawCount(*scene.mScene);
        if (mainPass)
            imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        imageBarrier(commands, targets.mDepth.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        constexpr std::uint32_t bytes = sTransparencyWidth * sTransparencyHeight * 4;
        if (mainPass)
            result.mPixels = readLevel(value, next, targets.mColour, 0, bytes);
        result.mDepth = readLevel(value, next, targets.mDepth, 0, bytes, VK_IMAGE_ASPECT_DEPTH_BIT);
        return result;
    }

    float depthAt(const PrepassFrame& frame, std::size_t column, std::size_t row)
    {
        float result = 0.f;
        std::memcpy(&result, frame.mDepth.data() + (row * sTransparencyWidth + column) * 4, sizeof(result));
        return result;
    }

    void setSurfaceDepth(TransparencySurface& surface, float z)
    {
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            vertex.z() = z;
        vertices.dirty();
        surface.mGeometry->dirtyBound();
    }

    /// One quad of a prepass scene.
    struct PrepassQuad
    {
        float mLeft;
        /// Alpha-tested quads take a solid or clear texture.
        float mAlpha;
        /// Zero keeps the quad's own height.
        float mDepth;
        bool mBlend;
    };

    struct PrepassCase
    {
        bool mAlphaTest = false;
        /// Draws plain, then prepassed; otherwise depth only.
        bool mShaded = false;
        std::vector<PrepassQuad> mQuads = {};
    };

    void renderPrepassQuads(Device& value, const PrepassCase& setup, std::vector<PrepassFrame>& frames)
    {
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = setup.mAlphaTest ? makeAlphaProgram(scene) : makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> solid = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        osg::ref_ptr<osg::Texture2D> clear = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 0 }));
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (const PrepassQuad& quad : setup.mQuads)
        {
            TransparencySurface surface = setup.mAlphaTest
                ? makeAlphaSurface(*program, quad.mAlpha > 0.f ? solid.get() : clear.get(), quad.mLeft)
                : makeColdSurface(*program, quad.mLeft, quad.mAlpha);
            if (quad.mDepth != 0.f)
                setSurfaceDepth(surface, quad.mDepth);
            if (quad.mBlend)
                surface.mGeometry->getOrCreateStateSet()->setMode(
                    GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            captured->addChild(surface.mRoot);
        }
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        frames.push_back(renderPrepassFrame(value, scene, *view, 1, 1, targets, !setup.mShaded, setup.mShaded));
        if (setup.mShaded)
        {
            cullFrame(*root, *view, 2);
            scene.mScene->sealFrame(2);
            frames.push_back(renderPrepassFrame(value, scene, *view, 2, 0, targets, true));
        }
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, lays_the_opaque_depth_down_before_shading)
    {
        PrepassCase setup{ .mShaded = true };
        // Blending keeps the third surface out.
        setup.mQuads = { { -72.f, 0.25f, -40.f, false }, { -64.f, 0.75f, -10.f, false }, { 16.f, 0.5f, 0.f, true } };
        std::vector<PrepassFrame> frames;
        ASSERT_NO_FATAL_FAILURE(renderPrepassQuads(shared(), setup, frames));
        const PrepassFrame& plain = frames[0];
        const PrepassFrame& prepassed = frames[1];

        // The prepass redraws the opaque surfaces.
        EXPECT_EQ(plain.mDraws, 2u);
        EXPECT_EQ(prepassed.mDraws, 3u);
        EXPECT_EQ(plain.mPixels, prepassed.mPixels);
        EXPECT_EQ(plain.mDepth, prepassed.mDepth);
        // The nearer surface hides the farther.
        EXPECT_GT(depthAt(prepassed, 24, 16), depthAt(prepassed, 16, 16));
        EXPECT_GT(depthAt(prepassed, 16, 16), 0.f);
    }

    /// A triangle grid on one tilted plane.
    void setTiltedGrid(TransparencySurface& surface)
    {
        // The edges miss the pixel centres.
        constexpr std::array<float, 5> columns{ -95.3f, -47.9f, 0.7f, 48.1f, 95.3f };
        constexpr std::array<float, 4> rows{ -90.f, -27.1f, 33.3f, 90.f };
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        for (const float y : rows)
            for (const float x : columns)
                vertices->push_back({ x, y, -60.f + 0.3f * x + 0.1f * y });
        const std::size_t width = columns.size();
        osg::ref_ptr<osg::DrawElementsUShort> triangles = new osg::DrawElementsUShort(GL_TRIANGLES);
        for (std::size_t row = 0; row + 1 < rows.size(); ++row)
            for (std::size_t column = 0; column + 1 < width; ++column)
            {
                const std::size_t corner = row * width + column;
                for (const std::size_t index :
                    { corner, corner + 1, corner + width + 1, corner, corner + width + 1, corner + width })
                    triangles->push_back(static_cast<unsigned short>(index));
            }
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(vertices->getNumElements());
        std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        osg::Geometry& geometry = *surface.mGeometry;
        geometry.setVertexArray(vertices);
        geometry.setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        geometry.setTexCoordArray(0, new osg::Vec2Array(vertices->getNumElements()), osg::Array::BIND_PER_VERTEX);
        geometry.removePrimitiveSet(0, geometry.getNumPrimitiveSets());
        geometry.addPrimitiveSet(triangles);
        geometry.dirtyBound();
    }

    /// Triangles by corner positions, each rotated to its least corner.
    std::vector<std::array<float, 9>> cornerTriangles(
        const std::vector<std::uint8_t>& vertices, const std::vector<std::uint32_t>& indices)
    {
        std::vector<std::array<float, 9>> result;
        result.reserve(indices.size() / 3);
        for (std::size_t first = 0; first + 3 <= indices.size(); first += 3)
        {
            std::array<std::array<float, 3>, 3> corners;
            for (std::size_t corner = 0; corner < 3; ++corner)
                std::memcpy(corners[corner].data(),
                    vertices.data() + indices[first + corner] * sizeof(SceneUtil::PackedVertex), sizeof(corners[0]));
            std::rotate(corners.begin(), std::min_element(corners.begin(), corners.end()), corners.end());
            std::array<float, 9> flat;
            for (std::size_t corner = 0; corner < 3; ++corner)
                std::copy(corners[corner].begin(), corners[corner].end(), flat.begin() + corner * 3);
            result.push_back(flat);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, orders_only_free_order_chunk_triangles)
    {
        Scene scene(shared());
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        std::array<TransparencySurface, 2> surfaces{ makeColdSurface(*program, 0.f, 1.f),
            makeColdSurface(*program, 0.f, 0.5f) };
        for (TransparencySurface& surface : surfaces)
        {
            setTiltedGrid(surface);
            // Reversed triangles leave the reorder work.
            auto& triangles = static_cast<osg::DrawElementsUShort&>(*surface.mGeometry->getPrimitiveSet(0));
            for (std::size_t first = 0; first < triangles.size() / 2; first += 3)
                std::swap_ranges(triangles.begin() + first, triangles.begin() + first + 3,
                    triangles.end() - static_cast<std::ptrdiff_t>(first) - 3);
        }
        surfaces[1].mGeometry->getOrCreateStateSet()->setMode(
            GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        std::vector<std::uint8_t> vertices;
        std::vector<std::uint32_t> packed;
        ASSERT_TRUE(SceneUtil::packGeometry(*surfaces[0].mGeometry, vertices, packed));
        std::vector<osg::ref_ptr<osg::Node>> chunks;
        chunks.reserve(surfaces.size());
        for (const TransparencySurface& surface : surfaces)
            chunks.push_back(makeSurfaceChunk(scene, surface).mNode);
        ASSERT_NE(chunks[0], nullptr);
        ASSERT_NE(chunks[1], nullptr);

        // Each geometry packs once, in the order its bucket needs.
        const auto pending = GpuSceneVkFixture::pendingMeshes(*scene.mScene);
        ASSERT_EQ(pending.size(), 2u);
        const auto reordered
            = std::find_if(pending.begin(), pending.end(), [](const auto& mesh) { return mesh.first; });
        const auto kept = std::find_if(pending.begin(), pending.end(), [](const auto& mesh) { return !mesh.first; });
        ASSERT_NE(reordered, pending.end());
        ASSERT_NE(kept, pending.end());
        // Blending keeps the source order; depth frees the other.
        EXPECT_EQ(kept->second.mIndices, packed);
        EXPECT_EQ(kept->second.mVertices, vertices);
        const std::vector<std::uint32_t>& indices = reordered->second.mIndices;
        EXPECT_NE(indices, packed);
        EXPECT_EQ(cornerTriangles(reordered->second.mVertices, indices), cornerTriangles(vertices, packed));
        const std::size_t count = vertices.size() / sizeof(SceneUtil::PackedVertex);
        EXPECT_LE(SceneUtil::countVertexRuns(indices, count), SceneUtil::countVertexRuns(packed, count));
    }

    TEST_F(MWRenderGpuSceneVk, draws_wireframe_edges_over_the_depth_prepass)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mFillModeNonSolid)
            GTEST_SKIP() << "no fillModeNonSolid";

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface grid = makeColdSurface(*program, -12.f, 0.25f);
        setTiltedGrid(grid);
        // A nearer filled quad over the grid's middle.
        TransparencySurface cover = makeColdSurface(*program, -12.f, 1.f);
        auto& corners = *static_cast<osg::Vec3Array*>(cover.mGeometry->getVertexArray());
        for (osg::Vec3f& corner : corners)
            corner = { corner.x() < 0.f ? -30.f : 30.f, corner.y() < 0.f ? -50.f : 50.f, -15.f };
        corners.dirty();
        cover.mGeometry->dirtyBound();
        cover.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
            new osg::PolygonMode(osg::PolygonMode::FRONT_AND_BACK, osg::PolygonMode::FILL));

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(grid.mRoot);
        captured->addChild(cover.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const PrepassFrame edges
            = renderPrepassFrame(value, scene, *view, 1, 1, targets, false, true, {}, 1000.f, true);
        cullFrame(*root, *view, 2);
        scene.mScene->sealFrame(2);
        const PrepassFrame hidden
            = renderPrepassFrame(value, scene, *view, 2, 0, targets, true, true, {}, 1000.f, true);
        dropTargets(value, targets);

        const auto alpha = [](const PrepassFrame& frame, std::size_t column, std::size_t row) {
            return std::to_integer<int>(frame.mPixels[(row * sTransparencyWidth + column) * 4 + 3]);
        };
        // The cover fills columns 39-72, rows 8-23.
        std::size_t lines = 0;
        std::size_t lost = 0;
        std::size_t gained = 0;
        std::size_t through = 0;
        for (std::size_t row = 0; row < sTransparencyHeight; ++row)
            for (std::size_t column = 0; column < sTransparencyWidth; ++column)
            {
                const bool edge = std::abs(alpha(edges, column, row) - 64) <= 2;
                const bool kept = std::abs(alpha(hidden, column, row) - 64) <= 2;
                if (column >= 41 && column <= 70 && row >= 10 && row <= 21)
                    through += alpha(hidden, column, row) != 255;
                else if (column < 37 || column > 74 || row < 6 || row > 25)
                {
                    lines += edge;
                    lost += edge && !kept;
                    gained += kept && !edge;
                }
            }
        EXPECT_GT(lines, 200u);
        EXPECT_EQ(lost, 0u);
        EXPECT_EQ(gained, 0u);
        // The cover hides the grid's edges.
        EXPECT_EQ(through, 0u);
    }

    /// A terrain quad that morphs toward the given height.
    TransparencySurface makeMorphSurface(osg::Program& program, float left, float z, float target, float end)
    {
        TransparencySurface result = makeColdSurface(program, left, 1.f);
        setSurfaceDepth(result, z);
        const unsigned int count = result.mGeometry->getVertexArray()->getNumElements();
        osg::ref_ptr<osg::Vec4Array> morph = new osg::Vec4Array(count);
        std::fill(morph->begin(), morph->end(), osg::Vec4f(target, end, 0.f, 0.f));
        result.mGeometry->setTexCoordArray(7, morph, osg::Array::BIND_PER_VERTEX);
        return result;
    }

    /// The terrain program without normal or blend maps.
    osg::ref_ptr<osg::Program> makeTerrainProgram(Scene& scene)
    {
        const auto& templates = TestingOpenMW::shaderTemplates();
        const auto terrain = std::find_if(templates.begin(), templates.end(),
            [](const TestingOpenMW::ShaderTemplate& entry) { return entry.mVertex == "terrain.vert"; });
        if (terrain == templates.end())
            return nullptr;
        Shader::ShaderManager::DefineMap defines = terrain->mDefines;
        defines["normalMap"] = "0";
        defines["blendMap"] = "0";
        return scene.mShaders.getProgram("terrain", defines, nullptr, {}, terrain->mCapabilities);
    }

    TEST_F(MWRenderGpuSceneVk, morphs_terrain_from_the_main_eye_in_every_view)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeTerrainProgram(scene);
        ASSERT_NE(program, nullptr);

        // The main eye stands far west of the band's middle.
        const osg::Vec3d eye(-2000., 0., 0.);
        // The quad's middle column sits at x -84, y 80.
        const float reach = static_cast<float>(osg::Vec2d(eye.x() + 84., eye.y() - 80.).length());
        const float middle = std::round(reach / 0.85f);
        const float half = Terrain::Morph::weight(reach, middle);
        ASSERT_NEAR(half, 0.5f, 0.01f);
        std::array<TransparencySurface, 4> surfaces{
            makeMorphSurface(*program, -96.f, -10.f, -40.f, middle),
            makeMorphSurface(*program, -64.f, -10.f + 30.f * -half, -10.f + 30.f * -half, 0.f),
            makeMorphSurface(*program, 16.f, -10.f, -40.f, 1500.f),
            makeMorphSurface(*program, 48.f, -40.f, -40.f, 0.f),
        };
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface& surface : surfaces)
            captured->addChild(surface.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> main = makeCullView(*root);
        // A cascade-like view whose own eye is near.
        osg::ref_ptr<osgUtil::SceneView> cascade = makeCullView(*root);
        cascade->setViewMatrix(osg::Matrixd::translate(0., 0., -30.));

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *main, 0);
        cullFrame(*root, *main, 1);
        scene.mScene->sealFrame(1);
        const PrepassFrame mainFrame = renderPrepassFrame(value, scene, *main, 1, 1, targets, true, false, eye);
        cullFrame(*root, *cascade, 2);
        scene.mScene->sealFrame(2);
        const PrepassFrame cascadeFrame = renderPrepassFrame(value, scene, *cascade, 2, 0, targets, true, false, eye);
        dropTargets(value, targets);

        for (const PrepassFrame* frame : { &mainFrame, &cascadeFrame })
        {
            SCOPED_TRACE(frame == &mainFrame ? "main" : "cascade");
            ASSERT_GT(frame->mDraws, 0u);
            // Mid-band terrain matches the half-morphed reference.
            EXPECT_GT(depthAt(*frame, 9, 16), 0.f);
            EXPECT_NEAR(depthAt(*frame, 9, 16), depthAt(*frame, 27, 16), 0.002f);
            // The band's end matches the coarse mesh.
            EXPECT_GT(depthAt(*frame, 72, 16), 0.f);
            EXPECT_NEAR(depthAt(*frame, 72, 16), depthAt(*frame, 90, 16), 0.0005f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_terrain_detail_seen_from_altitude)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeTerrainProgram(scene);
        ASSERT_NE(program, nullptr);

        // High above; the ground distance is inside the switch.
        const osg::Vec3d eye(-84., 0., 60000.);
        std::array<TransparencySurface, 2> surfaces{
            makeMorphSurface(*program, -96.f, -10.f, -40.f, 1500.f),
            makeMorphSurface(*program, -64.f, -10.f, -10.f, 0.f),
        };
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface& surface : surfaces)
            captured->addChild(surface.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        // A morphed vertex may leave the bounds' depth range.
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const PrepassFrame frame = renderPrepassFrame(value, scene, *view, 1, 1, targets, true, false, eye);
        dropTargets(value, targets);

        ASSERT_GT(frame.mDraws, 0u);
        // Unmorphed: the quad keeps its own height.
        EXPECT_GT(depthAt(frame, 9, 16), 0.f);
        EXPECT_NEAR(depthAt(frame, 9, 16), depthAt(frame, 27, 16), 0.0005f);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_blended_surfaces_out_of_the_prepass)
    {
        std::vector<PrepassFrame> frames;
        ASSERT_NO_FATAL_FAILURE(renderPrepassQuads(
            shared(), { .mQuads = { { -72.f, 0.25f, 0.f, false }, { 16.f, 0.5f, 0.f, true } } }, frames));
        const PrepassFrame& depthOnly = frames[0];

        EXPECT_EQ(depthOnly.mDraws, 1u);
        EXPECT_GT(depthAt(depthOnly, 22, 16), 0.f);
        EXPECT_EQ(depthAt(depthOnly, 70, 16), 0.f);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_alpha_test_in_the_prepass)
    {
        std::vector<PrepassFrame> frames;
        ASSERT_NO_FATAL_FAILURE(renderPrepassQuads(shared(),
            { .mAlphaTest = true, .mQuads = { { -72.f, 1.f, -40.f, false }, { 16.f, 0.f, -40.f, false } } }, frames));
        const PrepassFrame& depthOnly = frames[0];

        // Opaque texels write depth, clear ones none.
        EXPECT_GT(depthAt(depthOnly, 22, 16), 0.f);
        EXPECT_EQ(depthAt(depthOnly, 70, 16), 0.f);
    }

    TEST_F(MWRenderGpuSceneVk, draws_through_an_alpha_tested_hole)
    {
        PrepassCase setup{ .mAlphaTest = true };
        // The clear quad sits in front.
        setup.mQuads = { { -72.f, 1.f, -40.f, false }, { 16.f, 0.f, -10.f, false }, { 16.f, 1.f, -40.f, false } };
        std::vector<PrepassFrame> frames;
        ASSERT_NO_FATAL_FAILURE(renderPrepassQuads(shared(), setup, frames));
        const PrepassFrame& depthOnly = frames[0];

        // The hole keeps the far depth.
        EXPECT_GT(depthAt(depthOnly, 22, 16), 0.f);
        EXPECT_FLOAT_EQ(depthAt(depthOnly, 70, 16), depthAt(depthOnly, 22, 16));
    }

    struct FadeCoverage
    {
        int mNear = 0;
        int mNearDrawn = 0;
        int mBand = 0;
        int mBandDrawn = 0;
        int mPast = 0;
        int mPastDrawn = 0;
        int mDepthOnly = 0;
        int mColourOnly = 0;
    };

    FadeCoverage renderGroundcoverFade(Device& value, float far)
    {
        FadeCoverage result;
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeGroundcoverProgram(scene);
        if (program == nullptr)
        {
            ADD_FAILURE() << "no groundcover program";
            return result;
        }
        osg::ref_ptr<osg::Texture2D> solid = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        TransparencySurface strip = makeAlphaSurface(*program, solid.get(), -96.f);
        // A thin strip whose distance grows with x.
        auto& vertices = *static_cast<osg::Vec3Array*>(strip.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            const bool left = vertex.x() < -84.f;
            vertex.x() = left ? -96.f : 96.f;
            vertex.y() = vertex.y() < 0.f ? -12.f : 12.f;
            vertex.z() = left ? -1.f : -99.f;
        }
        vertices.dirty();
        strip.mGeometry->dirtyBound();

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(strip.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        cullFrame(*root, *view, 0);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const PrepassFrame frame = renderPrepassFrame(value, scene, *view, 1, 1, targets, true, true, {}, far);
        dropTargets(value, targets);
        if (frame.mPixels.size() != std::size_t{ sTransparencyWidth } * sTransparencyHeight * 4)
        {
            ADD_FAILURE() << "no colour readback";
            return result;
        }

        const float end = std::min(2000.f, far);
        const float start = 0.9f * end;
        const float nearEdge = std::sqrt(96.f * 96.f + 12.f * 12.f + 1.f);
        const float farEdge = std::sqrt(96.f * 96.f + 12.f * 12.f + 99.f * 99.f);
        const std::byte* clear = frame.mPixels.data();
        for (std::size_t row = 0; row < sTransparencyHeight; ++row)
        {
            for (std::size_t column = 0; column < sTransparencyWidth; ++column)
            {
                const float x = -100.f + (column + 0.5f) * 200.f / sTransparencyWidth;
                const float y = -100.f + (row + 0.5f) * 200.f / sTransparencyHeight;
                if (std::abs(x) > 95.f || std::abs(y) > 11.f)
                    continue;
                // The varying interpolates the corner distances.
                const float distance = nearEdge + (x + 96.f) / 192.f * (farEdge - nearEdge);
                const bool drawn
                    = std::memcmp(frame.mPixels.data() + (row * sTransparencyWidth + column) * 4, clear, 4) != 0;
                const bool depth = depthAt(frame, column, row) > 0.f;
                result.mDepthOnly += depth && !drawn;
                result.mColourOnly += drawn && !depth;
                if (distance < start - 3.f)
                {
                    ++result.mNear;
                    result.mNearDrawn += drawn;
                }
                else if (distance > end + 3.f)
                {
                    ++result.mPast;
                    result.mPastDrawn += drawn;
                }
                else if (distance > start + 3.f && distance < end - 3.f)
                {
                    ++result.mBand;
                    result.mBandDrawn += drawn;
                }
            }
        }
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, dithers_groundcover_across_its_fade)
    {
        Device& value = shared();

        // The band follows the far plane each frame.
        for (const float far : { 130.f, 120.f })
        {
            SCOPED_TRACE(far);
            const FadeCoverage coverage = renderGroundcoverFade(value, far);
            EXPECT_GT(coverage.mNear, 0);
            EXPECT_EQ(coverage.mNearDrawn, coverage.mNear);
            EXPECT_GT(coverage.mPast, 0);
            EXPECT_EQ(coverage.mPastDrawn, 0);
            EXPECT_GT(coverage.mBandDrawn, 0);
            EXPECT_LT(coverage.mBandDrawn, coverage.mBand);
            // Prepass and colour discard the same pixels.
            EXPECT_EQ(coverage.mDepthOnly, 0);
            EXPECT_EQ(coverage.mColourOnly, 0);
        }
    }

    TEST_F(MWRenderGpuSceneVk, renders_depth_state)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        std::array<TransparencySurface, 8> surfaces{
            makeColdSurface(*program, -72.f, 0.25f),
            makeColdSurface(*program, -72.f, 0.75f),
            makeColdSurface(*program, -40.f, 0.25f),
            makeColdSurface(*program, -40.f, 0.75f),
            makeColdSurface(*program, 16.f, 0.25f),
            makeColdSurface(*program, 16.f, 0.75f),
            makeColdSurface(*program, 44.f, 0.25f),
            makeColdSurface(*program, 44.f, 0.75f),
        };
        surfaces[0].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LEQUAL));
        surfaces[1].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::EQUAL));
        surfaces[2].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::ALWAYS));
        surfaces[3].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LESS));
        surfaces[4].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.2, 0.4));
        surfaces[5].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::EQUAL));
        surfaces[6].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::ALWAYS));
        surfaces[7].mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LESS));
        const auto setZ = [](TransparencySurface& surface, float z) {
            auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                vertex.z() = z;
            vertices.dirty();
            surface.mGeometry->dirtyBound();
        };
        setZ(surfaces[6], -50.f);
        setZ(surfaces[7], 50.f);

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (std::size_t i = 0; i < surfaces.size(); ++i)
        {
            surfaces[i].mGeometry->getOrCreateStateSet()->setRenderBinDetails(static_cast<int>(i), "DepthSortedBin");
            captured->addChild(surfaces[i].mRoot);
        }
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene rendered = renderScene(value, scene, *view, 0, 0, true);

        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 22, 16, 0.75f);
        expectAlpha(rendered, 40, 16, 0.25f);
        expectAlpha(rendered, 72, 16, 0.25f);
        expectAlpha(rendered, 87, 16, 0.75f);
        EXPECT_EQ(rendered.mDraws, 8u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_first_person_over_the_world)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface world = makeColdSurface(*program, -40.f, 0.75f);
        TransparencySurface arms = makeColdSurface(*program, -40.f, 0.25f);
        const auto setZ = [](TransparencySurface& surface, float z) {
            auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                vertex.z() = z;
            vertices.dirty();
            surface.mGeometry->dirtyBound();
        };
        // The world quad is nearer the camera.
        setZ(world, 50.f);
        setZ(arms, -50.f);
        arms.mGeometry->getOrCreateStateSet()->setRenderBinDetails(
            MWRender::RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(world.mRoot);
        captured->addChild(arms.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene without = renderScene(value, scene, *view, 0, 0, true);
        EXPECT_TRUE(scene.mScene->drawsFirstPerson());
        expectAlpha(without, 40, 16, 0.75f);
        EXPECT_EQ(without.mDraws, 1u);

        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);
        const RenderedScene with = renderScene(value, scene, *view, 1, 1, true, true);
        expectAlpha(with, 40, 16, 0.25f);
        EXPECT_EQ(with.mDraws, 2u);
    }

    TEST_F(MWRenderGpuSceneVk, takes_the_stage_bin_the_cull_takes)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        std::array world = { makeColdSurface(*program, -40.f, 0.75f), makeColdSurface(*program, 16.f, 0.75f) };
        TransparencySurface flash = makeColdSurface(*program, -40.f, 0.25f);
        TransparencySurface nested = makeColdSurface(*program, 16.f, 0.25f);
        // Only the unnested bin leaves the sky's bin.
        for (TransparencySurface* sky : { &flash, &nested })
        {
            sky->mRoot->getOrCreateStateSet()->setRenderBinDetails(MWRender::RenderBin_Sky, "RenderBin");
            osg::StateSet* state = sky->mGeometry->getOrCreateStateSet();
            state->setRenderBinDetails(MWRender::RenderBin_SunGlare, "RenderBin");
            state->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
        }
        flash.mGeometry->getStateSet()->setNestRenderBins(false);

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        for (TransparencySurface& surface : world)
        {
            auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
            for (osg::Vec3f& vertex : vertices)
                vertex.z() = 50.f;
            vertices.dirty();
            surface.mGeometry->dirtyBound();
            captured->addChild(surface.mRoot);
        }
        captured->addChild(flash.mRoot);
        captured->addChild(nested.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene rendered = renderScene(value, scene, *view, 0, 0, true);

        expectAlpha(rendered, 40, 16, 0.25f);
        expectAlpha(rendered, 72, 16, 0.75f);
    }

    TEST_F(MWRenderGpuSceneVk, captures_opaque_depth)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        addDepthScene(scene, *captured);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        expectDepthFrame(value, scene, *root, *view, 0, 0, targets, false, false);
        expectDepthFrame(value, scene, *root, *view, 1, 1, targets, true, false);
        const GpuState state = scene.mScene->state();
        ASSERT_EQ(state.mViews.size(), 1u);
        EXPECT_EQ(state.mViews[0].mDraws, 6u);
        dropTargets(value, targets);

        addStencilScene(scene, *root);
        targets = makeTargets(value, 128, 40, VK_FORMAT_D32_SFLOAT_S8_UINT);
        expectDepthFrame(value, scene, *root, *view, 2, 0, targets, false, true);
        dropTargets(value, targets);
    }

    /// Covers the view from left to right at z.
    void spanSurface(TransparencySurface& surface, float left, float right, float z)
    {
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
        {
            vertex.x() = (vertex.x() < 12.f ? left : right) * -z;
            vertex.y() = (vertex.y() < 0.f ? -0.8f : 0.8f) * -z;
            vertex.z() = z;
        }
        vertices.dirty();
        surface.mGeometry->dirtyBound();
    }

    /// Draws one frame's main pass, then what extra draws.
    template <class Extra>
    void drawAfterMain(Device& value, Scene& scene, osg::Node& root, osgUtil::SceneView& view,
        const DepthTargets& targets, VkSampleCountFlagBits samples, Extra&& extra)
    {
        cullFrame(root, view, 0);
        scene.mScene->sealFrame(0);
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(0);
        scene.mScene->recordFrame(0, 0);
        Clockwork::DrawPass pass = makePrepassPass(targets);
        const VkCommandBuffer commands = value.mRing->commands();
        SampledTargets sampled;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            sampled = makeSampledTargets(value, targets, samples);
        const Clockwork::MainSamples drawn = sampled.samples();
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, {}, pass, false,
            false, nullptr, nullptr, samples != VK_SAMPLE_COUNT_1_BIT ? &drawn : nullptr);
        extra(commands, pass);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        dropSampledTargets(value, sampled);
    }

    /// The same target after a main pass at the count.
    void expectDistortion(VkSampleCountFlagBits samples)
    {
        Device& value = shared();

        Scene scene(value);
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["distorionRTRatio"] = "0.25";
        scene.mShaders.setGlobalDefines(globals);
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        osg::ref_ptr<osg::Program> textured = makeDepthProgram(scene, false, true);
        ASSERT_NE(plain, nullptr);
        ASSERT_NE(textured, nullptr);
        TransparencySurface occluder
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(occluder);
        spanSurface(occluder, 0.f, 1.f, -6.f);
        osg::ref_ptr<osg::Texture2D> colour = makeTexture(makePixels(1, 1, GL_RGBA, { 191, 64, 0, 255 }));
        TransparencySurface distorting
            = makeSurface(*textured, colour, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(distorting);
        spanSurface(distorting, -1.f, 1.f, -8.f);
        SceneUtil::setupDistortion(*distorting.mGeometry, { .mStrength = 0.5f });
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(occluder.mRoot);
        captured->addChild(distorting.mRoot);
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = sTransparencyWidth / 4;
        options.mHeight = sTransparencyHeight / 4;
        const Vulkan::ImageHandle target = Vulkan::createTarget(*value.mDevice, options, "distortion test");
        drawAfterMain(
            value, scene, *root, *view, targets, samples, [&](VkCommandBuffer commands, Clockwork::DrawPass pass) {
                pass.mOpaqueDepth = targets.mOpaque.mSampleView;
                pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                Clockwork::drawDistortion(value.mDevice->commands(), commands, scene.mScene.get(), target, pass);
            });
        const std::vector<std::byte> pixels = readLevel(value, 1, target, 0, options.mWidth * options.mHeight * 4,
            VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const auto texel = [&](std::uint32_t column, std::uint32_t row) {
            const std::size_t at = (std::size_t{ row } * options.mWidth + column) * 4;
            return std::array<int, 4>{ std::to_integer<int>(pixels[at]), std::to_integer<int>(pixels[at + 1]),
                std::to_integer<int>(pixels[at + 2]), std::to_integer<int>(pixels[at + 3]) };
        };
        // Red offsets by half its signed value; green clamps.
        const std::array<int, 4> open = texel(7, 4);
        EXPECT_NEAR(open[0], 64, 1);
        EXPECT_EQ(open[1], 0);
        EXPECT_EQ(open[2], 0);
        EXPECT_EQ(open[3], 255);
        // The occluder hides it: no offset, blue set.
        EXPECT_EQ(texel(21, 4), (std::array<int, 4>{ 0, 0, 255, 255 }));
        EXPECT_EQ(texel(7, 0), (std::array<int, 4>{ 0, 0, 0, 255 }));
        Vulkan::destroyTarget(*value.mDevice, target);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, draws_distortion_into_its_own_target)
    {
        expectDistortion(VK_SAMPLE_COUNT_1_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, draws_distortion_at_one_sample_after_four)
    {
        expectDistortion(VK_SAMPLE_COUNT_4_BIT);
    }

    /// Lays the quad between the corners, x and y first.
    void placeQuad(TransparencySurface& surface, const osg::Vec3f& low, const osg::Vec3f& high)
    {
        auto& vertices = *static_cast<osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        const bool flat = low.z() == high.z();
        for (osg::Vec3f& vertex : vertices)
        {
            const bool right = vertex.x() > 0.f;
            const bool far = vertex.y() > 0.f;
            vertex.x() = right ? high.x() : low.x();
            vertex.y() = flat ? (far ? high.y() : low.y()) : low.y();
            vertex.z() = flat ? low.z() : (far ? high.z() : low.z());
        }
        vertices.dirty();
        surface.mGeometry->dirtyBound();
    }

    /// Self-lit particles of this size over the origin.
    osg::ref_ptr<osg::Node> makeFire(Scene& scene, float size)
    {
        osg::ref_ptr<osg::Program> program = makeDepthProgram(scene, true, false);
        if (program == nullptr)
            return nullptr;
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setEmission({ 1.f, 1.f, 1.f, 1.f });
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->addUniform(new osg::Uniform("particleSize", size));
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
        shape.setSizeRange(osgParticle::rangef(size, size));
        shape.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        particles->createParticle(nullptr);
        osg::ref_ptr<osg::Geode> geode = new osg::Geode;
        geode->addDrawable(particles);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform;
        root->addChild(geode);
        root->addChild(updater);
        return root;
    }

    /// The distortion target over a floor of this emission.
    std::vector<std::array<int, 4>> renderHeat(Device& value, float emission, float fire = 0.f, bool arms = false)
    {
        Scene scene(value);
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        if (plain == nullptr)
            return {};
        TransparencySurface floor
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(floor);
        placeQuad(floor, { -300.f, -300.f, 0.f }, { 300.f, 300.f, 0.f });
        auto* material = static_cast<SceneUtil::Material*>(
            floor.mGeometry->getStateSet()->getAttribute(osg::StateAttribute::MATERIAL));
        material->setEmission({ emission, emission, emission, 1.f });
        TransparencySurface wall
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(wall);
        placeQuad(wall, { -2000.f, 300.f, 0.f }, { 2000.f, 300.f, 1500.f });
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(floor.mRoot);
        captured->addChild(wall.mRoot);
        if (fire > 0.f)
        {
            osg::ref_ptr<osg::Node> particles = makeFire(scene, fire);
            if (particles == nullptr)
                return {};
            captured->addChild(particles);
        }
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
        view->setProjectionMatrixAsPerspective(60.0, double{ sTransparencyWidth } / sTransparencyHeight, 1.0, 1000.0);
        view->setViewMatrixAsLookAt(osg::Vec3d(0., -400., 120.), osg::Vec3d(0., 0., 60.), osg::Vec3d(0., 0., 1.));
        // The game names the main camera before its cull.
        scene.mScene->setPrepassCamera(view->getCamera());
        scene.mScene->prepareComposites();

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = sTransparencyWidth / 4;
        options.mHeight = sTransparencyHeight / 4;
        const Vulkan::ImageHandle target = Vulkan::createTarget(*value.mDevice, options, "heat test");
        drawAfterMain(value, scene, *root, *view, targets, VK_SAMPLE_COUNT_1_BIT,
            [&](VkCommandBuffer commands, Clockwork::DrawPass pass) {
                pass.mOpaqueDepth = targets.mOpaque.mSampleView;
                pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                // Every surface stands in for the arms.
                if (arms)
                    pass.mArmsDepth = targets.mOpaque.mSampleView;
                Clockwork::drawDistortion(value.mDevice->commands(), commands, scene.mScene.get(), target, pass);
            });
        const std::vector<std::byte> pixels = readLevel(value, 1, target, 0, options.mWidth * options.mHeight * 4,
            VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        std::vector<std::array<int, 4>> texels(std::size_t{ options.mWidth } * options.mHeight);
        for (std::size_t at = 0; at < texels.size(); ++at)
            for (std::size_t channel = 0; channel < 4; ++channel)
                texels[at][channel] = std::to_integer<int>(pixels[at * 4 + channel]);
        Vulkan::destroyTarget(*value.mDevice, target);
        dropTargets(value, targets);
        return texels;
    }

    TEST_F(MWRenderGpuSceneVk, shimmers_the_air_over_self_lit_floors)
    {
        Device& value = shared();

        const std::uint32_t columns = sTransparencyWidth / 4;
        const std::vector<std::array<int, 4>> hot = renderHeat(value, 1.f);
        const std::vector<std::array<int, 4>> cold = renderHeat(value, 0.f);
        ASSERT_EQ(hot.size(), cold.size());
        ASSERT_FALSE(hot.empty());
        constexpr std::array<int, 4> clear{ 0, 0, 0, 255 };
        // A plain floor leaves the target as cleared.
        for (const std::array<int, 4>& texel : cold)
            EXPECT_EQ(texel, clear);
        // Rays through the haze shift; the high wall does not.
        std::size_t shifted = 0;
        for (std::size_t at = hot.size() / 2; at < hot.size(); ++at)
            shifted += hot[at][0] + hot[at][1] > 0 ? 1 : 0;
        EXPECT_GT(shifted, hot.size() / 4);
        for (std::uint32_t column = 0; column < columns; ++column)
            EXPECT_EQ(hot[column], clear) << column;
    }

    /// Texels with an offset in red or green.
    std::size_t countShifted(const std::vector<std::array<int, 4>>& texels)
    {
        return static_cast<std::size_t>(std::count_if(
            texels.begin(), texels.end(), [](const std::array<int, 4>& texel) { return texel[0] + texel[1] > 0; }));
    }

    TEST_F(MWRenderGpuSceneVk, shimmers_over_large_fires_only)
    {
        Device& value = shared();

        // A campfire's flames against a torch's.
        const std::vector<std::array<int, 4>> large = renderHeat(value, 0.f, 42.f);
        const std::vector<std::array<int, 4>> small = renderHeat(value, 0.f, 15.f);
        ASSERT_FALSE(large.empty());
        ASSERT_EQ(large.size(), small.size());
        EXPECT_GT(countShifted(large), 0u);
        EXPECT_EQ(countShifted(small), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_arms_out_of_the_heat)
    {
        Device& value = shared();

        const std::vector<std::array<int, 4>> free = renderHeat(value, 1.f);
        const std::vector<std::array<int, 4>> covered = renderHeat(value, 1.f, 0.f, true);
        ASSERT_FALSE(covered.empty());
        ASSERT_EQ(free.size(), covered.size());
        ASSERT_GT(countShifted(free), free.size() / 4);
        // Texels over a surface flag occlusion and never shift.
        std::size_t flagged = 0;
        for (std::size_t at = 0; at < free.size(); ++at)
        {
            if (covered[at][2] == 255)
            {
                EXPECT_EQ(covered[at][0] + covered[at][1], 0) << at;
            }
            flagged += free[at][0] + free[at][1] > 0 && covered[at][2] == 255 ? 1 : 0;
        }
        EXPECT_GT(flagged, free.size() / 4);
    }

    void expectPostDepth(VkSampleCountFlagBits samples)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        osg::ref_ptr<osg::Program> textured = makeDepthProgram(scene, false, true);
        ASSERT_NE(plain, nullptr);
        ASSERT_NE(textured, nullptr);
        TransparencySurface back
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(back);
        spanSurface(back, -1.f, 1.f, -10.f);
        osg::ref_ptr<osg::Texture2D> hole = makeTexture(
            makePixels(2, 2, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 255 }));
        TransparencySurface clipped
            = makeSurface(*textured, hole, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        TransparencySurface faint
            = makeSurface(*plain, nullptr, 0.f, 0.3f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        spanSurface(clipped, -1.f, 0.f, -6.f);
        spanSurface(faint, 0.f, 1.f, -5.f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(back.mRoot);
        for (TransparencySurface* surface : { &clipped, &faint })
        {
            setUnitAlpha(*surface);
            osg::StateSet* state = surface->mGeometry->getOrCreateStateSet();
            state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
            state->setRenderBinDetails(10, "DepthSortedBin");
            captured->addChild(surface->mRoot);
        }
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        drawAfterMain(value, scene, *root, *view, targets, samples,
            [&](VkCommandBuffer commands, const Clockwork::DrawPass& pass) {
                Clockwork::drawPostDepth(value.mDevice->commands(), commands, *scene.mScene, targets.mOpaque, pass);
            });
        const std::vector<std::byte> depth = readLevel(
            value, 1, targets.mOpaque, 0, sTransparencyWidth * sTransparencyHeight * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        const auto at = [&](std::size_t column, std::size_t row) {
            float result = 0.f;
            std::memcpy(&result, depth.data() + (row * sTransparencyWidth + column) * 4, sizeof(result));
            return result;
        };
        // The clipped surface's hole shows the back.
        const float background = at(44, 24);
        EXPECT_GT(background, 0.f);
        EXPECT_GT(at(11, 24), background);
        // The depth shader clips a material below half alpha.
        EXPECT_FLOAT_EQ(at(84, 24), background);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, draws_blended_depth_for_post)
    {
        expectPostDepth(VK_SAMPLE_COUNT_1_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, draws_blended_depth_at_one_sample_after_four)
    {
        expectPostDepth(VK_SAMPLE_COUNT_4_BIT);
    }

    TEST_F(MWRenderGpuSceneVk, post_depth_keeps_morphs)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> plain = makeDepthProgram(scene, false, false);
        osg::ref_ptr<osg::Program> soft = makeDepthProgram(scene, true, false);
        ASSERT_NE(plain, nullptr);
        ASSERT_NE(soft, nullptr);
        TransparencySurface back
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(back);
        spanSurface(back, -1.f, 1.f, -10.f);
        // A morphing head and a particle both rebuild each frame.
        TransparencySurface head
            = makeSurface(*plain, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        TransparencySurface particle
            = makeSurface(*soft, nullptr, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        spanSurface(head, -1.f, -0.3f, -6.f);
        spanSurface(particle, 0.3f, 1.f, -5.f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(back.mRoot);
        for (TransparencySurface* surface : { &head, &particle })
        {
            setUnitAlpha(*surface);
            setSoftState(*surface);
            surface->mGeometry->setDataVariance(osg::Object::DYNAMIC);
            surface->mGeometry->getOrCreateStateSet()->setRenderBinDetails(10, "DepthSortedBin");
            captured->addChild(surface->mRoot);
        }
        osg::Group* root = captureUnderRoot(scene, *captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);

        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        drawAfterMain(value, scene, *root, *view, targets, VK_SAMPLE_COUNT_1_BIT,
            [&](VkCommandBuffer commands, const Clockwork::DrawPass& pass) {
                Clockwork::drawPostDepth(value.mDevice->commands(), commands, *scene.mScene, targets.mOpaque, pass);
            });
        // The surfaces took the mutable mesh path.
        EXPECT_NE(GpuSceneVkFixture::device(*scene.mScene).mMutableVertices[0].mBuffer, VK_NULL_HANDLE);
        const std::vector<std::byte> depth = readLevel(
            value, 1, targets.mOpaque, 0, sTransparencyWidth * sTransparencyHeight * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        const auto at = [&](std::size_t column, std::size_t row) {
            float result = 0.f;
            std::memcpy(&result, depth.data() + (row * sTransparencyWidth + column) * 4, sizeof(result));
            return result;
        };
        const float background = at(56, 16);
        EXPECT_GT(background, 0.f);
        // Post effects see the head, as classic's post-pass draws it.
        EXPECT_GT(at(11, 16), background);
        EXPECT_FLOAT_EQ(at(100, 16), background);
        dropTargets(value, targets);
    }
}
