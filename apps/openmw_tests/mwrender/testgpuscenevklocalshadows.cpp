#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/misc/constants.hpp>
#include <components/misc/osguservalues.hpp>
#include <components/nifosg/particle.hpp>
#include <components/sceneutil/farshadow.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/texmat.hpp>
#include <components/sceneutil/worldshadows.hpp>
#include <components/settings/values.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/Program>
#include <osg/Switch>
#include <osgParticle/BoxPlacer>
#include <osgParticle/ConstantRateCounter>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgUtil/StateGraph>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// Extended reach leaves three tenths.
    constexpr float sReached = sLit * 0.3f;

    constexpr std::uint32_t sSlotWidth = 128;
    /// The caster's feet sit at the origin.
    constexpr float sPeelMargin = 8.f;

    struct PeelFixture
    {
        osg::ref_ptr<osg::Group> mRoot;
        std::array<osg::ref_ptr<osg::Camera>, Vulkan::Bindings::sShadowPasses> mSlots;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    osg::ref_ptr<osg::Camera> makeSlotCamera(int pass, unsigned int cullMask)
    {
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setName("ShadowCamera");
        camera->setUserValue("clockworkShadowSlot", 0);
        camera->setUserValue("clockworkShadowPass", pass);
        camera->setUserValue("clockworkShadowRows", 1);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->setRenderOrder(osg::Camera::PRE_RENDER, pass);
        camera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setNodeMask(Mask_RenderToTexture);
        camera->setCullMask(cullMask);
        camera->setViewport(0, 0, static_cast<int>(sSlotWidth), static_cast<int>(sSlotWidth));
        camera->setViewMatrix(shadowEye());
        camera->setProjectionMatrixAsOrtho(-sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 120.);
        camera->setCullingMode(camera->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        return camera;
    }

    /// Splits a quad into cells squared with their own corners.
    void splitQuad(osg::Geometry& geometry, const osg::Vec3f& corner, const osg::Vec3f& across, const osg::Vec3f& along,
        unsigned int cells)
    {
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec2Array> uvs = new osg::Vec2Array;
        for (unsigned int row = 0; row <= cells; ++row)
            for (unsigned int column = 0; column <= cells; ++column)
            {
                const osg::Vec2f uv(static_cast<float>(column) / cells, static_cast<float>(row) / cells);
                vertices->push_back(corner + across * uv.x() + along * uv.y());
                normals->push_back(osg::Vec3f(0.f, 0.f, 1.f));
                uvs->push_back(uv);
            }
        osg::ref_ptr<osg::DrawElementsUShort> triangles = new osg::DrawElementsUShort(GL_TRIANGLES);
        for (unsigned int row = 0; row < cells; ++row)
            for (unsigned int column = 0; column < cells; ++column)
            {
                const unsigned int at = row * (cells + 1) + column;
                const unsigned int above = at + cells + 1;
                for (const unsigned int index : { at, at + 1, above + 1, at, above + 1, above })
                    triangles->push_back(static_cast<GLushort>(index));
            }
        geometry.setVertexArray(vertices);
        geometry.setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        geometry.setTexCoordArray(0, uvs, osg::Array::BIND_PER_VERTEX);
        geometry.removePrimitiveSet(0, geometry.getNumPrimitiveSets());
        geometry.addPrimitiveSet(triangles);
    }

    void placeQuad(Scene& scene, osg::Program& program, const osg::Vec3f& corner, const osg::Vec3f& across,
        const osg::Vec3f& along, unsigned int mask, const osg::StateSet* receiver = nullptr, unsigned int cells = 1)
    {
        osg::ref_ptr<osg::Group> node = makeQuadNode(program, corner, across, along, nullptr, mask);
        if (cells > 1)
            splitQuad(*node->getChild(0)->asGeometry(), corner, across, along, cells);
        if (receiver != nullptr)
            node->getChild(0)->getOrCreateStateSet()->merge(*receiver);
        scene.mScene->capture(*node, GpuProducer::Animation, mask);
        scene.mScene->getNode()->addChild(node);
    }

    /// One caster above four blocker strips.
    PeelFixture makePeelFixture(Scene& scene)
    {
        PeelFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        EXPECT_NE(program, nullptr);
        const osg::Vec3f wide(0.f, 2.f * sShadowExtent, 0.f);
        const osg::Vec3f strip(20.f, 0.f, 0.f);
        const osg::Vec3f edge(-sShadowExtent, -sShadowExtent, 0.f);
        // The caster fills the cell.
        placeQuad(scene, *program, edge + osg::Vec3f(0.f, 0.f, sCasterHeight),
            osg::Vec3f(2.f * sShadowExtent, 0.f, 0.f), wide, Mask_Object);
        // In front of the caster.
        placeQuad(scene, *program, edge + osg::Vec3f(0.f, 0.f, 40.f), strip, wide, Mask_Static);
        // Wound away from the light.
        placeQuad(scene, *program, edge + osg::Vec3f(20.f, 0.f, 12.f), wide, strip, Mask_Static);
        // The floor the caster stands on.
        placeQuad(scene, *program, edge + osg::Vec3f(40.f, 0.f, 0.f), strip, wide, Mask_Static);
        // A shelf above the band.
        placeQuad(scene, *program, edge + osg::Vec3f(60.f, 0.f, 12.f), strip, wide, Mask_Static);

        result.mSlots[0] = makeSlotCamera(0, Mask_Scene | Mask_Object);
        result.mSlots[1] = makeSlotCamera(1, Mask_Scene | Mask_Static);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        for (const osg::ref_ptr<osg::Camera>& camera : result.mSlots)
        {
            camera->addChild(shared);
            result.mRoot->addChild(camera);
        }

        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(sSlotWidth), static_cast<int>(sSlotWidth));
        result.mView->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 120.);
        result.mView->setViewMatrix(shadowEye());
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_Object | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    struct SlotAtlas
    {
        Vulkan::ImageHandle mImage;
        std::array<VkImageView, Vulkan::Bindings::sShadowPasses> mLayers{};
        VkImageView mCaster = VK_NULL_HANDLE;
        VkImageView mArray = VK_NULL_HANDLE;
    };

    SlotAtlas makeSlotAtlas(Device& value)
    {
        SlotAtlas result;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = sSlotWidth;
        options.mHeight = sSlotWidth;
        options.mLayers = Vulkan::Bindings::sShadowPasses;
        result.mImage = Vulkan::createTarget(*value.mDevice, options, "peel test atlas");
        for (std::uint32_t layer = 0; layer < result.mLayers.size(); ++layer)
        {
            VkImageViewCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            info.image = result.mImage.mImage;
            info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            info.format = options.mFormat;
            info.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1 };
            Vulkan::check(
                value.mDevice->commands().createView(&info, nullptr, &result.mLayers[layer]), "vkCreateImageView");
        }
        VkImageViewCreateInfo caster{};
        caster.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        caster.image = result.mImage.mImage;
        caster.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        caster.format = options.mFormat;
        caster.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        Vulkan::check(value.mDevice->commands().createView(&caster, nullptr, &result.mCaster), "vkCreateImageView");
        VkImageViewCreateInfo both = caster;
        both.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, Vulkan::Bindings::sShadowPasses };
        Vulkan::check(value.mDevice->commands().createView(&both, nullptr, &result.mArray), "vkCreateImageView");
        return result;
    }

    void dropSlotAtlas(Device& value, SlotAtlas& atlas)
    {
        for (VkImageView& layer : atlas.mLayers)
            if (layer != VK_NULL_HANDLE)
                value.mDevice->commands().destroyView(layer, nullptr);
        if (atlas.mCaster != VK_NULL_HANDLE)
            value.mDevice->commands().destroyView(atlas.mCaster, nullptr);
        if (atlas.mArray != VK_NULL_HANDLE)
            value.mDevice->commands().destroyView(atlas.mArray, nullptr);
        Vulkan::destroyTarget(*value.mDevice, atlas.mImage);
    }

    /// Draws the caster layer, then the peeled blockers.
    void drawSlotPasses(
        Device& value, Scene& scene, PeelFixture& fixture, const SlotAtlas& atlas, VkCommandBuffer commands)
    {
        for (std::uint32_t pass = 0; pass < Vulkan::Bindings::sShadowPasses; ++pass)
        {
            imageBarrier(commands, atlas.mImage.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, pass);
            Clockwork::DrawPass draw = makeShadowPass(sSlotWidth, sSlotWidth);
            draw.mDepthFormat = atlas.mImage.mFormat;
            draw.mCamera = fixture.mSlots[pass].get();
            draw.mShadowSlot = 0;
            draw.mShadowPass = pass;
            draw.mProjection = fixture.mSlots[pass]->getProjectionMatrix();
            draw.mLocalBlockers = true;
            // Slot passes clip at the light, as the driver's do.
            draw.mCasting.mClamp = false;

            VkRenderingAttachmentInfo attachment{};
            attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            attachment.imageView = atlas.mLayers[pass];
            attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.clearValue.depthStencil.depth = 1.f;

            VkRenderingInfo rendering{};
            rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            rendering.renderArea = { { 0, 0 }, { sSlotWidth, sSlotWidth } };
            rendering.layerCount = 1;
            rendering.pDepthAttachment = &attachment;

            value.mDevice->commands().beginRendering(commands, &rendering);
            const VkViewport viewport{ 0, static_cast<float>(sSlotWidth), static_cast<float>(sSlotWidth),
                -static_cast<float>(sSlotWidth), 0, 1 };
            const VkRect2D scissor{ { 0, 0 }, { sSlotWidth, sSlotWidth } };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdSetScissor(commands, 0, 1, &scissor);
            scene.mScene->draw(draw);
            value.mDevice->commands().endRendering(commands);
            if (pass == 0)
                Clockwork::peelBarrier(value.mDevice->commands(), commands, atlas.mImage);
        }
    }

    /// The blocker layer after the peel.
    std::vector<std::byte> renderPeelFrame(Device& value, Scene& scene, PeelFixture& fixture, const SlotAtlas& atlas)
    {
        constexpr unsigned int frame = 1;
        constexpr std::size_t slot = 1;
        scene.mScene->setPrepassCamera(fixture.mView->getCamera());
        Clockwork::LocalShadowState local;
        local.mAtlas = atlas.mCaster;
        local.mCaster = atlas.mCaster;
        local.mCount = 1;
        local.mFloorMargin = sPeelMargin;
        local.mBlockers = true;
        // The slot upload records a copy.
        value.mRing->begin(slot);
        scene.mScene->setLocalShadows(local);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        drawSlotPasses(value, scene, fixture, atlas, commands);
        imageBarrier(commands, atlas.mImage.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        return readLevel(value, next, atlas.mImage, 0, sSlotWidth * sSlotWidth * 4, VK_IMAGE_ASPECT_DEPTH_BIT, 1);
    }

    /// Samples the blocker layer at y zero.
    float blockerDepth(const std::vector<std::byte>& layer, float x)
    {
        const std::size_t column = static_cast<std::size_t>((x + sShadowExtent) / (2.f * sShadowExtent) * sSlotWidth);
        float value = 0.f;
        const std::size_t row = sSlotWidth / 2;
        std::memcpy(&value, layer.data() + (row * sSlotWidth + column) * 4, sizeof(value));
        return value;
    }

    TEST_F(MWRenderGpuSceneVk, peels_the_blocker_layer)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makePeelFixture(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const std::vector<std::byte> blockers = renderPeelFrame(value, scene, fixture, atlas);
        ASSERT_EQ(blockers.size(), sSlotWidth * sSlotWidth * 4);

        // A surface outside the caster's shadow.
        EXPECT_NEAR(blockerDepth(blockers, -30.f), 1.f, 0.001f);
        // Back faces never block.
        EXPECT_NEAR(blockerDepth(blockers, -10.f), 1.f, 0.001f);
        // The floor under the caster blocks.
        EXPECT_NEAR(blockerDepth(blockers, 10.f), 0.49580f, 0.001f);
        // A shelf above the floor blocks.
        EXPECT_NEAR(blockerDepth(blockers, 30.f), 0.39496f, 0.001f);
        dropSlotAtlas(value, atlas);
    }

    /// A forty-five degree light along x.
    constexpr float sDropDepth = 30.f;
    constexpr float sDropEdge = 0.f;
    constexpr float sDropFeet = -20.f;
    constexpr float sDropHeight = 40.f;
    constexpr float sDropNear = 30.f;
    constexpr float sDropFar = 180.f;
    constexpr std::uint32_t sDropWidth = 256;

    osg::Matrixd dropEye()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(-60., 0., 60.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
    }

    /// Perspective, as a slot fits one.
    osg::Matrixd dropLight()
    {
        return osg::Matrixd::frustum(-36., 36., -36., 36., sDropNear, sDropFar);
    }

    /// Mirrors the shadow manager's slot matrix.
    osg::Matrixf slotSpace(const osg::Matrixd& view, const osg::Matrixd& projection)
    {
        osg::Matrixf toTexture = osg::Matrixf::scale(0.5f, -0.5f, 1.f) * osg::Matrixf::translate(0.5f, 0.5f, 0.f);
        toTexture(2, 2) = 0.5f;
        toTexture(3, 2) = 0.5f;
        return osg::Matrixf(view) * osg::Matrixf(projection) * toTexture;
    }

    /// Bands: a drop, a step, a face.
    PeelFixture makeDropFixture(
        Scene& scene, const osg::StateSet* receiver = nullptr, unsigned int cells = 1, bool perPixel = false)
    {
        PeelFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, perPixel);
        EXPECT_NE(program, nullptr);
        const osg::Vec3f bandA(0.f, 24.f, 0.f);
        // One standing caster serves every band.
        placeQuad(scene, *program, osg::Vec3f(sDropFeet, -40.f, 0.f), osg::Vec3f(0.f, 80.f, 0.f),
            osg::Vec3f(0.f, 0.f, sDropHeight), Mask_Object);
        // Upper floor, edge, lower floor.
        placeQuad(scene, *program, osg::Vec3f(-40.f, -40.f, 0.f), osg::Vec3f(sDropEdge + 40.f, 0.f, 0.f), bandA,
            Mask_Static, receiver, cells);
        placeQuad(scene, *program, osg::Vec3f(sDropEdge, -40.f, -sDropDepth), osg::Vec3f(40.f - sDropEdge, 0.f, 0.f),
            bandA, Mask_Static, receiver, cells);
        // The step, within the floor margin.
        placeQuad(scene, *program, osg::Vec3f(-40.f, -12.f, 0.f), osg::Vec3f(80.f, 0.f, 0.f), bandA, Mask_Static,
            receiver, cells);
        placeQuad(scene, *program, osg::Vec3f(-12.f, -12.f, 6.f), osg::Vec3f(8.f, 0.f, 0.f), bandA, Mask_Static,
            receiver, cells);
        // A steep face behind the caster.
        placeQuad(scene, *program, osg::Vec3f(-40.f, 16.f, 0.f), osg::Vec3f(80.f, 0.f, 0.f), bandA, Mask_Static,
            receiver, cells);
        placeQuad(scene, *program, osg::Vec3f(4.f, 16.f, 0.f), osg::Vec3f(6.f, 0.f, 16.f), bandA, Mask_Static, receiver,
            cells);

        result.mSlots[0] = makeSlotCamera(0, Mask_Scene | Mask_Object);
        result.mSlots[1] = makeSlotCamera(1, Mask_Scene | Mask_Static);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        for (const osg::ref_ptr<osg::Camera>& camera : result.mSlots)
        {
            camera->setViewMatrix(dropEye());
            camera->setProjectionMatrix(dropLight());
            camera->addChild(shared);
            result.mRoot->addChild(camera);
        }

        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(sDropWidth), static_cast<int>(sDropWidth));
        result.mView->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 200.);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 80.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    SceneUtil::LocalShadowManager::SlotData dropSlot(bool floored)
    {
        SceneUtil::LocalShadowManager::SlotData data{};
        data.mMatrix = slotSpace(dropEye(), dropLight());
        const float range = sDropFar - sDropNear;
        data.mProjection = osg::Vec4f(sDropFar / range, sDropNear * sDropFar / range,
            static_cast<float>(dropLight()(0, 0)) * 0.5f, static_cast<float>(dropLight()(1, 1)) * 0.5f);
        const float edge = 1.f / static_cast<float>(sSlotWidth);
        data.mRect = osg::Vec4f(edge, edge, 1.f - edge, 1.f - edge);
        data.mAnchor = osg::Vec4f(sDropFeet, 0.f, 0.f, 1000.f);
        data.mVolume = osg::Vec4f(0.f, 0.f, 0.f, 500.f);
        data.mLight = osg::Vec4f(-60.f, 0.f, 60.f, 4000.f);
        data.mAttenuation = osg::Vec4f(0.f, 0.01f, 0.f, 0.f);
        data.mColor = osg::Vec4f(1.f, 1.f, 1.f, 0.f);
        data.mWeight = osg::Vec4f(1.f, 0.f, 0.f, 0.f);
        // Both lattices span the whole scene.
        data.mFloor.fill(osg::Vec4f(-512.f, -512.f, 1.f / 64.f, 0.f));
        for (auto& cells : data.mFloorCells)
            cells.fill(floored ? ~0u : 0u);
        return data;
    }

    /// Both slot passes, then a lit frame.
    ShadowRender renderSlotFrame(Device& value, Scene& scene, PeelFixture& fixture, const SlotAtlas& atlas,
        const std::vector<SceneUtil::LocalShadowManager::SlotData>& slots, float margin, unsigned int frame,
        bool cached = false, bool game = false)
    {
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        const DepthTargets targets = makeTargets(value, sDropWidth, sDropWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->setPrepassCamera(fixture.mView->getCamera());
        Vulkan::ImageHandle surface;
        if (cached)
        {
            Vulkan::TargetOptions options;
            options.mFormat = VK_FORMAT_R32G32_UINT;
            options.mWidth = options.mHeight = sDropWidth;
            options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            surface = Vulkan::createTarget(*value.mDevice, options, "slot test surface");
            scene.mScene->resizeDepthPyramid(targets.mDepth, true, true);
        }
        Clockwork::LocalShadowState local;
        local.mAtlas = atlas.mArray;
        local.mCaster = atlas.mCaster;
        local.mCount = static_cast<int>(slots.size());
        local.mFloorMargin = margin;
        local.mBlockers = true;
        if (cached)
            local.mReach = osg::Vec3f(8.f, 8.f, 64.f);
        std::copy(slots.begin(), slots.end(), local.mSlots.begin());
        // The slot upload records a copy.
        value.mRing->begin(slot);
        scene.mScene->setLocalShadows(local);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        drawSlotPasses(value, scene, fixture, atlas, commands);
        // Layer zero already reads.
        imageBarrier(commands, atlas.mImage.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, 1);

        Clockwork::DrawPass main = makeShadowPass(sDropWidth, sDropWidth);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = fixture.mView->getCamera();
        main.mLocalCount = static_cast<int>(slots.size());
        main.mLocalFloor = margin;
        main.mLocalBlockers = true;
        // Extended reach darkens without a light grid.
        main.mLocalReach = osg::Vec3f(8.f, 8.f, 64.f);
        if (cached)
        {
            Clockwork::DrawPass prepass = main;
            prepass.mPhase = Clockwork::DrawPhase::Prepass;
            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,
                { sDropWidth, sDropWidth }, prepass, true, nullptr, VK_NULL_HANDLE, 0, &surface);
            EXPECT_TRUE(scene.mScene->shadeSlots(surface, fixture.mView->getProjectionMatrix()));
            main.mSlotRead = true;
        }
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        {
            main.mScene.mPipelines = game ? Clockwork::PipelineMode::Async : Clockwork::PipelineMode::Build;
            const Clockwork::CompileScope compiles(game ? Clockwork::Compiles::Reported : Clockwork::Compiles::Allowed);
            Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
                targets.mDepth, targets.mOpaque, { sDropWidth, sDropWidth }, clear, main, false, cached);
        }
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = sDropWidth;
        result.mHeight = sDropWidth;
        result.mPixels
            = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0, sDropWidth * sDropWidth * 4);
        dropTargets(value, targets);
        Vulkan::destroyTarget(*value.mDevice, surface);
        return result;
    }

    ShadowRender renderDropFrame(
        Device& value, Scene& scene, PeelFixture& fixture, const SlotAtlas& atlas, float margin, bool floored = false)
    {
        return renderSlotFrame(value, scene, fixture, atlas, { dropSlot(floored) }, margin, 1);
    }

    /// Overhead: world x and y map directly.
    void expectWorldShade(const ShadowRender& frame, float x, float y, float expected)
    {
        const float u = (x + sShadowExtent) / (2.f * sShadowExtent);
        const float v = (sShadowExtent - y) / (2.f * sShadowExtent);
        EXPECT_NEAR(shade(frame, u, v), expected, 0.05f) << x << ',' << y;
    }

    TEST(MWRenderClockworkSlots, takes_the_slot_pass_on_every_entry)
    {
        struct SettingsGuard
        {
            bool mActor = Settings::shadows().mActorShadows;
            bool mLocal = Settings::shadows().mLocalActorShadows;
            bool mUpgrades = Settings::shadows().mUpgrades;
            ~SettingsGuard()
            {
                Settings::shadows().mActorShadows.set(mActor);
                Settings::shadows().mLocalActorShadows.set(mLocal);
                Settings::shadows().mUpgrades.set(mUpgrades);
            }
        } settings;
        Settings::shadows().mActorShadows.set(true);
        Settings::shadows().mLocalActorShadows.set(true);
        Settings::shadows().mUpgrades.set(true);
        // The R9 290X: 1.2 entry, no libraries, 3461 MiB.
        Vulkan::VulkanCaps caps;
        caps.mEntry = Vulkan::Entry::Vulkan12;
        caps.mPipelineLibrary = false;
        caps.mBudget = VkDeviceSize{ 3461 } << 20;
        caps.mSamples = VK_SAMPLE_COUNT_1_BIT;
        caps.mIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
        EXPECT_TRUE(Clockwork::slotSurfaceWanted(caps));
        caps.mEntry = Vulkan::Entry::Vulkan14;
        caps.mPipelineLibrary = true;
        EXPECT_TRUE(Clockwork::slotSurfaceWanted(caps));
        caps.mBudget = (VkDeviceSize{ 3 } << 30) - 1;
        EXPECT_FALSE(Clockwork::slotSurfaceWanted(caps));
        caps.mBudget = VkDeviceSize{ 3 } << 30;
        caps.mSamples = VK_SAMPLE_COUNT_8_BIT;
        EXPECT_FALSE(Clockwork::slotSurfaceWanted(caps));
        caps.mSamples = VK_SAMPLE_COUNT_4_BIT;
        EXPECT_TRUE(Clockwork::slotSurfaceWanted(caps));
        // The Steam Deck: 4800 MiB heap, 14848 MiB RAM.
        caps.mBudget = Vulkan::plannedBudget(VkDeviceSize{ 4800 } << 20, std::uint64_t{ 14848 } << 20, false);
        EXPECT_TRUE(Clockwork::slotSurfaceWanted(caps));
        caps.mEntry = Vulkan::Entry::Vulkan12;
        caps.mPipelineLibrary = false;
        caps.mBudget = Vulkan::plannedBudget(VkDeviceSize{ 3461 } << 20, std::uint64_t{ 8 } << 30, true);
        EXPECT_TRUE(Clockwork::slotSurfaceWanted(caps));
        Settings::shadows().mLocalActorShadows.set(false);
        EXPECT_FALSE(Clockwork::slotSurfaceWanted(caps));
    }

    TEST_F(MWRenderGpuSceneVk, switches_actor_slot_variants)
    {
        Device& value = shared();
        for (const bool blended : { false, true })
        {
            SCOPED_TRACE(blended);
            CasterScene scene(value, shadowDefines(1));
            osg::ref_ptr<osg::StateSet> receiver;
            if (blended)
            {
                receiver = new osg::StateSet;
                receiver->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE));
                receiver->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::PROTECTED);
                receiver->setRenderBinDetails(10, "DepthSortedBin");
            }
            PeelFixture fixture = makeDropFixture(scene, receiver, 1, blended);
            cullFrame(*fixture.mRoot, *fixture.mView, 0);
            SlotAtlas atlas = makeSlotAtlas(value);
            std::array<ShadowRender, 6> images;
            for (unsigned int frame = 1; frame <= images.size(); ++frame)
            {
                cullFrame(*fixture.mRoot, *fixture.mView, frame);
                scene.mScene->sealFrame(frame);
                std::vector<SceneUtil::LocalShadowManager::SlotData> slots;
                if (frame == 1 || frame == 5)
                    slots.push_back(dropSlot(false));
                const bool game = blended && (frame == 2 || frame == 6);
                const auto misses = Clockwork::CompileScope::misses();
                images[frame - 1]
                    = renderSlotFrame(value, scene, fixture, atlas, slots, sPeelMargin, frame, false, game);
                EXPECT_EQ(images[frame - 1].mPixels.size(), sDropWidth * sDropWidth * 4);
                if (game)
                {
                    EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
                }
                if (frame == 3)
                {
                    EXPECT_TRUE(scene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
                }
                const auto keys = scene.mScene->pipelines()->keys();
                if (frame <= 2 || !blended)
                {
                    EXPECT_TRUE(std::all_of(
                        keys.begin(), keys.end(), [](const Clockwork::PipelineKey& key) { return key.mLocalSlots; }));
                }
                else
                {
                    EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const Clockwork::PipelineKey& key) {
                        return key.mBlend && !key.mDepthOnly && !key.mLocalSlots;
                    }));
                }
            }
            expectWorldShade(images[0], -10.f, -28.f, sReached);
            expectWorldShade(images[1], -10.f, -28.f, sLit);
            EXPECT_EQ(images[1].mPixels, images[2].mPixels);
            EXPECT_EQ(images[1].mPixels, images[3].mPixels);
            EXPECT_EQ(images[0].mPixels, images[4].mPixels);
            EXPECT_EQ(images[1].mPixels, images[5].mPixels);
            dropSlotAtlas(value, atlas);
        }
    }

    TEST_F(MWRenderGpuSceneVk, culls_distant_actor_slots)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::StateSet> receiver = new osg::StateSet;
        receiver->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE));
        receiver->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::PROTECTED);
        receiver->setAttributeAndModes(new osg::Depth(osg::Depth::LESS, 0., 1., false));
        receiver->setRenderBinDetails(10, "DepthSortedBin");
        PeelFixture fixture = makeDropFixture(scene, receiver);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        SlotAtlas atlas = makeSlotAtlas(value);
        std::array<ShadowRender, 5> images;
        for (unsigned int frame = 1; frame <= images.size(); ++frame)
        {
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            auto slot = dropSlot(false);
            if (frame <= 2 || frame == 5)
                slot.mAnchor.x() += 4000.f;
            images[frame - 1] = renderSlotFrame(value, scene, fixture, atlas, { slot }, sPeelMargin, frame);
            ASSERT_EQ(images[frame - 1].mPixels.size(), sDropWidth * sDropWidth * 4);
            if (frame == 1)
            {
                ASSERT_TRUE(scene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
            }
        }
        expectWorldShade(images[0], -10.f, -28.f, sLit);
        EXPECT_EQ(images[0].mPixels, images[1].mPixels);
        expectWorldShade(images[2], -10.f, -28.f, sReached);
        EXPECT_EQ(images[2].mPixels, images[3].mPixels);
        EXPECT_EQ(images[0].mPixels, images[4].mPixels);
        const auto keys = scene.mScene->pipelines()->keys();
        EXPECT_TRUE(std::any_of(keys.begin(), keys.end(),
            [](const Clockwork::PipelineKey& key) { return key.mBlend && !key.mDepthOnly && key.mLocalSlots; }));
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_a_shadow_across_a_drop)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeDropFixture(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered = renderDropFrame(value, scene, fixture, atlas, sPeelMargin);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        // The upper floor takes the feet.
        expectWorldShade(rendered, -10.f, -28.f, sReached);
        expectWorldShade(rendered, -30.f, -28.f, sLit);
        // The ledge hides its own foot.
        expectWorldShade(rendered, 4.f, -28.f, sLit);
        // The feet plane drapes past it.
        expectWorldShade(rendered, 28.f, -28.f, sReached);
        expectWorldShade(rendered, 34.f, -28.f, sReached);
        // The step does not cut the shadow.
        expectWorldShade(rendered, -8.f, 0.f, sReached);
        expectWorldShade(rendered, -30.f, 0.f, sLit);
        // A steep face keeps its shadow.
        expectWorldShade(rendered, 5.8f, 28.f, sReached);
        expectWorldShade(rendered, -30.f, 28.f, sLit);
        // Two margins tall, it hides that floor.
        expectWorldShade(rendered, 16.f, 28.f, sLit);
        expectWorldShade(rendered, 28.f, 28.f, sReached);
        dropSlotAtlas(value, atlas);
    }

    /// A drop inside two margins keeps the shadow.
    TEST_F(MWRenderGpuSceneVk, keeps_a_shadow_on_a_shallow_drop)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeDropFixture(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered = renderDropFrame(value, scene, fixture, atlas, sDropDepth * 0.8f);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        // The lower floor still takes the feet.
        expectWorldShade(rendered, 4.f, -28.f, sReached);
        expectWorldShade(rendered, 20.f, -28.f, sReached);
        expectWorldShade(rendered, -10.f, -28.f, sReached);
        expectWorldShade(rendered, -30.f, -28.f, sLit);
        dropSlotAtlas(value, atlas);
    }

    /// A floor overhead keeps the room lit.
    TEST_F(MWRenderGpuSceneVk, keeps_a_room_below_lit)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeDropFixture(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered = renderDropFrame(value, scene, fixture, atlas, sPeelMargin, true);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        expectWorldShade(rendered, 28.f, -28.f, sLit);
        expectWorldShade(rendered, 34.f, -28.f, sLit);
        // The caster's own floor still darkens.
        expectWorldShade(rendered, -10.f, -28.f, sReached);
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_unblocked_walls_shadowed)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeDropFixture(scene);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        // A vertical wall spans above and below the feet.
        placeQuad(scene, *program, osg::Vec3f(30.f, -40.f, -30.f), osg::Vec3f(0.f, 0.f, 60.f),
            osg::Vec3f(0.f, 24.f, 0.f), Mask_Static);
        // A slab blocks only one part of the wall.
        placeQuad(scene, *program, osg::Vec3f(0.f, -40.f, 0.f), osg::Vec3f(30.f, 0.f, 0.f), osg::Vec3f(0.f, 16.f, 0.f),
            Mask_Static);
        fixture.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(-60., -28., -15.), osg::Vec3d(30., -28., -15.), osg::Vec3d(0., 0., 1.)));
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered = renderDropFrame(value, scene, fixture, atlas, sPeelMargin, true);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        // World (30,-20,-15): the filled lattice is not a slab.
        EXPECT_NEAR(shade(rendered, 0.4f, 0.5f), sReached, 0.05f);
        // World (30,-34,-15): the real slab blocks the ray.
        EXPECT_NEAR(shade(rendered, 0.575f, 0.5f), sLit, 0.05f);
        // World (30,-34,8): the ray passes above the slab.
        EXPECT_NEAR(shade(rendered, 0.575f, 0.2125f), sReached, 0.05f);
        dropSlotAtlas(value, atlas);
    }

    /// A facet turned from the light takes no slot shadow.
    TEST_F(MWRenderGpuSceneVk, lights_a_turned_facet)
    {
        Device& value = shared();
        struct SettingsGuard
        {
            bool mActor = Settings::shadows().mActorShadows;
            bool mLocal = Settings::shadows().mLocalActorShadows;
            bool mUpgrades = Settings::shadows().mUpgrades;
            ~SettingsGuard()
            {
                Settings::shadows().mActorShadows.set(mActor);
                Settings::shadows().mLocalActorShadows.set(mLocal);
                Settings::shadows().mUpgrades.set(mUpgrades);
            }
        } settings;
        Settings::shadows().mActorShadows.set(true);
        Settings::shadows().mLocalActorShadows.set(true);
        Settings::shadows().mUpgrades.set(true);
        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeDropFixture(scene);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        // A wall inside the caster's shadow, seen from either side.
        const osg::Vec3d centre(30., -20., 5.);
        const osg::Vec3d away(0.6, 0.8, 0.);
        placeQuad(scene, *program, osg::Vec3f(39.6f, -27.2f, -10.f), osg::Vec3f(-19.2f, 14.4f, 0.f),
            osg::Vec3f(0.f, 0.f, 30.f), Mask_Static);
        SlotAtlas atlas = makeSlotAtlas(value);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        unsigned int frame = 0;
        // The slot pass and the inline path decide alike.
        std::vector<bool> paths{ false };
        if (Clockwork::slotSurfaceWanted(value.mDevice->caps()))
            paths.push_back(true);
        for (const bool cached : paths)
            for (const bool turned : { false, true })
            {
                // The far side grazes away from the light.
                const osg::Vec3d eye = centre + away * (turned ? 80. : -80.);
                fixture.mView->setViewMatrix(osg::Matrixd::lookAt(eye, centre, osg::Vec3d(0., 0., 1.)));
                cullFrame(*fixture.mRoot, *fixture.mView, ++frame);
                scene.mScene->sealFrame(frame);
                const ShadowRender rendered
                    = renderSlotFrame(value, scene, fixture, atlas, { dropSlot(false) }, sPeelMargin, frame, cached);
                ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
                EXPECT_NEAR(shade(rendered, 0.5f, 0.5f), turned ? sLit : sReached, 0.05f)
                    << "cached " << cached << " turned " << turned;
            }
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_foot_surface_shadows)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        // Match the actor receiver's normal offset.
        defines["shadowNormalOffset"] = "1.0";
        CasterScene scene(value, defines);
        PeelFixture fixture = makeDropFixture(scene);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> actor = new osg::Group;
        // The foot casts onto the floor beneath it.
        actor->addChild(makeQuadNode(*program, osg::Vec3f(-44.f, 12.f, 8.f), osg::Vec3f(20.f, 0.f, 0.f),
            osg::Vec3f(0.f, 28.f, 0.f), nullptr, Mask_Actor));
        // The ankle shades only part of the foot.
        actor->addChild(makeQuadNode(*program, osg::Vec3f(-34.f, 21.f, 8.f), osg::Vec3f(0.f, 8.f, 0.f),
            osg::Vec3f(0.f, 0.f, 20.f), nullptr, Mask_Actor));
        scene.mScene->capture(*actor, GpuProducer::Actor, Mask_Actor);
        scene.mScene->getNode()->addChild(actor);
        fixture.mSlots[0]->setCullMask(fixture.mSlots[0]->getCullMask() | Mask_Actor);
        fixture.mView->setCullMask(fixture.mView->getCullMask() | Mask_Actor);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        scene.mScene->sealFrame(1);

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered = renderDropFrame(value, scene, fixture, atlas, 32.f);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        expectWorldShade(rendered, -28.f, 20.f, sLit);
        expectWorldShade(rendered, -28.f, 30.f, sReached);
        expectWorldShade(rendered, -22.f, 20.f, sReached);
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, lightens_an_actor_own_shadow)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["shadowNormalOffset"] = "1.0";
        CasterScene scene(value, defines);
        PeelFixture fixture = makeDropFixture(scene);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> actor = new osg::Group;
        // A foot, and the ankle above it.
        actor->addChild(makeQuadNode(*program, osg::Vec3f(-44.f, 12.f, 8.f), osg::Vec3f(20.f, 0.f, 0.f),
            osg::Vec3f(0.f, 28.f, 0.f), nullptr, Mask_Actor));
        actor->addChild(makeQuadNode(*program, osg::Vec3f(-34.f, 21.f, 8.f), osg::Vec3f(0.f, 8.f, 0.f),
            osg::Vec3f(0.f, 0.f, 20.f), nullptr, Mask_Actor));
        // Another actor, in the standing caster's shadow.
        actor->addChild(makeQuadNode(*program, osg::Vec3f(26.f, -38.f, -10.f), osg::Vec3f(12.f, 0.f, 0.f),
            osg::Vec3f(0.f, 14.f, 0.f), nullptr, Mask_Actor));
        scene.mScene->capture(*actor, GpuProducer::Actor, Mask_Actor);
        scene.mScene->getNode()->addChild(actor);
        fixture.mSlots[0]->setCullMask(fixture.mSlots[0]->getCullMask() | Mask_Actor);
        fixture.mView->setCullMask(fixture.mView->getCullMask() | Mask_Actor);
        for (unsigned int frame = 0; frame <= 2; ++frame)
        {
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }

        SlotAtlas atlas = makeSlotAtlas(value);
        // The caster's body spans the foot.
        SceneUtil::LocalShadowManager::SlotData body = dropSlot(false);
        body.mWeight.z() = 34.f;
        body.mWeight.w() = 30.f;
        const ShadowRender plain = renderSlotFrame(value, scene, fixture, atlas, { dropSlot(false) }, 32.f, 1);
        const ShadowRender own = renderSlotFrame(value, scene, fixture, atlas, { body }, 32.f, 2);
        ASSERT_EQ(plain.mPixels.size(), sDropWidth * sDropWidth * 4);
        ASSERT_EQ(own.mPixels.size(), sDropWidth * sDropWidth * 4);
        const auto at = [](const ShadowRender& frame, float x, float y) {
            return shade(
                frame, (x + sShadowExtent) / (2.f * sShadowExtent), (sShadowExtent - y) / (2.f * sShadowExtent));
        };
        // The ankle's shadow on its own foot lightens.
        const float plainFoot = at(plain, -28.f, 30.f);
        const float ownFoot = at(own, -28.f, 30.f);
        EXPECT_NEAR(plainFoot, sReached, 0.05f);
        EXPECT_GT(ownFoot, plainFoot + 0.1f);
        EXPECT_LT(ownFoot, at(own, -28.f, 20.f) - 0.1f) << ownFoot;
        expectWorldShade(own, -28.f, 20.f, sLit);
        // Shadows on the world and other actors stay.
        for (const osg::Vec2f& point :
            { osg::Vec2f(-22.f, 20.f), osg::Vec2f(-10.f, -28.f), osg::Vec2f(32.f, -30.f), osg::Vec2f(30.f, -26.f) })
        {
            EXPECT_EQ(at(own, point.x(), point.y()), at(plain, point.x(), point.y())) << point.x() << ',' << point.y();
            EXPECT_LT(at(own, point.x(), point.y()), sReached + 0.05f) << point.x() << ',' << point.y();
        }
        dropSlotAtlas(value, atlas);
    }

    /// A held light straight above the feet.
    constexpr float sHeldHeight = 60.f;
    constexpr float sHeldNear = 4.f;
    constexpr float sHeldFar = 120.f;
    constexpr double sHeldSlope = 0.7;

    osg::Matrixd heldEye()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0., 0., sHeldHeight), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
    }

    osg::Matrixd heldLight()
    {
        const double half = sHeldSlope * sHeldNear;
        return osg::Matrixd::frustum(-half, half, -half, half, sHeldNear, sHeldFar);
    }

    SceneUtil::LocalShadowManager::SlotData heldSlot()
    {
        SceneUtil::LocalShadowManager::SlotData data = dropSlot(false);
        data.mMatrix = slotSpace(heldEye(), heldLight());
        const float range = sHeldFar - sHeldNear;
        data.mProjection = osg::Vec4f(sHeldFar / range, sHeldNear * sHeldFar / range,
            static_cast<float>(heldLight()(0, 0)) * 0.5f, static_cast<float>(heldLight()(1, 1)) * 0.5f);
        data.mAnchor = osg::Vec4f(0.f, 0.f, 0.f, 1000.f);
        data.mLight = osg::Vec4f(0.f, 0.f, sHeldHeight, 4000.f);
        return data;
    }

    struct CarryFixture
    {
        PeelFixture mPasses;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> mActor;
        osg::ref_ptr<osg::Node> mArm;
        /// Skips the arm, as for its own light.
        osg::ref_ptr<osg::Camera> mHeld;
        /// Keeps it, as for any other light.
        osg::ref_ptr<osg::Camera> mWhole;
    };

    osg::ref_ptr<osg::Camera> makeCarryCamera(const CarryFixture& fixture, const osg::Node* limb)
    {
        osg::ref_ptr<osg::Camera> camera = makeSlotCamera(0, Mask_Scene | Mask_Actor);
        camera->setViewMatrix(heldEye());
        camera->setProjectionMatrix(heldLight());
        osg::ref_ptr<SceneUtil::SlotCaster> caster = new SceneUtil::SlotCaster;
        caster->mCaster = fixture.mActor.get();
        caster->mLimb = limb;
        camera->setUserData(caster);
        return camera;
    }

    /// A torso low, an arm under the light.
    CarryFixture makeCarryFixture(Scene& scene)
    {
        CarryFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        EXPECT_NE(program, nullptr);
        placeQuad(scene, *program, osg::Vec3f(-sShadowExtent, -sShadowExtent, 0.f),
            osg::Vec3f(2.f * sShadowExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sShadowExtent, 0.f), Mask_Static);

        osg::ref_ptr<osg::MatrixTransform> body = new osg::MatrixTransform;
        body->setName("body");
        body->addChild(makeQuadNode(*program, osg::Vec3f(-18.f, -6.f, 30.f), osg::Vec3f(12.f, 0.f, 0.f),
            osg::Vec3f(0.f, 12.f, 0.f), nullptr, ~0u));
        osg::ref_ptr<osg::MatrixTransform> arm = new osg::MatrixTransform(osg::Matrix::translate(0.f, 0.f, 50.f));
        arm->setName("arm");
        // A rigid part the actor batch draws.
        arm->addChild(makeQuadNode(
            *program, osg::Vec3f(2.f, -5.f, 0.f), osg::Vec3f(3.f, 0.f, 0.f), osg::Vec3f(0.f, 3.f, 0.f), nullptr, ~0u));
        // A part the batch leaves to its callback.
        osg::ref_ptr<osg::Switch> glove = new osg::Switch;
        glove->addChild(makeQuadNode(
            *program, osg::Vec3f(-5.f, 2.f, 0.f), osg::Vec3f(3.f, 0.f, 0.f), osg::Vec3f(0.f, 3.f, 0.f), nullptr, ~0u));
        arm->addChild(glove);
        // Bones of a batched rig and of a lone one.
        osg::ref_ptr<osg::MatrixTransform> hand
            = new osg::MatrixTransform(osg::Matrix::scale(3.f, 3.f, 3.f) * osg::Matrix::translate(2.f, 2.f, 0.f));
        hand->setName("bone");
        arm->addChild(hand);
        osg::ref_ptr<osg::MatrixTransform> wrist
            = new osg::MatrixTransform(osg::Matrix::scale(3.f, 3.f, 3.f) * osg::Matrix::translate(-5.f, -5.f, 0.f));
        wrist->setName("wrist");
        arm->addChild(wrist);
        // A rig sits under its shape's node.
        osg::ref_ptr<osg::Group> shape = new osg::Group;
        shape->addChild(makeRig(*program, false));
        // The registry draws a rig off the batch.
        osg::ref_ptr<SceneUtil::RigGeometry> strap = makeRig(*program, false);
        std::vector<SceneUtil::RigGeometry::BoneInfo> bones(1);
        bones[0].mName = "wrist";
        bones[0].mBoundSphere = osg::BoundingSpheref({ 0.5f, 0.5f, 0.f }, 1.f);
        strap->setBoneInfo(std::move(bones));
        osg::ref_ptr<osg::Switch> sleeve = new osg::Switch;
        sleeve->addChild(strap);
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(body);
        skeleton->addChild(arm);
        skeleton->addChild(shape);
        skeleton->addChild(sleeve);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(skeleton);
        result.mActor = new SceneUtil::PositionAttitudeTransform;
        result.mActor->setNodeMask(Mask_Actor);
        result.mActor->addChild(root);
        result.mArm = arm;
        scene.mScene->captureActor(*root, *result.mActor);
        shared->addChild(result.mActor);

        result.mHeld = makeCarryCamera(result, arm.get());
        result.mWhole = makeCarryCamera(result, nullptr);
        PeelFixture& passes = result.mPasses;
        passes.mSlots[0] = result.mHeld;
        passes.mSlots[1] = makeSlotCamera(1, Mask_Scene | Mask_Static);
        passes.mSlots[1]->setViewMatrix(heldEye());
        passes.mSlots[1]->setProjectionMatrix(heldLight());
        passes.mRoot = new osg::Group;
        passes.mRoot->addChild(shared);
        // Both slots cull in every frame.
        for (osg::Camera* camera : { result.mHeld.get(), result.mWhole.get(), passes.mSlots[1].get() })
        {
            camera->addChild(shared);
            passes.mRoot->addChild(camera);
        }
        passes.mView = makeCullView(*passes.mRoot);
        passes.mView->setViewport(0, 0, static_cast<int>(sDropWidth), static_cast<int>(sDropWidth));
        passes.mView->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 200.);
        passes.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 80.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        passes.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        passes.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_carrying_arm_out_of_its_light)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        CarryFixture fixture = makeCarryFixture(scene);
        for (unsigned int frame = 0; frame <= 2; ++frame)
        {
            cullFrame(*fixture.mPasses.mRoot, *fixture.mPasses.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender held = renderSlotFrame(value, scene, fixture.mPasses, atlas, { heldSlot() }, sPeelMargin, 1);
        fixture.mPasses.mSlots[0] = fixture.mWhole;
        const ShadowRender whole
            = renderSlotFrame(value, scene, fixture.mPasses, atlas, { heldSlot() }, sPeelMargin, 2);
        ASSERT_EQ(held.mPixels.size(), sDropWidth * sDropWidth * 4);
        ASSERT_EQ(whole.mPixels.size(), sDropWidth * sDropWidth * 4);

        // The torso's projection, and nothing past it.
        for (const ShadowRender* frame : { &held, &whole })
        {
            expectWorldShade(*frame, -24.f, 0.f, sReached);
            expectWorldShade(*frame, -16.f, 8.f, sReached);
            expectWorldShade(*frame, -6.f, 0.f, sLit);
            expectWorldShade(*frame, 0.f, -24.f, sLit);
            expectWorldShade(*frame, 0.f, 30.f, sLit);
        }
        // Rigid, batched rig, callback and lone rig parts.
        const std::array<osg::Vec2f, 4> arm{ osg::Vec2f(21.f, -21.f), osg::Vec2f(17.f, 17.f), osg::Vec2f(-21.f, 21.f),
            osg::Vec2f(-25.f, -25.f) };
        for (const osg::Vec2f& point : arm)
        {
            expectWorldShade(held, point.x(), point.y(), sLit);
            expectWorldShade(whole, point.x(), point.y(), sReached);
        }
        dropSlotAtlas(value, atlas);

        // A fading carrier keeps its dither.
        scene.mScene->setActorFade(*fixture.mActor, 0.25f);
        cullFrame(*fixture.mPasses.mRoot, *fixture.mPasses.mView, 3);
        const auto batched = [&](const osg::Camera& camera) {
            std::vector<GpuSceneVkFixture::Dynamic> result;
            for (const auto& instance : GpuSceneVkFixture::viewDynamics(*scene.mScene, 3, &camera))
                if (instance.mBatch != nullptr)
                    result.push_back(instance);
            return result;
        };
        const auto heldBatches = batched(*fixture.mHeld);
        const auto wholeBatches = batched(*fixture.mWhole);
        ASSERT_EQ(heldBatches.size(), wholeBatches.size());
        ASSERT_FALSE(heldBatches.empty());
        for (std::size_t i = 0; i < heldBatches.size(); ++i)
        {
            EXPECT_NE(heldBatches[i].mPose.mFirst, wholeBatches[i].mPose.mFirst);
            EXPECT_EQ(heldBatches[i].mFade, 0.25f);
            EXPECT_EQ(wholeBatches[i].mFade, 0.25f);
            EXPECT_TRUE(GpuSceneVkFixture::dithers(*scene.mScene, heldBatches[i].mBucket));
        }
    }

    /// Two plates halfway between light and floor.
    constexpr float sSoftHeight = 60.f;
    constexpr float sSoftPlate = 30.f;
    constexpr float sSoftNear = 20.f;
    /// Each slot's anchor, beside its plate.
    constexpr float sSoftAnchor = 28.f;

    osg::Matrixd softEye()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0., 0., sSoftHeight), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
    }

    osg::Matrixd softLight()
    {
        const double half = sHeldSlope * sSoftNear;
        return osg::Matrixd::frustum(-half, half, -half, half, sSoftNear, sHeldFar);
    }

    /// One caster plate: corner and size.
    struct SoftPlate
    {
        osg::Vec3f mCorner;
        osg::Vec2f mSize;
    };

    /// Plates over the floor, one camera pair.
    PeelFixture makeSoftFixture(Scene& scene, const std::vector<SoftPlate>& plates)
    {
        PeelFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false);
        EXPECT_NE(program, nullptr);
        placeQuad(scene, *program, osg::Vec3f(-sShadowExtent, -sShadowExtent, 0.f),
            osg::Vec3f(2.f * sShadowExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sShadowExtent, 0.f), Mask_Static);
        for (const SoftPlate& plate : plates)
            placeQuad(scene, *program, plate.mCorner, osg::Vec3f(plate.mSize.x(), 0.f, 0.f),
                osg::Vec3f(0.f, plate.mSize.y(), 0.f), Mask_Object);
        result.mSlots[0] = makeSlotCamera(0, Mask_Scene | Mask_Object);
        result.mSlots[1] = makeSlotCamera(1, Mask_Scene | Mask_Static);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        for (const osg::ref_ptr<osg::Camera>& camera : result.mSlots)
        {
            camera->setViewMatrix(softEye());
            camera->setProjectionMatrix(softLight());
            camera->addChild(shared);
            result.mRoot->addChild(camera);
        }
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(sDropWidth), static_cast<int>(sDropWidth));
        result.mView->setProjectionMatrixAsOrtho(
            -sShadowExtent, sShadowExtent, -sShadowExtent, sShadowExtent, 1., 200.);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 80.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// One light's slot, kept to one plate's side.
    SceneUtil::LocalShadowManager::SlotData softSlot(float side, float source, float light)
    {
        SceneUtil::LocalShadowManager::SlotData data = dropSlot(false);
        data.mMatrix = slotSpace(softEye(), softLight());
        const float range = sHeldFar - sSoftNear;
        data.mProjection = osg::Vec4f(sHeldFar / range, sSoftNear * sHeldFar / range,
            static_cast<float>(softLight()(0, 0)) * 0.5f, static_cast<float>(softLight()(1, 1)) * 0.5f);
        data.mAnchor = osg::Vec4f(side * sSoftAnchor, 0.f, 0.f, 34.f);
        data.mLight = osg::Vec4f(0.f, 0.f, sSoftHeight, 4000.f);
        data.mAttenuation.w() = source;
        data.mColor.w() = light;
        return data;
    }

    /// World units from a tenth to nine tenths lit.
    float penumbraWidth(const ShadowRender& frame, float umbra, float lit)
    {
        const float low = sReached + 0.1f * (sLit - sReached);
        const float high = sReached + 0.9f * (sLit - sReached);
        float first = umbra;
        float last = umbra;
        const float step = umbra < lit ? 0.125f : -0.125f;
        const int steps = static_cast<int>((lit - umbra) / step);
        for (int index = 0; index < steps; ++index)
        {
            const float x = umbra + static_cast<float>(index) * step;
            const float value = shade(frame, (x + sShadowExtent) / (2.f * sShadowExtent), 0.5f + 0.5f / sDropWidth);
            if (value < low)
                first = x;
            if (value < high)
                last = x;
        }
        return std::abs(last - first);
    }

    TEST_F(MWRenderGpuSceneVk, softens_each_slot_by_its_own_source)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeSoftFixture(scene,
            { { osg::Vec3f(-18.f, -8.f, sSoftPlate), osg::Vec2f(8.f, 16.f) },
                { osg::Vec3f(10.f, -8.f, sSoftPlate), osg::Vec2f(8.f, 16.f) } });
        for (unsigned int frame = 0; frame <= 2; ++frame)
        {
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }

        SlotAtlas atlas = makeSlotAtlas(value);
        // A carried light left, a fixed one right.
        const ShadowRender first = renderSlotFrame(
            value, scene, fixture, atlas, { softSlot(-1.f, 0.5f, 0.f), softSlot(1.f, 4.f, 1.f) }, sPeelMargin, 1);
        const ShadowRender swapped = renderSlotFrame(
            value, scene, fixture, atlas, { softSlot(-1.f, 4.f, 0.f), softSlot(1.f, 0.5f, 1.f) }, sPeelMargin, 2);
        ASSERT_EQ(first.mPixels.size(), sDropWidth * sDropWidth * 4);
        ASSERT_EQ(swapped.mPixels.size(), sDropWidth * sDropWidth * 4);
        for (const ShadowRender* frame : { &first, &swapped })
        {
            expectWorldShade(*frame, -sSoftAnchor, 0.f, sReached);
            expectWorldShade(*frame, sSoftAnchor, 0.f, sReached);
            expectWorldShade(*frame, 0.f, 0.f, sLit);
        }
        // Inner edges at twenty units, each slot its own.
        const float leftHard = penumbraWidth(first, -sSoftAnchor, -8.f);
        const float rightSoft = penumbraWidth(first, sSoftAnchor, 8.f);
        const float leftSoft = penumbraWidth(swapped, -sSoftAnchor, -8.f);
        const float rightHard = penumbraWidth(swapped, sSoftAnchor, 8.f);
        EXPECT_LT(leftHard, 2.f);
        EXPECT_LT(rightHard, 2.f);
        EXPECT_GT(rightSoft, 3.f * leftHard);
        EXPECT_GT(leftSoft, 3.f * rightHard);
        EXPECT_NEAR(leftSoft, rightSoft, 1.f);
        EXPECT_NEAR(leftHard, rightHard, 0.5f);
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_cached_soft_slots)
    {
        Device& value = shared();
        struct SettingsGuard
        {
            bool mActor = Settings::shadows().mActorShadows;
            bool mLocal = Settings::shadows().mLocalActorShadows;
            bool mUpgrades = Settings::shadows().mUpgrades;
            ~SettingsGuard()
            {
                Settings::shadows().mActorShadows.set(mActor);
                Settings::shadows().mLocalActorShadows.set(mLocal);
                Settings::shadows().mUpgrades.set(mUpgrades);
            }
        } settings;
        Settings::shadows().mActorShadows.set(true);
        Settings::shadows().mLocalActorShadows.set(true);
        Settings::shadows().mUpgrades.set(true);
        if (!Clockwork::slotSurfaceWanted(value.mDevice->caps()))
            GTEST_SKIP() << "No slot surface support";
        CasterScene scene(value, shadowDefines(1));
        PeelFixture fixture = makeSoftFixture(scene, { { osg::Vec3f(-4.f, -8.f, sSoftPlate), osg::Vec2f(8.f, 16.f) } });
        SlotAtlas atlas = makeSlotAtlas(value);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        unsigned int frame = 0;
        const auto render = [&](float source, bool cached) {
            cullFrame(*fixture.mRoot, *fixture.mView, ++frame);
            scene.mScene->sealFrame(frame);
            return renderSlotFrame(
                value, scene, fixture, atlas, { softSlot(0.f, source, 0.f) }, sPeelMargin, frame, cached);
        };
        const ShadowRender hard = render(0.f, false);
        // Search radii span the eight, sixteen and thirty-two tap paths.
        for (const float radius : { 0.35f, 0.65f, 1.25f })
        {
            SCOPED_TRACE(radius);
            const ShadowRender expected = render(radius, false);
            const ShadowRender cached = render(radius, true);
            ASSERT_EQ(cached.mPixels.size(), expected.mPixels.size());
            ASSERT_EQ(cached.mPixels.size(), hard.mPixels.size());
            int changed = 0;
            for (std::size_t i = 0; i < cached.mPixels.size(); ++i)
            {
                const int actual = std::to_integer<int>(cached.mPixels[i]);
                ASSERT_LE(std::abs(actual - std::to_integer<int>(expected.mPixels[i])), 1) << i;
                changed += std::abs(actual - std::to_integer<int>(hard.mPixels[i])) > 2;
            }
            EXPECT_GT(changed, 0);
        }
        dropSlotAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_blocker_seams_dark)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        // Near and far plates meet in the light's view.
        PeelFixture fixture = makeSoftFixture(scene,
            { { osg::Vec3f(-18.f, -3.f, 30.f), osg::Vec2f(18.f, 6.f) },
                { osg::Vec3f(-4.f, -3.f, 20.f), osg::Vec2f(24.f, 6.f) } });
        for (unsigned int frame = 0; frame <= 2; ++frame)
        {
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }

        SlotAtlas atlas = makeSlotAtlas(value);
        const ShadowRender rendered
            = renderSlotFrame(value, scene, fixture, atlas, { softSlot(0.f, 4.f, 0.f) }, sPeelMargin, 1);
        ASSERT_EQ(rendered.mPixels.size(), sDropWidth * sDropWidth * 4);
        // Each plate's band filter must count the other.
        for (int step = -32; step <= 32; ++step)
            expectWorldShade(rendered, static_cast<float>(step) * 0.25f, 0.f, sReached);
        expectWorldShade(rendered, 0.f, 20.f, sLit);
        dropSlotAtlas(value, atlas);
    }

    /// One cube face, as the settings default.
    constexpr std::uint32_t sWorldFaceWidth = 256;
    constexpr std::uint32_t sWorldWidth = 256;
    /// Half the floor the frame shows.
    constexpr float sWorldExtent = 48.f;
    constexpr float sWorldRadius = 160.f;
    constexpr float sPillarHeight = 20.f;
    constexpr float sPillarHalf = 4.f;
    /// Every face of the cube is queued.
    constexpr std::uint32_t sWorldAll = (1u << SceneUtil::WorldShadowManager::sFaces) - 1u;

    osg::Vec3f worldLight()
    {
        return osg::Vec3f(-30.f, 0.f, 30.f);
    }

    osg::Matrixd worldEye()
    {
        return osg::Matrixd::lookAt(osg::Vec3d(0., 0., 100.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
    }

    struct WorldAtlas
    {
        Vulkan::ImageHandle mImage;
        std::array<VkImageView, SceneUtil::WorldShadowManager::sFaces> mLayers{};
        VkImageView mArray = VK_NULL_HANDLE;
        std::uint32_t mSize = sWorldFaceWidth;
    };

    WorldAtlas makeWorldAtlas(Device& value, std::uint32_t size = sWorldFaceWidth)
    {
        WorldAtlas result;
        result.mSize = size;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        options.mLayers = SceneUtil::WorldShadowManager::sFaces;
        result.mImage = Vulkan::createTarget(*value.mDevice, options, "world shadow test atlas");
        for (std::uint32_t layer = 0; layer < result.mLayers.size(); ++layer)
        {
            VkImageViewCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            info.image = result.mImage.mImage;
            info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            info.format = options.mFormat;
            info.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1 };
            Vulkan::check(
                value.mDevice->commands().createView(&info, nullptr, &result.mLayers[layer]), "vkCreateImageView");
        }
        VkImageViewCreateInfo array{};
        array.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        array.image = result.mImage.mImage;
        array.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        array.format = options.mFormat;
        array.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, SceneUtil::WorldShadowManager::sFaces };
        Vulkan::check(value.mDevice->commands().createView(&array, nullptr, &result.mArray), "vkCreateImageView");
        return result;
    }

    void dropWorldAtlas(Device& value, WorldAtlas& atlas)
    {
        for (VkImageView& layer : atlas.mLayers)
            if (layer != VK_NULL_HANDLE)
                value.mDevice->commands().destroyView(layer, nullptr);
        if (atlas.mArray != VK_NULL_HANDLE)
            value.mDevice->commands().destroyView(atlas.mArray, nullptr);
        Vulkan::destroyTarget(*value.mDevice, atlas.mImage);
    }

    /// One light's record from the manager.
    SceneUtil::WorldShadowManager::Record worldRecord(const std::vector<osg::BoundingSphere>& casters)
    {
        osg::ref_ptr<SceneUtil::LightManager> lights = new SceneUtil::LightManager(SceneUtil::LightSettings{}, nullptr);
        lights->update(0);
        SceneUtil::WorldShadowManager shadows(*lights, Mask_Static);
        shadows.configure({ .mEnabled = true, .mLights = 1, .mMapSize = static_cast<int>(sWorldFaceWidth) });
        shadows.prepare(true, worldLight());
        shadows.setCasterProbe([&casters](const osg::BoundingSphere&, std::vector<osg::BoundingSphere>& out) {
            out.insert(out.end(), casters.begin(), casters.end());
        });
        shadows.setCasterScene(new osg::Group);
        const osg::ref_ptr<osg::StateSet> casting = new osg::StateSet;
        const osg::ref_ptr<osg::StateSet> bin = new osg::StateSet;
        osg::ref_ptr<SceneUtil::LightSource> source = new SceneUtil::LightSource;
        source->setLight(SceneUtil::Light{});
        source->setRadius(sWorldRadius);
        for (unsigned int frame = 0; frame < 2; ++frame)
            source->getLight(frame)->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        // Frames enough for the faces and fade.
        for (unsigned int frame = 1; frame <= 12; ++frame)
        {
            lights->update(frame);
            lights->addLight(source, osg::Matrixf::translate(worldLight()), frame);
            shadows.update(frame, frame * 0.1);
            // A face stands once a cull draws it.
            const osg::ref_ptr<osgUtil::CullVisitor> cull = new osgUtil::CullVisitor;
            cull->setTraversalNumber(frame);
            cull->setStateGraph(new osgUtil::StateGraph);
            cull->setRenderStage(new osgUtil::RenderStage);
            shadows.cullFaces(*cull, *casting, *bin);
        }
        return shadows.getRecords()[0];
    }

    float worldFaceNear(const SceneUtil::WorldShadowManager::Record& record)
    {
        return record.mDepthBias / record.mDepthScale;
    }

    float worldFaceFar(const SceneUtil::WorldShadowManager::Record& record)
    {
        return record.mDepthScale * worldFaceNear(record) / (record.mDepthScale - 1.f);
    }

    osg::ref_ptr<osg::Camera> makeWorldCamera(const SceneUtil::WorldShadowManager::Record& record, unsigned int face)
    {
        const float near = worldFaceNear(record);
        const float half = near * SceneUtil::worldFaceTangent(static_cast<int>(sWorldFaceWidth));
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setName("WorldShadowCamera");
        camera->setUserValue("clockworkWorldFace", static_cast<int>(face));
        camera->setUserValue("clockworkWorldLayer", static_cast<int>(record.mLayer + face));
        camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        camera->setRenderOrder(osg::Camera::PRE_RENDER, static_cast<int>(face));
        camera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        camera->setImplicitBufferAttachmentMask(0, 0);
        camera->setClearMask(0);
        camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        camera->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING);
        camera->setNodeMask(Mask_RenderToTexture);
        camera->setCullMask(Mask_Static);
        camera->setViewMatrix(SceneUtil::worldFaceView(record.mOrigin, face));
        camera->setProjectionMatrix(osg::Matrixf::frustum(-half, half, -half, half, near, worldFaceFar(record)));
        camera->setViewport(0, 0, static_cast<int>(sWorldFaceWidth), static_cast<int>(sWorldFaceWidth));
        return camera;
    }

    struct WorldFixture
    {
        osg::ref_ptr<osg::Group> mRoot;
        std::array<osg::ref_ptr<osg::Camera>, SceneUtil::WorldShadowManager::sFaces> mFaces;
        osg::ref_ptr<osgUtil::SceneView> mView;
        SceneUtil::WorldShadowManager::Record mRecord;
    };

    /// The cube's faces and the overhead view.
    WorldFixture addWorldCameras(Scene& scene, const std::vector<osg::BoundingSphere>& casters)
    {
        WorldFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        result.mRecord = worldRecord(casters);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        for (unsigned int face = 0; face < result.mFaces.size(); ++face)
        {
            result.mFaces[face] = makeWorldCamera(result.mRecord, face);
            result.mFaces[face]->addChild(shared);
            result.mRoot->addChild(result.mFaces[face]);
        }
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(sWorldWidth), static_cast<int>(sWorldWidth));
        result.mView->setProjectionMatrixAsOrtho(-sWorldExtent, sWorldExtent, -sWorldExtent, sWorldExtent, 1., 200.);
        result.mView->setViewMatrix(worldEye());
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// A floor, a slab, one cube.
    WorldFixture makeWorldFixture(Scene& scene, const std::vector<osg::BoundingSphere>& casters, bool pillar,
        osg::Program* receiver = nullptr, const osg::StateSet* material = nullptr, unsigned int cells = 1)
    {
        // Four vertices need the light per fragment.
        osg::ref_ptr<osg::Program> program
            = receiver != nullptr ? osg::ref_ptr<osg::Program>(receiver) : makeReceiverProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        placeQuad(scene, *program, osg::Vec3f(-sWorldExtent, -sWorldExtent, 0.f),
            osg::Vec3f(2.f * sWorldExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sWorldExtent, 0.f), Mask_Static, material,
            cells);
        if (pillar)
            placeQuad(scene, *program, osg::Vec3f(0.f, -sPillarHalf, 0.f), osg::Vec3f(0.f, 2.f * sPillarHalf, 0.f),
                osg::Vec3f(0.f, 0.f, sPillarHeight), Mask_Static);
        return addWorldCameras(scene, casters);
    }

    /// The head a receiver reads.
    std::vector<std::uint32_t> worldMasks(const SceneUtil::WorldShadowManager::Record& record, bool mapped)
    {
        constexpr std::size_t cones
            = 1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords;
        constexpr std::size_t head
            = cones + std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords;
        std::vector<std::uint32_t> masks(head, 0);
        std::memcpy(masks.data() + cones, &record, sizeof(record));
        masks.push_back(mapped ? 1u << Vulkan::Bindings::sShadowSlots : 0u);
        return masks;
    }

    /// One cluster, one light or none.
    GpuSceneVkFixture::Cluster worldCluster(
        const std::vector<std::uint32_t>& masks, unsigned int frame, bool lit, const osg::Vec3f& at = worldLight())
    {
        GpuSceneVkFixture::Cluster cluster;
        cluster.mProjection = osg::Matrixd::perspective(90.0, 1.0, 1.0, 1000.0);
        cluster.mViewInverse = osg::Matrixd::inverse(worldEye());
        cluster.mScreenRes = osg::Vec2f(static_cast<float>(sWorldWidth), static_cast<float>(sWorldWidth));
        cluster.mFar = 1000.f;
        cluster.mGrid = osg::Vec3i(1, 1, 1);
        cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
        cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
        cluster.mMaskFrame = frame;
        cluster.mMasks = masks;
        if (!lit)
            return cluster;
        const osg::Vec3f eye = at * worldEye();
        SceneUtil::PointLight light{};
        light.mPosition = osg::Vec4f(eye.x(), eye.y(), eye.z(), 1.f);
        light.mDiffuse = osg::Vec4f(1.f, 1.f, 1.f, 1.f);
        light.mAmbient = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        light.mSpecular = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        light.mConstant = 1.f;
        light.mLinear = 0.f;
        light.mQuadratic = 0.f;
        light.mRadius = sWorldRadius;
        cluster.mLights.push_back(light);
        return cluster;
    }

    Clockwork::DrawPass makeWorldPass(std::uint32_t width, std::uint32_t height)
    {
        Clockwork::DrawPass pass = makeShadowPass(width, height);
        // The point light alone lights this floor.
        pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mFar = 1000.f;
        return pass;
    }

    /// Draws the queued faces, clears the rest.
    void drawWorldFaces(Device& value, Scene& scene, WorldFixture& fixture, const WorldAtlas& atlas,
        VkCommandBuffer commands, std::uint32_t queued, bool load = false)
    {
        for (std::uint32_t face = 0; face < atlas.mLayers.size(); ++face)
        {
            const bool draws = (queued & (1u << face)) != 0;
            // A load draws over the depth the last frame left.
            imageBarrier(commands, atlas.mImage.mImage,
                load ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, face);
            const std::uint32_t size = atlas.mSize;
            Clockwork::DrawPass draw = makeWorldPass(size, size);
            draw.mDepthFormat = atlas.mImage.mFormat;
            draw.mCamera = fixture.mFaces[face].get();
            draw.mWorldFace = face;
            draw.mProjection = fixture.mFaces[face]->getProjectionMatrix();
            // A cube face clips at its light.
            draw.mCasting.mClamp = false;
            draw.mCasting.mFrontFaceCulling = false;
            draw.mCasting.mOffsetFactor = Settings::shadows().mPolygonOffsetFactor;
            draw.mCasting.mOffsetUnits = Settings::shadows().mPolygonOffsetUnits;
            // The cube's casters leave colour cells for the bounce.
            const std::uint32_t cells = Clockwork::sAlbedoFaces + face * Clockwork::sAlbedoFaceCells;
            if (draws && scene.mScene->clearAlbedo(cells, Clockwork::sAlbedoFaceCells))
            {
                draw.mAlbedoStride = size / Clockwork::sAlbedoFaceSide;
                draw.mAlbedoFirst = cells;
                draw.mAlbedoRow = Clockwork::sAlbedoFaceSide;
            }

            VkRenderingAttachmentInfo attachment{};
            attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            attachment.imageView = atlas.mLayers[face];
            attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachment.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            // An unqueued face holds the nearest depth.
            attachment.clearValue.depthStencil.depth = draws ? 1.f : 0.f;

            VkRenderingInfo rendering{};
            rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            rendering.renderArea = { { 0, 0 }, { size, size } };
            rendering.layerCount = 1;
            rendering.pDepthAttachment = &attachment;

            value.mDevice->commands().beginRendering(commands, &rendering);
            const VkViewport viewport{ 0, static_cast<float>(size), static_cast<float>(size), -static_cast<float>(size),
                0, 1 };
            const VkRect2D scissor{ { 0, 0 }, { size, size } };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdSetScissor(commands, 0, 1, &scissor);
            if (draws)
                scene.mScene->draw(draw);
            value.mDevice->commands().endRendering(commands);
        }
        for (std::uint32_t face = 0; face < atlas.mLayers.size(); ++face)
            imageBarrier(commands, atlas.mImage.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT, face);
    }

    /// Where a bounce frame builds the screen occlusion.
    enum class Occlusion
    {
        None,
        Alone,
        Merged,
    };

    struct WorldLeg
    {
        std::vector<std::uint32_t> mMasks;
        std::uint32_t mQueued = sWorldAll;
        int mMapped = 1;
        bool mLit = true;
        osg::Vec4f mColour{ 1.f, 1.f, 1.f, 1.f };
        /// A dimmer light beside it, without a map.
        bool mSecond = false;
        /// Faces draw here; every coarse face shadows.
        const WorldAtlas* mFine = nullptr;
        /// Faces draw over the atlas's depth.
        bool mLoad = false;
        /// A prepass, then the bounce it lights.
        bool mBounce = false;
        bool mActorBounce = true;
        VkSampleCountFlagBits mReceiverSamples = VK_SAMPLE_COUNT_1_BIT;
        /// No sun ambient for the bounce to take over.
        bool mDark = false;
        /// A prepass, then the screen pass's world shadow shares.
        bool mSoft = false;
        /// Bounce and soft passes record as a game frame.
        bool mGame = false;
        /// With the bounce, the screen occlusion.
        Occlusion mOcclusion = Occlusion::None;
    };

    /// The cube's light dimmed, and a light without a record.
    void addUnmappedLight(GpuSceneVkFixture::Cluster& cluster)
    {
        if (cluster.mLights.empty())
            return;
        cluster.mLights[0].mDiffuse = osg::Vec4f(0.5f, 0.5f, 0.5f, 1.f);
        SceneUtil::PointLight other = cluster.mLights[0];
        const osg::Vec3f eye = osg::Vec3f(30.f, 30.f, 30.f) * worldEye();
        other.mPosition = osg::Vec4f(eye.x(), eye.y(), eye.z(), 1.f);
        other.mDiffuse = osg::Vec4f(0.25f, 0.25f, 0.25f, 1.f);
        cluster.mLights.push_back(other);
        cluster.mMasks.push_back(0u);
    }

    /// The cube, then the floor reading it.
    ShadowRender renderWorldFrame(Device& value, Scene& scene, WorldFixture& fixture, const WorldAtlas& atlas,
        const WorldLeg& leg, unsigned int frame, const GpuSceneVkFixture::Cluster* supplied = nullptr,
        const Clockwork::LocalShadowState* local = nullptr, std::vector<std::byte>* bouncePixels = nullptr)
    {
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        const DepthTargets targets = makeTargets(value, sWorldWidth, sWorldWidth, VK_FORMAT_D32_SFLOAT);
        Vulkan::TargetOptions receiverOptions;
        receiverOptions.mWidth = sWorldWidth;
        receiverOptions.mHeight = sWorldWidth;
        receiverOptions.mFormat = VK_FORMAT_D32_SFLOAT;
        receiverOptions.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        receiverOptions.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        receiverOptions.mSamples = leg.mReceiverSamples;
        const auto receiverDepth = leg.mBounce
            ? Vulkan::createTarget(*value.mDevice, receiverOptions, "actor receiver depth")
            : Vulkan::ImageHandle{};
        receiverOptions.mFormat = targets.mColour.mFormat;
        receiverOptions.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        receiverOptions.mAspect = VK_IMAGE_ASPECT_COLOR_BIT;
        const auto receiverColour = leg.mBounce && leg.mReceiverSamples != VK_SAMPLE_COUNT_1_BIT
                && value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12
            ? Vulkan::createTarget(*value.mDevice, receiverOptions, "actor receiver colour")
            : Vulkan::ImageHandle{};
        scene.mScene->setPrepassCamera(fixture.mView->getCamera());
        GpuSceneVkFixture::Cluster cluster
            = supplied != nullptr ? *supplied : worldCluster(leg.mMasks, frame, leg.mLit);
        if (!cluster.mLights.empty())
            cluster.mLights[0].mDiffuse = leg.mColour;
        if (leg.mSecond)
            addUnmappedLight(cluster);
        EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, fixture.mView->getCamera(), cluster));
        if (leg.mBounce || leg.mSoft)
            scene.mScene->resizeDepthPyramid(targets.mDepth);

        if (bouncePixels != nullptr)
        {
            auto& vk = GpuSceneVkFixture::device(*scene.mScene);
            Vulkan::TargetOptions options;
            options.mWidth = vk.mBounce.mWidth;
            options.mHeight = vk.mBounce.mHeight;
            options.mFormat = vk.mBounce.mFormat;
            options.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            Vulkan::resetTarget(*value.mDevice, vk.mBounce);
            vk.mBounce = Vulkan::createTarget(*value.mDevice, options, "bounce readback");
            vk.mBounceFresh = true;
            vk.writeLevelSet();
            vk.mSetStale = true;
        }
        value.mRing->begin(slot);
        scene.mScene->setLocalShadows(local != nullptr ? *local : Clockwork::LocalShadowState{});
        constexpr std::uint32_t faces = SceneUtil::WorldShadowManager::sFaces;
        scene.mScene->setWorldShadows({ atlas.mArray, true, leg.mFine != nullptr ? leg.mFine->mArray : VK_NULL_HANDLE,
            faces, leg.mFine != nullptr ? faces : 0u });
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        drawWorldFaces(value, scene, fixture, atlas, commands, leg.mFine != nullptr ? 0u : leg.mQueued, leg.mLoad);
        if (leg.mFine != nullptr)
            drawWorldFaces(value, scene, fixture, *leg.mFine, commands, leg.mQueued);
        // The room maps read the faces just drawn.
        const SceneUtil::WorldShadowManager::Record& record = fixture.mRecord;
        const Clockwork::WorldRoomJob cube{ record.mLayer & ~SceneUtil::WorldShadowManager::sFineLayer, record.mOpen,
            record.mDepthScale, record.mDepthBias, leg.mFine != nullptr };
        scene.mScene->buildWorldRooms({ &cube, 1 }, { &cube, 1 }, SceneUtil::worldFaceTangent(sWorldFaceWidth));

        Clockwork::DrawPass main = makeWorldPass(sWorldWidth, sWorldWidth);
        if (leg.mDark)
            main.mScene.mSunAmbient = { 0.f, 0.f, 0.f, 1.f };
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = fixture.mView->getCamera();
        main.mWorldCount = leg.mMapped;
        if (local != nullptr)
        {
            main.mLocalCount = local->mCount;
            main.mLocalFloor = local->mFloorMargin;
            main.mLocalReach = local->mReach;
            main.mLocalBlockers = local->mBlockers;
        }
        if (leg.mBounce || leg.mSoft)
        {
            Clockwork::DrawPass prepass = main;
            prepass.mPhase = Clockwork::DrawPhase::Prepass;
            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,
                { sWorldWidth, sWorldWidth }, prepass, true);
        }
        {
            const Clockwork::CompileScope compiles(
                leg.mGame ? Clockwork::Compiles::Reported : Clockwork::Compiles::Allowed);
            if (leg.mBounce)
            {
                // A sun behind and above the eye.
                const osg::Vec4f sun(0.f, 0.6f, 0.8f, 1.f);
                const osg::Matrixd& projection = fixture.mView->getProjectionMatrix();
                const bool merged = leg.mOcclusion == Occlusion::Merged;
                EXPECT_TRUE(scene.mScene->buildBounce(
                    targets.mDepth, projection, merged ? std::optional(sun) : std::optional<osg::Vec4f>()));
                if (leg.mActorBounce)
                    scene.mScene->buildActorBounce(
                        main, receiverDepth, receiverColour.mImage != VK_NULL_HANDLE ? &receiverColour : nullptr);
                if (leg.mOcclusion == Occlusion::Alone)
                {
                    EXPECT_TRUE(scene.mScene->buildAmbient(targets.mDepth, projection, sun));
                }
            }
            if (leg.mSoft)
            {
                EXPECT_TRUE(scene.mScene->buildWorldSoft(targets.mDepth, fixture.mView->getProjectionMatrix()));
            }
        }
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sWorldWidth, sWorldWidth }, clear, main, false,
            leg.mBounce || leg.mSoft);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = sWorldWidth;
        result.mHeight = sWorldWidth;
        result.mPixels
            = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0, sWorldWidth * sWorldWidth * 4);
        if (bouncePixels != nullptr)
        {
            const auto& bounce = GpuSceneVkFixture::device(*scene.mScene).mBounce;
            *bouncePixels = readLevel(
                value, (slot + 2) % Vulkan::sFramesInFlight, bounce, 0, bounce.mWidth * bounce.mHeight * 16);
        }
        Vulkan::destroyTarget(*value.mDevice, receiverDepth);
        Vulkan::destroyTarget(*value.mDevice, receiverColour);
        dropTargets(value, targets);
        return result;
    }

    /// Overhead: x and y map to pixels.
    float floorShade(const ShadowRender& frame, float x, float y)
    {
        const float u = (x + sWorldExtent) / (2.f * sWorldExtent);
        const float v = (sWorldExtent - y) / (2.f * sWorldExtent);
        return shade(frame, u, v);
    }

    /// Casters all round the light.
    std::vector<osg::BoundingSphere> worldCasters()
    {
        return { osg::BoundingSphere(worldLight(), 4.f * sWorldExtent) };
    }

    /// Unlit, lit and mapped, from one fixture.
    struct WorldFrames
    {
        ShadowRender mUnlit;
        ShadowRender mLit;
        ShadowRender mMapped;
    };

    /// Frame zero warms the scene.
    void cullWorldFrames(Scene& scene, WorldFixture& fixture, unsigned int frames)
    {
        for (unsigned int frame = 0; frame <= frames; ++frame)
        {
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }
    }

    WorldFrames renderWorldLegs(Device& value, Scene& scene, WorldFixture& fixture, const WorldAtlas& atlas,
        const SceneUtil::WorldShadowManager::Record& record, std::uint32_t queued, bool bounce = false,
        bool dark = false)
    {
        cullWorldFrames(scene, fixture, 3);
        WorldFrames result;
        WorldLeg leg;
        leg.mBounce = bounce;
        leg.mDark = dark;
        leg.mMasks = worldMasks(record, false);
        leg.mQueued = queued;
        leg.mMapped = 0;
        leg.mLit = false;
        result.mUnlit = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        leg.mLit = true;
        result.mLit = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        leg.mMasks = worldMasks(record, true);
        leg.mMapped = 1;
        result.mMapped = renderWorldFrame(value, scene, fixture, atlas, leg, 3);
        return result;
    }

    /// The light's whole contribution, and no more.
    void expectFloorDark(const WorldFrames& frames, float x, float y)
    {
        EXPECT_NEAR(floorShade(frames.mMapped, x, y), floorShade(frames.mUnlit, x, y), 0.02f) << x << ',' << y;
        EXPECT_GT(floorShade(frames.mLit, x, y), floorShade(frames.mUnlit, x, y) + 0.15f) << x << ',' << y;
    }

    /// The map takes nothing where lit.
    void expectFloorLit(const WorldFrames& frames, float x, float y)
    {
        EXPECT_NEAR(floorShade(frames.mMapped, x, y), floorShade(frames.mLit, x, y), 0.01f) << x << ',' << y;
        EXPECT_GT(floorShade(frames.mLit, x, y), floorShade(frames.mUnlit, x, y) + 0.15f) << x << ',' << y;
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_world_from_a_local_light)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        ASSERT_EQ(fixture.mRecord.mOpen, 0u);
        ASSERT_FLOAT_EQ(fixture.mRecord.mWeight, 1.f);

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // Behind the slab the light is gone.
        expectFloorDark(frames, 10.f, 0.f);
        expectFloorDark(frames, 30.f, 0.f);
        // Its foot keeps no lit gap.
        expectFloorDark(frames, 1.f, 0.f);
        expectFloorDark(frames, 2.f, 0.f);
        // Beside it and before it, lit.
        expectFloorLit(frames, 10.f, 20.f);
        expectFloorLit(frames, 30.f, 30.f);
        expectFloorLit(frames, -20.f, 0.f);
        // Grazing incidence leaves no acne.
        expectFloorLit(frames, 40.f, 30.f);
        expectFloorLit(frames, 44.f, -40.f);
        dropWorldAtlas(value, atlas);
    }

    /// A material of one colour, without vertex colours.
    osg::ref_ptr<osg::StateSet> colourState(const osg::Vec4f& colour)
    {
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setAmbient(colour);
        material->setDiffuse(colour);
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        return state;
    }

    /// A floor, one cube, a wall across x zero.
    WorldFixture makeWallFixture(Scene& scene, const osg::StateSet* wall = nullptr)
    {
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        placeQuad(scene, *program, osg::Vec3f(-sWorldExtent, -sWorldExtent, 0.f),
            osg::Vec3f(2.f * sWorldExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sWorldExtent, 0.f), Mask_Static);
        placeQuad(scene, *program, osg::Vec3f(0.f, -sWorldExtent, 0.f), osg::Vec3f(0.f, 2.f * sWorldExtent, 0.f),
            osg::Vec3f(0.f, 0.f, 3.f * sPillarHeight), Mask_Static, wall);
        return addWorldCameras(scene, worldCasters());
    }

    /// What bounce adds to one leg at a floor point.
    float bounceAt(const ShadowRender& on, const ShadowRender& off, float x, float y)
    {
        return floorShade(on, x, y) - floorShade(off, x, y);
    }

    TEST_F(MWRenderGpuSceneVk, returns_bounce_to_the_light_room_alone)
    {
        Device& value = shared();

        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        for (const bool wall : { false, true })
        {
            CasterScene plain(value, shadowDefines(1));
            CasterScene bounced(value, bounce);
            WorldFixture plainFixture = wall ? makeWallFixture(plain) : makeWorldFixture(plain, worldCasters(), true);
            WorldFixture bouncedFixture
                = wall ? makeWallFixture(bounced) : makeWorldFixture(bounced, worldCasters(), true);
            const WorldFrames off
                = renderWorldLegs(value, plain, plainFixture, atlas, plainFixture.mRecord, sWorldAll, true);
            const WorldFrames on
                = renderWorldLegs(value, bounced, bouncedFixture, atlas, bouncedFixture.mRecord, sWorldAll, true);
            ASSERT_EQ(on.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            // Without the light nothing returns.
            EXPECT_NEAR(bounceAt(on.mUnlit, off.mUnlit, 10.f, 0.f), 0.f, 1.f / 255.f) << wall;
            if (!wall)
            {
                expectFloorDark(off, 10.f, 0.f);
                // Without a cube the room share lifts the floor.
                EXPECT_GT(bounceAt(on.mLit, off.mLit, 10.f, 0.f), 0.1f);
                EXPECT_GT(bounceAt(on.mLit, off.mLit, 30.f, 0.f), 0.05f);
                // The cube's floor and slab face away from it.
                if (value.mDevice->caps().mDiscrete)
                    EXPECT_NEAR(bounceAt(on.mMapped, off.mMapped, 10.f, 0.f), 0.f, 2.f / 255.f);
                else
                    EXPECT_GT(bounceAt(on.mMapped, off.mMapped, 10.f, 0.f), 0.1f);
                continue;
            }
            // Before the wall the room returns light.
            EXPECT_GT(bounceAt(on.mMapped, off.mMapped, -10.f, 20.f), 0.05f);
            // Past the screen blur's reach, about 36 units here.
            for (const auto& [x, y] : { std::pair(38.f, 0.f), std::pair(42.f, 20.f), std::pair(40.f, -30.f) })
            {
                // Unmapped, the bounce passes the wall; the map stops it.
                EXPECT_GT(bounceAt(on.mLit, off.mLit, x, y), 0.05f) << x << ',' << y;
                EXPECT_NEAR(bounceAt(on.mMapped, off.mMapped, x, y), 0.f, 2.f / 255.f) << x << ',' << y;
            }
        }
        dropWorldAtlas(value, atlas);
    }

    /// Red and green the bounce adds at a floor point.
    osg::Vec2f bounceColour(const ShadowRender& on, const ShadowRender& off, float x, float y)
    {
        const std::size_t column = std::min<std::size_t>(
            on.mWidth - 1, static_cast<std::size_t>((x + sWorldExtent) / (2.f * sWorldExtent) * on.mWidth));
        const std::size_t row = std::min<std::size_t>(
            on.mHeight - 1, static_cast<std::size_t>((sWorldExtent - y) / (2.f * sWorldExtent) * on.mHeight));
        const std::size_t texel = (row * on.mWidth + column) * 4;
        const auto channel = [&](std::size_t part) {
            return static_cast<float>(
                       std::to_integer<int>(on.mPixels[texel + part]) - std::to_integer<int>(off.mPixels[texel + part]))
                / 255.f;
        };
        return { channel(0), channel(1) };
    }

    TEST_F(MWRenderGpuSceneVk, tints_the_cube_bounce_with_the_wall)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        std::array<osg::Vec2f, 2> returned;
        for (const bool red : { false, true })
        {
            CasterScene plain(value, shadowDefines(1));
            CasterScene bounced(value, bounce, false, false, true);
            const osg::ref_ptr<osg::StateSet> wall
                = colourState(red ? osg::Vec4f(0.8f, 0.05f, 0.05f, 1.f) : osg::Vec4f(0.3f, 0.3f, 0.3f, 1.f));
            WorldFixture plainFixture = makeWallFixture(plain, wall.get());
            WorldFixture bouncedFixture = makeWallFixture(bounced, wall.get());
            const WorldFrames off
                = renderWorldLegs(value, plain, plainFixture, atlas, plainFixture.mRecord, sWorldAll, true);
            const WorldFrames on
                = renderWorldLegs(value, bounced, bouncedFixture, atlas, bouncedFixture.mRecord, sWorldAll, true);
            ASSERT_EQ(on.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            // Beside the wall, where the floor has headroom.
            returned[red] = bounceColour(on.mMapped, off.mMapped, -2.f, 20.f);
        }
        // A grey wall returns the white light unchanged.
        EXPECT_GT(returned[0].x(), 0.05f);
        EXPECT_NEAR(returned[0].x(), returned[0].y(), 0.15f * returned[0].x());
        // A red wall reddens what it returns.
        EXPECT_GT(returned[1].x(), 2.f * returned[1].y() + 0.02f);
        dropWorldAtlas(value, atlas);
    }

    /// Half the sunlit floor, and the wall's height.
    constexpr float sCourtExtent = 768.f;
    constexpr float sCourtWall = 256.f;

    /// A floor, a wall across x zero, the sun overhead.
    struct SunCourt
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osg::Camera> mCascade;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    /// The eye looks at the wall's face from x.
    SunCourt makeSunCourt(Scene& scene, float away, const osg::StateSet* floor = nullptr)
    {
        SunCourt result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        placeQuad(scene, *program, osg::Vec3f(-sCourtExtent, -sCourtExtent, 0.f),
            osg::Vec3f(2.f * sCourtExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sCourtExtent, 0.f), Mask_Static, floor);
        osg::ref_ptr<osg::Group> wall = makeQuadNode(*program, osg::Vec3f(0.f, -sCourtExtent, 0.f),
            osg::Vec3f(0.f, 2.f * sCourtExtent, 0.f), osg::Vec3f(0.f, 0.f, sCourtWall), nullptr, Mask_Static);
        // The wall faces the open floor, away from the sun.
        osg::Geometry& face = *wall->getChild(0)->asGeometry();
        auto& normals = static_cast<osg::Vec3Array&>(*face.getNormalArray());
        std::fill(normals.begin(), normals.end(), osg::Vec3f(1.f, 0.f, 0.f));
        scene.mScene->capture(*wall, GpuProducer::Animation, Mask_Static);
        shared->addChild(wall);
        result.mCascade = makeShadowCamera(0, static_cast<int>(sCascadeWidth));
        result.mCascade->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 400.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mCascade->setProjectionMatrixAsOrtho(-sCourtExtent, sCourtExtent, -sCourtExtent, sCourtExtent, 1., 600.);
        result.mCascade->setCullingMode(result.mCascade->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        result.mCascade->addChild(shared);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mRoot->addChild(result.mCascade);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, static_cast<int>(sWorldWidth), static_cast<int>(sWorldWidth));
        const double half = 0.5 * sCourtWall;
        result.mView->setProjectionMatrixAsOrtho(-half, half, -half, half, 1., away + 1000.);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(away, 0., half), osg::Vec3d(0., 0., half), osg::Vec3d(0., 0., 1.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// @param map Without it only cascades see the sun.
    /// @param colour Draws the GI sun map, which leaves colour.
    ShadowRender renderSunCourt(Device& value, Scene& scene, SunCourt& court, bool bounce, unsigned int frame,
        bool map = true, bool colour = false, float ambient = 0.f)
    {
        cullFrame(*court.mRoot, *court.mView, frame, frame * 0.1);
        const std::optional<ShadowViews> views = captureShadowViews(*court.mView, *court.mCascade);
        EXPECT_TRUE(views.has_value());
        scene.mScene->sealFrame(frame);
        if (!views.has_value())
            return {};
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        const DepthTargets targets = makeTargets(value, sWorldWidth, sWorldWidth, VK_FORMAT_D32_SFLOAT);
        const Vulkan::ImageHandle cascade
            = makeCascadeTarget(value, colour ? Clockwork::sAlbedoSunSide : sCascadeWidth);
        scene.mScene->setPrepassCamera(views->mMain.mCamera);
        GpuSceneVkFixture::Cluster cluster
            = worldCluster(worldMasks(SceneUtil::WorldShadowManager::Record{}, false), frame, false);
        cluster.mViewInverse = osg::Matrixd::inverse(court.mView->getViewMatrix());
        EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, views->mMain.mCamera.get(), cluster));
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        // One overhead map: cascades and GI sun map alike.
        Clockwork::SunCascadeState sun;
        sun.mDepth.fill(cascade.mView);
        sun.mBounce = bounce;
        if (map)
        {
            sun.mGiSun = cascade.mView;
            sun.mGiSpace = Clockwork::shadowSpace(views->mMain, views->mCascade).mShadowSpace;
            sun.mGiToSun = osg::Vec3f(0.f, 0.f, 1.f);
        }
        scene.mScene->setSunCascades(sun);

        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::DrawPass cast = makeShadowPass(cascade.mWidth, cascade.mHeight);
        cast.mDepthFormat = cascade.mFormat;
        cast.mCamera = views->mCascade.mCamera.get();
        cast.mShadowMap = 0;
        cast.mProjection = views->mCascade.mProjection;
        if (colour && scene.mScene->clearAlbedo(0, Clockwork::sAlbedoSunHalf))
        {
            cast.mShadowMap.reset();
            cast.mGiSun = true;
            cast.mAlbedoStride = 1;
            cast.mAlbedoRow = Clockwork::sAlbedoSunSide;
        }
        Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), cascade, cast, false, 1.f);

        Clockwork::DrawPass main = makeShadowPass(sWorldWidth, sWorldWidth);
        main.mScene.mSunAmbient = { ambient, ambient, ambient, 1.f };
        main.mScene.mFar = 4000.f;
        main.mScene.mFogStart = 8000.f;
        main.mScene.mFogEnd = 16000.f;
        main.mScene.mWeather.mSunSoft = scene.mSunSoft;
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = views->mMain.mCamera.get();
        for (Clockwork::ShadowCascade& shadow : main.mShadows)
        {
            shadow = Clockwork::shadowSpace(views->mMain, views->mCascade);
            shadow.mImage = cascade.mView;
        }
        main.mShadowDistance = 1.e6f;
        main.mShadowFade = 1.e6f;
        Clockwork::DrawPass prepass = main;
        prepass.mPhase = Clockwork::DrawPhase::Prepass;
        Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,
            { sWorldWidth, sWorldWidth }, prepass, true);
        EXPECT_TRUE(scene.mScene->buildBounce(targets.mDepth, court.mView->getProjectionMatrix()));
        VkClearColorValue clear{};
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sWorldWidth, sWorldWidth }, clear, main, false, true);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = sWorldWidth;
        result.mHeight = sWorldWidth;
        result.mPixels
            = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, targets.mColour, 0, sWorldWidth * sWorldWidth * 4);
        dropTargets(value, targets);
        Vulkan::destroyTarget(*value.mDevice, cascade);
        return result;
    }

    /// The wall's face, low and high, in view.
    float courtWall(const ShadowRender& frame)
    {
        return 0.5f * (shade(frame, 0.5f, 0.75f) + shade(frame, 0.5f, 0.25f));
    }

    Shader::ShaderManager::DefineMap sunBounceDefines()
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(3);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        return defines;
    }

    TEST_F(MWRenderGpuSceneVk, returns_sunlight_from_a_floor_to_a_wall)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        CasterScene scene(value, sunBounceDefines());
        SunCourt court = makeSunCourt(scene, 400.f);
        cullFrame(*court.mRoot, *court.mView, 0);
        const auto& gpu = GpuSceneVkFixture::device(*scene.mScene);
        // An interior: no sun rays, so the wall stays dark.
        const ShadowRender inside = renderSunCourt(value, scene, court, false, 1);
        EXPECT_EQ(gpu.mSunRayFrames, 0u);
        // Cascades follow the camera; sun rays never read them.
        const ShadowRender cascades = renderSunCourt(value, scene, court, true, 2, false);
        EXPECT_EQ(gpu.mSunRayFrames, 0u);
        EXPECT_NEAR(courtWall(cascades), 0.f, 2.f / 255.f);
        const ShadowRender outside = renderSunCourt(value, scene, court, true, 3);
        EXPECT_EQ(gpu.mSunRayFrames, 1u);
        ASSERT_EQ(outside.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        EXPECT_NEAR(courtWall(inside), 0.f, 2.f / 255.f);
        // The sunlit floor lights the wall's shaded face.
        EXPECT_GT(courtWall(outside), 0.05f);
    }

    /// The wall's red and green, low and high, in view.
    osg::Vec2f courtWallColour(const ShadowRender& frame)
    {
        osg::Vec2f result;
        for (const float y : { 0.25f, 0.75f })
        {
            const std::size_t column = frame.mWidth / 2;
            const std::size_t row
                = std::min<std::size_t>(frame.mHeight - 1, static_cast<std::size_t>(y * frame.mHeight));
            const std::size_t texel = (row * frame.mWidth + column) * 4;
            result.x() += 0.5f * std::to_integer<int>(frame.mPixels[texel]) / 255.f;
            result.y() += 0.5f * std::to_integer<int>(frame.mPixels[texel + 1]) / 255.f;
        }
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, adds_particle_light)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        for (const float ambient : { 0.f, 0.3f })
        {
            CasterScene scene(value, sunBounceDefines());
            SunCourt court = makeSunCourt(scene, 400.f);
            osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
            particles->setQuota(1);
            particles->setCullingActive(false);
            particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
            particles->setUseVertexArray(false);
            particles->setUseShaders(false);
            osgParticle::Particle& particle = particles->getDefaultParticleTemplate();
            particle.setLifeTime(0.25);
            particle.setSizeRange(osgParticle::rangef(48.f, 48.f));
            particle.setAlphaRange(osgParticle::rangef(1.f, 1.f));
            particle.setColorRange(
                osgParticle::rangev4(osg::Vec4f(1.f, 0.05f, 0.01f, 1.f), osg::Vec4f(1.f, 0.05f, 0.01f, 1.f)));
            particles->createParticle(nullptr)->setPosition(osg::Vec3f(64.f, 0.f, 128.f));

            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            osg::StateSet* state = particles->getOrCreateStateSet();
            state->setAttributeAndModes(program);
            osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
            material->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
            material->setVertexColorMode(SceneUtil::VertexColorModes::Diffuse);
            material->setStateSet(state);
            state->setAttributeAndModes(material);
            state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE));
            state->setMode(GL_BLEND, osg::StateAttribute::ON);
            state->setRenderBinDetails(0, "DepthSortedBin");
            osg::ref_ptr<NifOsg::Emitter> emitter = new NifOsg::Emitter;
            emitter->setParticleSystem(particles);
            emitter->setCounter(new osgParticle::ConstantRateCounter);
            emitter->setShooter(new NifOsg::ParticleShooter);
            emitter->setPlacer(new osgParticle::BoxPlacer);
            emitter->setEnabled(false);
            osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
            updater->addParticleSystem(particles);
            osg::ref_ptr<osg::Group> effect = new osg::Group;
            effect->addChild(emitter);
            effect->addChild(updater);
            effect->addChild(particles);
            scene.mScene->capture(*effect, GpuProducer::Animation);
            scene.mScene->getNode()->addChild(effect);
            cullFrame(*court.mRoot, *court.mView, 1, 0.0);
            scene.mScene->discardFrame(1);

            const ShadowRender lit = renderSunCourt(value, scene, court, false, 2, true, false, ambient);
            const auto& gpu = GpuSceneVkFixture::device(*scene.mScene);
            ASSERT_FALSE(gpu.mEmitters.empty());
            renderSunCourt(value, scene, court, false, 3, true, false, ambient);
            const ShadowRender expired = renderSunCourt(value, scene, court, false, 4, true, false, ambient);
            const osg::Vec2f light = courtWallColour(lit);
            const osg::Vec2f dark = courtWallColour(expired);
            EXPECT_GT(light.x() - dark.x(), 0.01f) << ambient;
            EXPECT_GT(light.x() - dark.x(), 2.f * (light.y() - dark.y())) << ambient;
            EXPECT_NEAR(dark.x(), dark.y(), 2.f / 255.f) << ambient;
        }
    }

    TEST_F(MWRenderGpuSceneVk, tints_the_sun_bounce_with_the_floor)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        std::array<osg::Vec2f, 2> walls;
        for (const bool red : { false, true })
        {
            CasterScene scene(value, sunBounceDefines(), false, false, true);
            const osg::ref_ptr<osg::StateSet> floor
                = colourState(red ? osg::Vec4f(0.8f, 0.05f, 0.05f, 1.f) : osg::Vec4f(0.3f, 0.3f, 0.3f, 1.f));
            SunCourt court = makeSunCourt(scene, 400.f, floor.get());
            // Only the GI sun map's casters leave colour.
            court.mCascade->setUserValue("clockworkShadowMap", -1);
            court.mCascade->setUserValue(SceneUtil::sGiSunTag, true);
            cullFrame(*court.mRoot, *court.mView, 0);
            const ShadowRender outside = renderSunCourt(value, scene, court, true, 1, true, true);
            ASSERT_EQ(outside.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            walls[red] = courtWallColour(outside);
        }
        // A grey floor returns the sun's own colour.
        EXPECT_GT(walls[0].x(), 0.05f);
        EXPECT_NEAR(walls[0].x(), walls[0].y(), 0.15f * walls[0].x());
        // A red floor reddens the wall's bounce.
        EXPECT_GT(walls[1].x(), 2.f * walls[1].y() + 0.02f);
    }

    /// GI sun map depth and colour cell at one texel.
    struct SunCell
    {
        float mDepth = 0.f;
        std::uint32_t mCell = 0;
    };

    /// Draws the GI sun map alone, water at this height.
    SunCell castSunCell(Device& value, Scene& scene, SunCourt& court, float water, unsigned int frame)
    {
        cullFrame(*court.mRoot, *court.mView, frame);
        const std::optional<ShadowViews> views = captureShadowViews(*court.mView, *court.mCascade);
        EXPECT_TRUE(views.has_value());
        scene.mScene->sealFrame(frame);
        if (!views.has_value())
            return {};
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        const Vulkan::ImageHandle map = makeCascadeTarget(value, Clockwork::sAlbedoSunSide);
        constexpr VkDeviceSize bytes = VkDeviceSize{ Clockwork::sAlbedoSunHalf } * sizeof(std::uint32_t);
        Vulkan::BufferHandle read;
        Vulkan::requireBuffer(*value.mDevice,
            { .mBytes = bytes, .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .mHost = Vulkan::HostAccess::Random },
            "albedo test readback", read);
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::DrawPass cast = makeShadowPass(map.mWidth, map.mHeight);
        cast.mDepthFormat = map.mFormat;
        cast.mCamera = views->mCascade.mCamera.get();
        cast.mProjection = views->mCascade.mProjection;
        cast.mGiSun = true;
        cast.mAlbedoStride = 1;
        cast.mAlbedoRow = Clockwork::sAlbedoSunSide;
        cast.mScene.mWaterEnabled = true;
        cast.mScene.mWaterHeight = water;
        EXPECT_TRUE(scene.mScene->clearAlbedo(0, Clockwork::sAlbedoSunHalf));
        Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), map, cast, false, 1.f);
        value.mDevice->commands().barrier(commands,
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT));
        value.mDevice->commands().copyBuffer(commands, GpuSceneVkFixture::device(*scene.mScene).mGiAlbedo.mBuffer,
            read.mBuffer, Vulkan::bufferCopy(0, 0, bytes));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // A floor texel beside the wall.
        constexpr std::size_t texel = 128 * std::size_t{ Clockwork::sAlbedoSunSide } + 128;
        SunCell result;
        Vulkan::check(
            vmaInvalidateAllocation(value.mDevice->allocator(), read.mMemory, 0, bytes), "vmaInvalidateAllocation");
        std::memcpy(&result.mCell, static_cast<const std::uint32_t*>(read.mMapped) + texel, sizeof(result.mCell));
        Vulkan::destroyBuffer(value.mDevice->allocator(), read);
        const std::vector<std::byte> depth = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight, map, 0,
            map.mWidth * map.mHeight * 4, VK_IMAGE_ASPECT_DEPTH_BIT);
        std::memcpy(&result.mDepth, depth.data() + texel * sizeof(float), sizeof(result.mDepth));
        Vulkan::destroyTarget(*value.mDevice, map);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, tints_sun_cells_under_water)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the colour cells";

        constexpr float above = 64.f;
        std::array<SunCell, 2> cells;
        for (const bool wet : { false, true })
        {
            CasterScene scene(value, sunBounceDefines(), false, false, true);
            ASSERT_TRUE(scene.mScene->albedoReady());
            const osg::ref_ptr<osg::StateSet> bed = colourState(osg::Vec4f(0.8f, 0.05f, 0.05f, 1.f));
            SunCourt court = makeSunCourt(scene, 400.f, bed.get());
            court.mCascade->setUserValue("clockworkShadowMap", -1);
            court.mCascade->setUserValue(SceneUtil::sGiSunTag, true);
            cullFrame(*court.mRoot, *court.mView, 0);
            cells[wet] = castSunCell(value, scene, court, wet ? above : -above, 1);
        }
        const auto red = [](const SunCell& cell) { return static_cast<float>((cell.mCell >> 11) & 31u) / 31.f; };
        const auto green = [](const SunCell& cell) { return static_cast<float>((cell.mCell >> 5) & 63u) / 63.f; };
        const auto blue = [](const SunCell& cell) { return static_cast<float>(cell.mCell & 31u) / 31.f; };
        const auto key = [](const SunCell& cell) { return static_cast<float>(cell.mCell >> 16) / 65534.f; };
        // Water below the bed leaves its red and depth.
        ASSERT_GT(cells[0].mDepth, 0.f);
        ASSERT_LT(cells[0].mDepth, 1.f);
        EXPECT_GT(red(cells[0]), 4.f * green(cells[0]));
        EXPECT_NEAR(key(cells[0]), cells[0].mDepth, 2.f / 65534.f);
        // Water above it leaves the water's hue at its surface.
        EXPECT_GT(green(cells[1]), red(cells[1]));
        EXPECT_GT(blue(cells[1]), red(cells[1]));
        EXPECT_NEAR(key(cells[1]), cells[0].mDepth - above / 599.f, 4.f / 65534.f);
        // The map's depth stays the bed's: water casts no shadow.
        EXPECT_EQ(cells[1].mDepth, cells[0].mDepth);
    }

    /// A glowing strip on the court's floor, before the wall.
    osg::ref_ptr<osg::Node> placeGlowStrip(Scene& scene, unsigned int modes)
    {
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        osg::ref_ptr<osg::Group> strip = makeQuadNode(*program, osg::Vec3f(8.f, -sCourtExtent, 1.f),
            osg::Vec3f(sCourtWall, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sCourtExtent, 0.f), nullptr, Mask_Static);
        osg::StateSet* state = strip->getChild(0)->getStateSet();
        auto* material = static_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
        material->setEmission(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        const std::unique_ptr<const GpuTemplate> parts = scene.mScene->extract(*strip, ~0u, false);
        if (parts == nullptr)
            return nullptr;
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*parts, osg::Matrixd(), 1.f, { 0.f, 1.e6f }, false, instances);
        for (GpuSceneVkFixture::SceneInstance& instance : instances)
            instance.mModes = modes;
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(std::move(instances),
            osg::BoundingSphere(osg::Vec3f(), 2.f * sCourtExtent), true, GpuProducer::Animation, Mask_Static);
        if (chunk != nullptr)
            scene.mScene->addResident(*chunk);
        return chunk;
    }

    TEST_F(MWRenderGpuSceneVk, returns_glow_from_a_floor_to_a_wall)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        // Always, then a night child by day and by night.
        constexpr std::array<std::pair<unsigned int, unsigned int>, 3> cases{ { { 0u, 0u }, { 2u, 0u }, { 2u, 1u } } };
        std::array<float, cases.size()> walls{};
        for (std::size_t index = 0; index < cases.size(); ++index)
        {
            CasterScene scene(value, sunBounceDefines());
            SunCourt court = makeSunCourt(scene, 400.f);
            scene.mScene->setNightDayMode(cases[index].second);
            // The switch's crossfade completes in steps.
            for (int step = 0; step < 10; ++step)
                scene.mScene->advanceFades(0.05f);
            const osg::ref_ptr<osg::Node> strip = placeGlowStrip(scene, cases[index].first);
            ASSERT_NE(strip, nullptr);
            cullFrame(*court.mRoot, *court.mView, 0);
            // No sun rays: the glow alone lights the wall.
            const ShadowRender frame = renderSunCourt(value, scene, court, false, 1);
            ASSERT_EQ(frame.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            walls[index] = courtWall(frame);
        }
        // The glowing floor lights the wall's face.
        EXPECT_GT(walls[0], 0.05f);
        // A hidden night child adds nothing.
        EXPECT_NEAR(walls[1], 0.f, 2.f / 255.f);
        EXPECT_NEAR(walls[2], walls[0], 0.1f * walls[0]);
    }

    TEST_F(MWRenderGpuSceneVk, fades_the_sun_bounce_smoothly_with_distance)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "Only discrete GPUs keep the voxels";

        // The eye backs through the near edge, then the far.
        const std::vector<float> aways{ 400.f, 700.f, 900.f, 1000.f, 1100.f, 1200.f, 1300.f, 1400.f, 1600.f, 2400.f,
            3200.f, 3600.f, 4000.f, 4400.f, 4800.f, 5200.f, 5600.f };
        std::vector<float> walls;
        for (const float away : aways)
        {
            CasterScene scene(value, sunBounceDefines());
            SunCourt court = makeSunCourt(scene, away);
            cullFrame(*court.mRoot, *court.mView, 0);
            walls.push_back(courtWall(renderSunCourt(value, scene, court, true, 1)));
        }
        const std::string series = ::testing::PrintToString(walls);
        const float full = walls.front();
        ASSERT_GT(full, 0.05f) << series;
        EXPECT_NEAR(walls[1], full, 0.2f * full) << series;
        for (std::size_t step = 1; step < walls.size(); ++step)
        {
            // Each step drops under half; none jumps up.
            EXPECT_LT(walls[step - 1] - walls[step], 0.45f * full) << aways[step] << ' ' << series;
            EXPECT_LT(walls[step] - walls[step - 1], 0.2f * full) << aways[step] << ' ' << series;
        }
        // The far level carries on past the near reach.
        for (std::size_t step = 8; step < 11; ++step)
            EXPECT_GT(walls[step], 0.1f * full) << aways[step] << ' ' << series;
        EXPECT_LT(walls.back(), 0.05f * full) << series;
    }

    TEST_F(MWRenderGpuSceneVk, enables_bounce_without_resizing)
    {
        Device& value = shared();

        struct LightingSettings
        {
            float indirect = Settings::shaders().mIndirectLight;
            bool upgrades = Settings::shaders().mLightingUpgrades;
            ~LightingSettings()
            {
                Settings::shaders().mIndirectLight.set(indirect);
                Settings::shaders().mLightingUpgrades.set(upgrades);
            }
        } restore;
        Settings::shaders().mLightingUpgrades.set(true);
        Settings::shaders().mIndirectLight.set(0.f);
        auto defines = shadowDefines(1);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWallFixture(scene);
        WorldAtlas atlas = makeWorldAtlas(value);
        const DepthTargets targets = makeTargets(value, sWorldWidth, sWorldWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->resizeDepthPyramid(targets.mDepth);
        cullWorldFrames(scene, fixture, 1);
        WorldLeg leg;
        leg.mMasks = worldMasks(fixture.mRecord, true);
        leg.mQueued = sWorldAll;
        leg.mMapped = 1;
        renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        const auto& gpu = GpuSceneVkFixture::device(*scene.mScene);
        const VkImage depth = gpu.mPyramid.mImage;
        EXPECT_NE(depth, VK_NULL_HANDLE);
        EXPECT_EQ(gpu.mBounce.mImage, VK_NULL_HANDLE);

        Settings::shaders().mIndirectLight.set(0.5f);
        scene.mScene->prepareCompute(VK_SAMPLE_COUNT_1_BIT);
        ASSERT_NE(gpu.mBounce.mImage, VK_NULL_HANDLE);
        cullWorldFrames(scene, fixture, 3);
        leg.mBounce = true;
        const ShadowRender on = renderWorldFrame(value, scene, fixture, atlas, leg, 3);
        EXPECT_EQ(gpu.mPyramid.mImage, depth);
        CasterScene cold(value, defines);
        WorldFixture expectedFixture = makeWallFixture(cold);
        const WorldFrames expected
            = renderWorldLegs(value, cold, expectedFixture, atlas, expectedFixture.mRecord, sWorldAll, true);
        EXPECT_GT(floorShade(on, -10.f, 20.f), 0.05f);
        for (const auto& [x, y] : { std::pair(-10.f, 20.f), std::pair(40.f, -30.f) })
            EXPECT_NEAR(floorShade(on, x, y), floorShade(expected.mMapped, x, y), 2.f / 255.f);
        const VkImage bounce = gpu.mBounce.mImage;
        scene.mScene->prepareCompute(VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(gpu.mBounce.mImage, bounce);
        dropTargets(value, targets);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, game_frames_keep_passes)
    {
        Device& value = shared();

        const float saved = Settings::shaders().mIndirectLight;
        Settings::shaders().mIndirectLight.set(0.5f);
        auto defines = shadowDefines(1);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWallFixture(scene);
        WorldAtlas atlas = makeWorldAtlas(value);
        cullWorldFrames(scene, fixture, 1);
        WorldLeg leg;
        leg.mMasks = worldMasks(fixture.mRecord, true);
        leg.mBounce = true;
        leg.mSoft = true;
        renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        // A flip changed the defines while both passes were off.
        defines = scene.mShaders.getGlobalDefines();
        defines["indirectLightValue"] = "0.25";
        scene.mShaders.setGlobalDefines(defines);
        cullWorldFrames(scene, fixture, 2);
        const auto misses = Clockwork::CompileScope::misses();
        leg.mGame = true;
        renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        Settings::shaders().mIndirectLight.set(saved);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, gathers_occlusion_inside_the_bounce)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        defines["ambientOcclusion"] = "1";
        defines["sunContact"] = "1";
        WorldAtlas atlas = makeWorldAtlas(value);
        // Alone after the bounce, then in it; scenes keep apart memory.
        std::array<std::unique_ptr<CasterScene>, 2> scenes;
        std::vector<WorldFixture> fixtures;
        std::array<ShadowRender, 2> frames;
        std::array<std::vector<std::byte>, 2> occlusion;
        for (std::size_t index = 0; index < scenes.size(); ++index)
        {
            scenes[index] = std::make_unique<CasterScene>(value, defines);
            Scene& scene = *scenes[index];
            scene.mScene->setAmbientOcclusion(true, 1.f);
            // A raised plate: its edge occludes the floor.
            placeQuad(scene, *makeReceiverProgram(scene, false, true), osg::Vec3f(-30.f, -30.f, 10.f),
                osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 20.f, 0.f), Mask_Static);
            WorldFixture& fixture = fixtures.emplace_back(makeWallFixture(scene));
            cullWorldFrames(scene, fixture, 1);
            WorldLeg leg;
            leg.mMasks = worldMasks(fixture.mRecord, true);
            leg.mBounce = true;
            leg.mOcclusion = index == 0 ? Occlusion::Alone : Occlusion::Merged;
            frames[index] = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
            const auto& gpu = GpuSceneVkFixture::device(*scene.mScene);
            EXPECT_TRUE(gpu.mAmbientReady) << index;
            ASSERT_NE(gpu.mAmbientBlur.mImage, VK_NULL_HANDLE);
            occlusion[index] = readLevel(value, 2 % Vulkan::sFramesInFlight, gpu.mAmbientBlur, 0,
                gpu.mAmbientBlur.mWidth * gpu.mAmbientBlur.mHeight * 4);
        }
        ASSERT_EQ(occlusion[0].size(), occlusion[1].size());
        const auto widest = [](const std::vector<std::byte>& a, const std::vector<std::byte>& b) {
            int most = 0;
            for (std::size_t i = 0; i < a.size(); ++i)
                most = std::max(most, std::abs(std::to_integer<int>(a[i]) - std::to_integer<int>(b[i])));
            return most;
        };
        EXPECT_LE(widest(occlusion[0], occlusion[1]), 1);
        // The floor round the plate is occluded.
        int darkest = 255;
        for (std::size_t i = 0; i < occlusion[1].size(); i += 4)
            darkest = std::min(darkest, std::to_integer<int>(occlusion[1][i]));
        EXPECT_LT(darkest, 200);
        EXPECT_LE(widest(frames[0].mPixels, frames[1].mPixels), 1);
        dropWorldAtlas(value, atlas);
    }

    /// The lamp contact share in the occlusion blur's alpha.
    float lampShareAt(const std::vector<std::byte>& read, std::uint32_t width, float u, float v)
    {
        const auto column = static_cast<std::size_t>(u * static_cast<float>(width));
        const auto row = static_cast<std::size_t>(v * static_cast<float>(width));
        return static_cast<float>(std::to_integer<unsigned>(read[(row * width + column) * 4 + 3])) / 255.f;
    }

    TEST_F(MWRenderGpuSceneVk, contact_shades_the_floor_from_a_lamp)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        defines["ambientOcclusion"] = "1";
        defines["sunContact"] = "1";
        WorldAtlas atlas = makeWorldAtlas(value);
        // Eye height, then the view's half width below.
        constexpr double eyeHeight = 100.0;
        const float half = static_cast<float>(eyeHeight * std::tan(osg::DegreesToRadians(30.0)));
        const auto across = [half](float x) { return 0.5f + x / (2.f * half); };
        const auto down = [half](float y) { return 0.5f - y / (2.f * half); };
        // Rays alone, in the bounce, none, rope, both turned over.
        const std::array<Occlusion, 6> places{ Occlusion::Alone, Occlusion::Merged, Occlusion::Merged,
            Occlusion::Merged, Occlusion::Alone, Occlusion::Merged };
        // Turned round the lamp, the floor becomes a ceiling.
        const osg::Matrixd overturn = osg::Matrixd::translate(-worldLight())
            * osg::Matrixd::rotate(osg::PI, osg::Vec3d(0., 1., 0.)) * osg::Matrixd::translate(worldLight());
        // Scenes keep apart memory.
        std::array<std::unique_ptr<CasterScene>, 6> scenes;
        std::vector<WorldFixture> fixtures;
        std::array<ShadowRender, 6> frames;
        std::array<std::vector<std::byte>, 6> shares;
        for (std::size_t index = 0; index < scenes.size(); ++index)
        {
            auto own = defines;
            own["pointContact"] = index != 2 ? "1" : "0";
            scenes[index] = std::make_unique<CasterScene>(value, own);
            Scene& scene = *scenes[index];
            scene.mScene->setAmbientOcclusion(true, 1.f);
            const osg::Matrixd turn = index > 3 ? overturn : osg::Matrixd();
            const osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            const auto place = [&](const osg::Vec3f& corner, const osg::Vec3f& side, const osg::Vec3f& along) {
                placeQuad(scene, *program, corner * turn, osg::Matrixd::transform3x3(side, turn),
                    osg::Matrixd::transform3x3(along, turn), Mask_Static);
            };
            // A table top, or a rope, between lamp and floor.
            const float wide = index == 3 ? 1.f : 20.f;
            place(osg::Vec3f(index == 3 ? 4.5f : -10.f, -10.f, 10.f), osg::Vec3f(wide, 0.f, 0.f),
                osg::Vec3f(0.f, 20.f, 0.f));
            place(osg::Vec3f(-sWorldExtent, -sWorldExtent, 0.f), osg::Vec3f(2.f * sWorldExtent, 0.f, 0.f),
                osg::Vec3f(0.f, 2.f * sWorldExtent, 0.f));
            WorldFixture& fixture = fixtures.emplace_back(addWorldCameras(scene, worldCasters()));
            // Turning the eye too keeps every pixel in place.
            fixture.mView->setViewMatrix(turn * worldEye());
            // The rays march in perspective.
            fixture.mView->setProjectionMatrixAsPerspective(60.0, 1.0, 1.0, 1000.0);
            cullWorldFrames(scene, fixture, 1);
            WorldLeg leg;
            // No cube map: the rays alone shade.
            leg.mMasks = worldMasks(fixture.mRecord, false);
            leg.mMapped = 0;
            leg.mBounce = true;
            leg.mOcclusion = places[index];
            // The turn keeps the lamp; only the view changes.
            GpuSceneVkFixture::Cluster cluster = worldCluster(leg.mMasks, 1, true);
            cluster.mViewInverse = osg::Matrixd::inverse(fixture.mView->getViewMatrix());
            frames[index] = renderWorldFrame(value, scene, fixture, atlas, leg, 1, &cluster);
            const auto& gpu = GpuSceneVkFixture::device(*scene.mScene);
            EXPECT_TRUE(gpu.mAmbientReady) << index;
            ASSERT_NE(gpu.mAmbientBlur.mImage, VK_NULL_HANDLE);
            ASSERT_EQ(gpu.mAmbientBlur.mWidth, sWorldWidth / 2);
            shares[index] = readLevel(value, 2 % Vulkan::sFramesInFlight, gpu.mAmbientBlur, 0,
                gpu.mAmbientBlur.mWidth * gpu.mAmbientBlur.mHeight * 4);
        }
        constexpr std::uint32_t width = sWorldWidth / 2;
        for (std::size_t index = 0; index < 2; ++index)
        {
            // The floor the table hides from the lamp.
            const float shaded = lampShareAt(shares[index], width, across(16.f), down(0.f));
            EXPECT_LT(shaded, 0.5f) << index;
            // Open floor, then the table top.
            const float open = lampShareAt(shares[index], width, across(35.f), down(30.f));
            EXPECT_GT(open, 0.99f) << index;
            const float top = lampShareAt(shares[index], width, across(0.f), down(0.f));
            EXPECT_GT(top, 0.99f) << index;
        }
        int widest = 0;
        for (std::size_t i = 3; i < shares[0].size(); i += 4)
            widest
                = std::max(widest, std::abs(std::to_integer<int>(shares[0][i]) - std::to_integer<int>(shares[1][i])));
        EXPECT_LE(widest, 1);
        // The rope is too thin to shade the floor.
        EXPECT_GT(lampShareAt(shares[3], width, across(12.f), down(0.f)), 0.99f);
        EXPECT_GT(lampShareAt(shares[3], width, across(16.f), down(0.f)), 0.99f);
        // Above the lamp, the plate hangs: the ceiling stays lit.
        for (std::size_t index = 4; index < scenes.size(); ++index)
            EXPECT_GT(lampShareAt(shares[index], width, across(16.f), down(0.f)), 0.99f) << index;
        // The lamp's light leaves the shaded floor only.
        const float lit = shade(frames[2], across(16.f), down(0.f));
        EXPECT_LT(shade(frames[1], across(16.f), down(0.f)), lit - 0.05f) << lit;
        EXPECT_NEAR(
            shade(frames[1], across(35.f), down(30.f)), shade(frames[2], across(35.f), down(30.f)), 2.f / 255.f);
        dropWorldAtlas(value, atlas);
    }

    /// A blended pane hovering above the floor's far half.
    void addGlassPane(Scene& scene, float alpha, bool actor = false)
    {
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        osg::ref_ptr<osg::Group> pane = makeQuadNode(*program, osg::Vec3f(14.f, 8.f, 6.f), osg::Vec3f(28.f, 0.f, 0.f),
            osg::Vec3f(0.f, 32.f, 0.f), nullptr, Mask_Static);
        osg::StateSet* state = pane->getChild(0)->getOrCreateStateSet();
        auto* material = dynamic_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
        material->setDiffuse({ 0.3f, 0.3f, 0.3f, alpha });
        material->setAmbient({ 1.f, 1.f, 1.f, 1.f });
        material->setStateSet(state);
        // Glass blends without an alpha test.
        state->getOrCreateUniform("alphaRef", osg::Uniform::FLOAT)->set(0.f);
        state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false));
        state->setRenderBinDetails(MWRender::RenderBin_DepthSorted, "DepthSortedBin");
        if (actor)
        {
            pane->getChild(0)->setNodeMask(~0u);
            state->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, true));
            state->setRenderBinDetails(0, "RenderBin");
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> root = new SceneUtil::PositionAttitudeTransform;
            root->setNodeMask(Mask_Actor);
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            skeleton->addChild(bone);
            auto rig = makeRig(*program, false);
            rig->setName("rig");
            skeleton->addChild(rig);
            pane->setNodeMask(~0u);
            osg::ref_ptr<osg::Group> object = new osg::Group;
            object->addChild(skeleton);
            object->addChild(pane);
            root->addChild(object);
            scene.mScene->captureActor(*object, *root);
            EXPECT_TRUE(
                GpuSceneVkFixture::actorBatched(*scene.mScene, *root, *static_cast<osg::Geometry*>(pane->getChild(0))));
            scene.mScene->getNode()->addChild(root);
        }
        else
        {
            scene.mScene->capture(*pane, GpuProducer::Animation, Mask_Static);
            scene.mScene->getNode()->addChild(pane);
        }
    }

    TEST_F(MWRenderGpuSceneVk, separates_blended_shadow_receivers)
    {
        Device& value = shared();
        WorldAtlas atlas = makeWorldAtlas(value);
        std::array<ShadowRender, 2> frames;
        for (std::size_t blended = 0; blended < frames.size(); ++blended)
        {
            CasterScene scene(value, shadowDefines(1));
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            osg::ref_ptr<osg::Group> pane = makeQuadNode(*program, osg::Vec3f(4.f, 8.f, 3.f),
                osg::Vec3f(36.f, 0.f, 0.f), osg::Vec3f(0.f, 32.f, 0.f), nullptr, Mask_Static);
            osg::StateSet* state = pane->getChild(0)->getOrCreateStateSet();
            if (blended != 0)
            {
                state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
                state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
                state->setRenderBinDetails(MWRender::RenderBin_DepthSorted, "DepthSortedBin");
            }
            scene.mScene->capture(*pane, GpuProducer::Animation, Mask_Static);
            scene.mScene->getNode()->addChild(pane);
            WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
            cullWorldFrames(scene, fixture, 2);
            fixture.mRecord.mSource = 4.f;
            WorldLeg leg;
            leg.mMasks = worldMasks(fixture.mRecord, true);
            leg.mSoft = true;
            frames[blended] = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        }
        dropWorldAtlas(value, atlas);
        for (const auto& [x, y] : { std::pair(12.f, 16.f), std::pair(20.f, 24.f), std::pair(32.f, 32.f) })
        {
            const float opaque = floorShade(frames[0], x, y);
            EXPECT_GT(opaque, 0.2f);
            EXPECT_NEAR(floorShade(frames[1], x, y), opaque, 0.02f) << x << ',' << y;
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_actor_spell_lighting)
    {
        class LitAnimation : public Animation
        {
        public:
            LitAnimation(SceneUtil::PositionAttitudeTransform& actor, osg::Group& root)
                : Animation(MWWorld::Ptr{}, &actor, nullptr)
                , mActor(actor)
            {
                mObjectRoot = &root;
            }

            void refreshGpuInstances() override
            {
                mCaptureScene->removeActor(mActor);
                mCaptureScene->captureActor(*mObjectRoot, mActor);
            }

        private:
            SceneUtil::PositionAttitudeTransform& mActor;
        };

        Device& value = shared();
        WorldAtlas atlas = makeWorldAtlas(value);
        for (const auto samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
        {
            SCOPED_TRACE(samples);
            for (const bool cutout : { false, true })
            {
                SCOPED_TRACE(cutout);
                std::array<std::array<std::array<float, 3>, 4>, 2> allShades{};
                auto backgrounds = allShades;
                auto holes = allShades;
                for (const bool bounce : { false, true })
                {
                    SCOPED_TRACE(bounce);
                    auto& shades = allShades[bounce];
                    for (std::size_t blended = 0; blended < shades.size(); ++blended)
                    {
                        auto defines = shadowDefines(1);
                        defines["physicalFalloff"] = "1";
                        defines["indirectLight"] = bounce ? "1" : "0";
                        defines["indirectLightValue"] = "0.5";
                        CasterScene scene(value, defines);
                        scene.mScene->setMaterialValues({ 1.53f, 0.f, 0.f });
                        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, cutout, true);
                        const osg::ref_ptr<osg::Texture2D> texture = cutout
                            ? makeTexture(makePixels(2, 1, GL_RGBA, { 255, 255, 255, 0, 255, 255, 255, 255 }))
                            : osg::ref_ptr<osg::Texture2D>{};
                        osg::ref_ptr<osg::Group> pane = makeQuadNode(*program, osg::Vec3f(-20.f, -20.f, 6.f),
                            osg::Vec3f(40.f, 0.f, 0.f), osg::Vec3f(0.f, 40.f, 0.f), texture, Mask_Static);
                        osg::StateSet* state = pane->getChild(0)->getOrCreateStateSet();
                        auto* material
                            = dynamic_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
                        material->setDiffuse({ 0.3f, 0.3f, 0.3f, 1.f });
                        material->setAmbient({ 0.3f, 0.3f, 0.3f, 1.f });
                        material->setStateSet(state);
                        state->removeMode(GL_BLEND);
                        state->removeUniform("alpha");
                        state->removeUniform("actorFade");
                        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor
                            = new SceneUtil::PositionAttitudeTransform;
                        actor->setNodeMask(Mask_Actor);
                        actor->addChild(pane);
                        auto animation = std::make_unique<LitAnimation>(*actor, *pane);
                        animation->setGpuScene(scene.mScene.get());
                        animation->setAlpha(1.f, blended == 1 || blended == 2 ? 0.999f : 1.f, 1.f);
                        scene.mScene->getNode()->addChild(actor);
                        std::unique_ptr<LitAnimation> nearAnimation;
                        if (blended == 2)
                        {
                            osg::ref_ptr<osg::Group> nearPane = makeQuadNode(*program, osg::Vec3f(-20.f, -20.f, 10.f),
                                osg::Vec3f(40.f, 0.f, 0.f), osg::Vec3f(0.f, 40.f, 0.f), texture, Mask_Static);
                            osg::StateSet* nearState = nearPane->getChild(0)->getOrCreateStateSet();
                            nearState->removeMode(GL_BLEND);
                            nearState->removeUniform("alpha");
                            nearState->removeUniform("actorFade");
                            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> nearActor
                                = new SceneUtil::PositionAttitudeTransform;
                            nearActor->setNodeMask(Mask_Actor);
                            nearActor->addChild(nearPane);
                            nearAnimation = std::make_unique<LitAnimation>(*nearActor, *nearPane);
                            nearAnimation->setGpuScene(scene.mScene.get());
                            nearAnimation->setAlpha(1.f, 0.001f, 1.f);
                            scene.mScene->getNode()->addChild(nearActor);
                        }
                        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
                        fixture.mView->setCullMask(fixture.mView->getCullMask() | Mask_Actor);
                        cullWorldFrames(scene, fixture, 3);
                        for (unsigned int mode = 0; mode < shades[blended].size(); ++mode)
                        {
                            WorldLeg leg;
                            leg.mLit = mode != 0;
                            leg.mBounce = bounce;
                            leg.mActorBounce = blended != 3;
                            leg.mReceiverSamples = samples;
                            leg.mMapped = mode == 2;
                            leg.mMasks = worldMasks(fixture.mRecord, leg.mMapped != 0);
                            auto cluster = worldCluster(leg.mMasks, mode + 1, leg.mLit);
                            if (leg.mLit)
                                cluster.mLights.front().mSpecular.w() = sWorldRadius;
                            const auto frame = renderWorldFrame(value, scene, fixture, atlas, leg, mode + 1, &cluster);
                            shades[blended][mode] = floorShade(frame, 12.f, 16.f);
                            backgrounds[bounce][blended][mode] = floorShade(frame, 30.f, 30.f);
                            holes[bounce][blended][mode] = floorShade(frame, -12.f, 16.f);
                        }
                    }
                    EXPECT_GT(shades[0][1], shades[0][0] + 0.05f);
                    for (std::size_t mode = 0; mode < shades[0].size(); ++mode)
                    {
                        SCOPED_TRACE(mode);
                        EXPECT_NEAR(shades[0][mode], shades[3][mode], 1.f / 255.f);
                        EXPECT_NEAR(shades[1][mode], shades[0][mode], 2.f / 255.f);
                        EXPECT_NEAR(shades[2][mode], shades[1][mode], 2.f / 255.f);
                        for (std::size_t variant = 1; variant < shades.size(); ++variant)
                        {
                            EXPECT_NEAR(backgrounds[bounce][variant][mode], backgrounds[bounce][0][mode], 1.f / 255.f);
                            if (cutout)
                            {
                                EXPECT_NEAR(holes[bounce][variant][mode], holes[bounce][0][mode], 1.f / 255.f);
                            }
                        }
                    }
                }
                EXPECT_GT(allShades[1][0][1], allShades[0][0][1] + 0.02f);
                if (cutout)
                {
                    EXPECT_GT(holes[0][0][1], allShades[0][0][1] + 0.05f);
                }
            }
        }
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_floor_bounce_off_blended_glass)
    {
        Device& value = shared();

        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.25";
        constexpr float alpha = 0.5f;
        WorldAtlas atlas = makeWorldAtlas(value);
        for (const bool actor : { false, true })
        {
            SCOPED_TRACE(actor);
            CasterScene plain(value, shadowDefines(1));
            CasterScene bounced(value, bounce);
            WorldFixture plainFixture = makeWorldFixture(plain, worldCasters(), false);
            WorldFixture bouncedFixture = makeWorldFixture(bounced, worldCasters(), false);
            addGlassPane(plain, alpha, actor);
            addGlassPane(bounced, alpha, actor);
            plainFixture.mView->setCullMask(plainFixture.mView->getCullMask() | Mask_Actor);
            bouncedFixture.mView->setCullMask(bouncedFixture.mView->getCullMask() | Mask_Actor);
            const WorldFrames off
                = renderWorldLegs(value, plain, plainFixture, atlas, plainFixture.mRecord, sWorldAll, true);
            const WorldFrames on
                = renderWorldLegs(value, bounced, bouncedFixture, atlas, bouncedFixture.mRecord, sWorldAll, true);
            ASSERT_EQ(on.mLit.mPixels.size(), sWorldWidth * sWorldWidth * 4);

            // The pane shows; the bounce lifts the open floor.
            EXPECT_GT(std::abs(floorShade(off.mLit, 20.f, 20.f) - floorShade(off.mLit, 20.f, -20.f)), 0.02f);
            EXPECT_GT(bounceAt(on.mLit, off.mLit, 20.f, -20.f), 0.05f);
            // The pane passes the mirrored floor's bounce and adds none.
            for (const auto& [x, y] : { std::pair(20.f, 20.f), std::pair(30.f, 30.f), std::pair(36.f, 12.f) })
                EXPECT_NEAR(
                    bounceAt(on.mLit, off.mLit, x, y), (1.f - alpha) * bounceAt(on.mLit, off.mLit, x, -y), 3.f / 255.f)
                    << x << ',' << y;
        }
        dropWorldAtlas(value, atlas);
    }

    /// Bounce over each bounce texel's pixels, the wall's side only.
    std::vector<float> bounceTexels(const ShadowRender& on, const ShadowRender& off, std::size_t columns)
    {
        const std::size_t rows = on.mHeight / 4;
        std::vector<float> texels(columns * rows, 0.f);
        for (std::size_t row = 0; row < rows * 4; ++row)
            for (std::size_t column = 0; column < columns * 4; ++column)
            {
                const std::size_t at = (row * on.mWidth + column) * 4;
                texels[(row / 4) * columns + column / 4]
                    += static_cast<float>(std::to_integer<int>(on.mPixels[at]) - std::to_integer<int>(off.mPixels[at]))
                    / (16.f * 255.f);
            }
        return texels;
    }

    TEST_F(MWRenderGpuSceneVk, gi_views_select_sources)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
        {
            GTEST_SKIP() << "The raw bounce needs voxel tracing";
        }
        auto defines = shadowDefines(1);
        defines["indirectLight"] = "1";
        defines["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWallFixture(scene);
        cullWorldFrames(scene, fixture, 12);
        unsigned int frame = 0;
        for (const bool mapped : { false, true })
        {
            std::array<std::vector<std::byte>, 4> sources;
            std::array<ShadowRender, 4> frames;
            for (std::size_t mode = 0; mode < sources.size(); ++mode)
            {
                SCOPED_TRACE(mode);
                auto selected = scene.mShaders.getGlobalDefines();
                selected["giView"] = std::to_string(mode % 3);
                scene.mShaders.setGlobalDefines(selected);
                WorldLeg leg;
                leg.mMasks = worldMasks(fixture.mRecord, mapped);
                leg.mMapped = mapped ? 1 : 0;
                leg.mBounce = true;
                leg.mDark = true;
                frames[mode]
                    = renderWorldFrame(value, scene, fixture, atlas, leg, ++frame, nullptr, nullptr, &sources[mode]);
            }
            // Filtered radiance is the normal frame's live intermediate.
            EXPECT_EQ(sources[0], sources[1]);
            EXPECT_EQ(sources[0], sources[3]);
            EXPECT_EQ(frames[0].mPixels, frames[3].mPixels);
            ASSERT_EQ(sources[0].size(), sources[2].size());
            std::size_t lit = 0;
            std::size_t rawLit = 0;
            std::size_t different = 0;
            for (std::size_t at = 0; at < sources[0].size(); at += 16)
            {
                std::array<std::uint32_t, 4> filtered{}, raw{};
                std::memcpy(filtered.data(), sources[0].data() + at, 16);
                std::memcpy(raw.data(), sources[2].data() + at, 16);
                lit += filtered[0] != 0 || (filtered[1] & 0xffffu) != 0;
                rawLit += raw[0] != 0 || (raw[1] & 0xffffu) != 0;
                different += filtered[0] != raw[0] || filtered[1] != raw[1];
                EXPECT_EQ(filtered[2], raw[2]);
                EXPECT_EQ(filtered[3], raw[3]);
            }
            EXPECT_GT(lit, 100u);
            EXPECT_GT(different, 100u);
            if (mapped)
            {
                EXPECT_GT(rawLit, 100u);
            }
            else
            {
                EXPECT_EQ(rawLit, 0u);
            }
        }
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, spreads_the_voxel_bounce_across_groups)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "the voxel bounce needs a discrete GPU";

        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        CasterScene plain(value, shadowDefines(1));
        CasterScene bounced(value, bounce);
        WorldFixture plainFixture = makeWallFixture(plain);
        WorldFixture bouncedFixture = makeWallFixture(bounced);
        const WorldFrames off
            = renderWorldLegs(value, plain, plainFixture, atlas, plainFixture.mRecord, sWorldAll, true, true);
        const WorldFrames on
            = renderWorldLegs(value, bounced, bouncedFixture, atlas, bouncedFixture.mRecord, sWorldAll, true, true);
        dropWorldAtlas(value, atlas);
        ASSERT_EQ(on.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // The lit floor before the wall at the centre column.
        const std::size_t columns = sWorldWidth / 8 - 1;
        const std::size_t rows = sWorldWidth / 4;
        const std::vector<float> texels = bounceTexels(on.mMapped, off.mMapped, columns);
        // A step against its neighbours' steps, so gradients cancel.
        float edge = 0.f;
        float inside = 0.f;
        int edges = 0;
        int insides = 0;
        const auto add = [&](std::size_t at, std::size_t stride, std::size_t next) {
            const float step = texels[at + stride] - texels[at];
            const float around
                = 0.5f * (texels[at] - texels[at - stride] + texels[at + 2 * stride] - texels[at + stride]);
            const bool across = next % 8 == 0;
            (across ? edge : inside) += std::abs(step - around);
            ++(across ? edges : insides);
        };
        for (std::size_t row = 0; row < rows; ++row)
            for (std::size_t column = 0; column < columns; ++column)
            {
                const std::size_t at = row * columns + column;
                // Along the wall: the blur's reach past it varies across.
                if (row >= 1 && row + 2 < rows)
                    add(at, columns, row + 1);
            }
        ASSERT_GT(edges, 0);
        ASSERT_GT(insides, 0);
        edge /= static_cast<float>(edges);
        inside /= static_cast<float>(insides);
        EXPECT_GT(inside, 0.f);
        EXPECT_LT(edge, 1.25f * inside) << edge << " across edges, " << inside << " inside";
    }

    TEST_F(MWRenderGpuSceneVk, traces_a_shared_world_point_once)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "the voxel bounce needs a discrete GPU";

        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        CasterScene scene(value, bounce);
        WorldFixture fixture = makeWallFixture(scene);
        renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll, true);
        dropWorldAtlas(value, atlas);

        const auto& vk = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_NE(vk.mPointSlots, 0u);
        // Trace groups, then the count and the points lost.
        const std::vector<std::uint32_t> head = readArena(value, vk.mBouncePoints, 8 * sizeof(std::uint32_t));
        const std::uint32_t count = head[3];
        ASSERT_GT(count, 0u);
        ASSERT_LE(count, vk.mPointCap);
        EXPECT_EQ(head[4], 0u);
        // One trace per listed point.
        EXPECT_EQ(head[0], (count + 31) / 32);
        const std::size_t first = 8 + 2 * std::size_t{ vk.mPointSlots };
        const std::vector<std::uint32_t> words
            = readArena(value, vk.mBouncePoints, (first + 2 * std::size_t{ count }) * sizeof(std::uint32_t));
        // Two key words a point; each key once.
        std::vector<std::uint64_t> listed;
        for (std::size_t at = first; at < words.size(); at += 2)
            listed.push_back(words[at] | (std::uint64_t{ words[at + 1] } << 32));
        EXPECT_EQ(std::set<std::uint64_t>(listed.begin(), listed.end()).size(), listed.size());

        // Floor point (-24, 8) spans texel groups 0 and 1.
        const osg::Vec3f eye = osg::Vec3d(0., 0., 0.) * osg::Matrixd::inverse(worldEye());
        constexpr float voxel = 32.f;
        constexpr float spacing = voxel / 4.f;
        const auto cornerOf = [&](float world, float at) {
            return static_cast<std::uint32_t>(std::lround((at - (std::floor(world / voxel) - 48.f) * voxel) / spacing));
        };
        const std::uint32_t cellX = cornerOf(eye.x(), -24.f);
        const std::uint32_t cellY = cornerOf(eye.y(), 8.f);
        const std::uint32_t height = cornerOf(eye.z(), 0.f);
        // Level zero, face +z, the untilted bin.
        const std::uint64_t key
            = (cellX | (cellY << 9) | (height << 18) | (4u << 29)) | (std::uint64_t{ 2u | (2u << 3) } << 32);
        EXPECT_EQ(std::count(listed.begin(), listed.end(), key), 1) << std::hex << key;
    }

    /// Bounce on a small raised plate from a shifted eye.
    std::vector<float> plateBounce(Device& value, const osg::Vec2f& shift)
    {
        // Narrower than the blur's reach, off the floor's plane.
        constexpr float side = 6.f;
        constexpr float height = 6.f;
        constexpr double field = 50.0;
        const osg::Vec2f corner(-42.f, 10.f);
        Shader::ShaderManager::DefineMap bounce = shadowDefines(1);
        bounce["indirectLight"] = "1";
        bounce["indirectLightValue"] = "0.5";
        WorldAtlas atlas = makeWorldAtlas(value);
        std::array<WorldFrames, 2> legs;
        for (std::size_t on = 0; on < legs.size(); ++on)
        {
            CasterScene scene(value, on != 0 ? bounce : shadowDefines(1));
            WorldFixture fixture = makeWallFixture(scene);
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            placeQuad(scene, *program, osg::Vec3f(corner.x(), corner.y(), height), osg::Vec3f(side, 0.f, 0.f),
                osg::Vec3f(0.f, side, 0.f), Mask_Static);
            // Perspective gives texels their footprint, as in game.
            fixture.mView->setProjectionMatrixAsPerspective(field, 1., 1., 200.);
            fixture.mView->setViewMatrix(osg::Matrixd::lookAt(
                osg::Vec3d(shift.x(), shift.y(), 100.), osg::Vec3d(shift.x(), shift.y(), 0.), osg::Vec3d(0., 1., 0.)));
            legs[on] = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll, true, true);
        }
        dropWorldAtlas(value, atlas);
        // Pixels per world unit at the plate's depth.
        const float scale = static_cast<float>(sWorldWidth)
            / (2.f * (100.f - height) * static_cast<float>(std::tan(osg::DegreesToRadians(field / 2.0))));
        constexpr int margin = 3;
        const int inside = static_cast<int>(side * scale) - 2 * margin;
        const int half = static_cast<int>(sWorldWidth / 2);
        const int left = static_cast<int>(std::lround((corner.x() - shift.x()) * scale)) + half + margin;
        // Rows run from the top, where y is largest.
        const int top = half - static_cast<int>(std::lround((corner.y() + side - shift.y()) * scale)) + margin;
        std::vector<float> result;
        for (int y = top; y < top + inside; ++y)
            for (int x = left; x < left + inside; ++x)
            {
                const std::size_t at = (static_cast<std::size_t>(y) * sWorldWidth + static_cast<std::size_t>(x)) * 4;
                result.push_back(static_cast<float>(std::to_integer<int>(legs[1].mMapped.mPixels[at])
                                     - std::to_integer<int>(legs[0].mMapped.mPixels[at]))
                    / 255.f);
            }
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, steadies_the_voxel_bounce_on_a_small_surface)
    {
        Device& value = shared();
        if (!value.mDevice->caps().mDiscrete)
            GTEST_SKIP() << "the voxel bounce needs a discrete GPU";

        // Under a bounce texel, as an idle body sways.
        const std::vector<float> still = plateBounce(value, osg::Vec2f());
        const std::vector<float> moved = plateBounce(value, osg::Vec2f(0.37f, 0.23f));
        ASSERT_GT(still.size(), 16u);
        float level = 0.f;
        float change = 0.f;
        for (std::size_t index = 0; index < still.size(); ++index)
        {
            level += still[index];
            change += std::abs(moved[index] - still[index]);
        }
        level /= static_cast<float>(still.size());
        change /= static_cast<float>(still.size());
        // The plate takes bounce light.
        EXPECT_GT(level, 0.02f);
        EXPECT_LT(change, 0.08f * level) << change << " change on " << level;
    }

    /// World units across a cube shadow's side edge.
    float cubeEdgeWidth(const ShadowRender& frame, float x)
    {
        const float dark = floorShade(frame, x, 0.f);
        const float lit = floorShade(frame, x, 16.f);
        float first = 0.f;
        float last = 0.f;
        for (int index = 0; index < 128; ++index)
        {
            const float y = static_cast<float>(index) * 0.125f;
            const float share = (floorShade(frame, x, y) - dark) / (lit - dark);
            if (share < 0.1f)
                first = y;
            if (share < 0.9f)
                last = y;
        }
        return last - first;
    }

    TEST_F(MWRenderGpuSceneVk, softens_a_cube_by_its_source)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        cullWorldFrames(scene, fixture, 2);

        WorldAtlas atlas = makeWorldAtlas(value);
        SceneUtil::WorldShadowManager::Record record = fixture.mRecord;
        WorldLeg leg;
        record.mSource = 0.5f;
        leg.mMasks = worldMasks(record, true);
        const ShadowRender hard = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        record.mSource = 4.f;
        leg.mMasks = worldMasks(record, true);
        const ShadowRender soft = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        ASSERT_EQ(soft.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The pillar's shadow edge runs near y seven.
        EXPECT_LT(floorShade(hard, 20.f, 0.f), floorShade(hard, 20.f, 16.f) - 0.15f);
        EXPECT_GT(cubeEdgeWidth(soft, 20.f), 2.f * cubeEdgeWidth(hard, 20.f));
        dropWorldAtlas(value, atlas);
    }

    /// The light's share a floor point keeps.
    float worldShare(const ShadowRender& unlit, const ShadowRender& lit, const ShadowRender& mapped, float x, float y)
    {
        const float dark = floorShade(unlit, x, y);
        return (floorShade(mapped, x, y) - dark) / std::max(floorShade(lit, x, y) - dark, 1e-3f);
    }

    /// World units across y losing over a twentieth.
    float lossWidth(const ShadowRender& unlit, const ShadowRender& lit, const ShadowRender& mapped, float x)
    {
        float first = 0.f;
        float last = 0.f;
        bool found = false;
        for (int index = -96; index <= 96; ++index)
        {
            const float y = static_cast<float>(index) * 0.25f;
            if (worldShare(unlit, lit, mapped, x, y) >= 0.95f)
                continue;
            first = found ? first : y;
            last = y;
            found = true;
        }
        return last - first;
    }

    TEST_F(MWRenderGpuSceneVk, blurs_a_strip_under_a_broad_source)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        // A strip two units wide, twenty from the light.
        placeQuad(scene, *program, osg::Vec3f(-10.f, -1.f, 0.f), osg::Vec3f(0.f, 2.f, 0.f), osg::Vec3f(0.f, 0.f, 20.f),
            Mask_Static);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false, program.get());
        cullWorldFrames(scene, fixture, 5);

        WorldAtlas atlas = makeWorldAtlas(value);
        SceneUtil::WorldShadowManager::Record record = fixture.mRecord;
        WorldLeg leg;
        leg.mMasks = worldMasks(record, false);
        leg.mMapped = 0;
        leg.mLit = false;
        const ShadowRender unlit = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        leg.mLit = true;
        const ShadowRender lit = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        leg.mMapped = 1;
        // Opaque floors read broad sources from the screen pass.
        leg.mSoft = true;
        const auto mapped = [&](float source, unsigned int frame) {
            record.mSource = source;
            leg.mMasks = worldMasks(record, true);
            return renderWorldFrame(value, scene, fixture, atlas, leg, frame);
        };
        // A lantern's source, bc mushroom 256's, and no bound.
        const ShadowRender lantern = mapped(2.f, 3);
        const ShadowRender glow = mapped(8.f, 4);
        const ShadowRender boundless = mapped(1000.f, 5);
        ASSERT_EQ(boundless.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // At x twenty the strip's shadow spans five units.
        constexpr float x = 20.f;
        // The lantern keeps a sharp, dark shadow.
        EXPECT_LT(worldShare(unlit, lit, lantern, x, 0.f), 0.1f);
        const float sharp = lossWidth(unlit, lit, lantern, x);
        EXPECT_LT(sharp, 7.f);
        // The glow lights the core and widens the penumbra.
        EXPECT_GT(worldShare(unlit, lit, glow, x, 0.f), 0.3f);
        EXPECT_GT(lossWidth(unlit, lit, glow, x), 2.f * sharp);
        // Sixteen texels bound the kernel at any source.
        const float texel = 100.f * SceneUtil::worldFaceTangent(static_cast<int>(sWorldFaceWidth)) / sWorldFaceWidth;
        EXPECT_LT(lossWidth(unlit, lit, boundless, x), 5.f + 2.f * 18.f * texel);
        // The floor beside it keeps its light.
        for (const osg::Vec2f& point :
            { osg::Vec2f(x, 20.f), osg::Vec2f(x, -20.f), osg::Vec2f(40.f, 30.f), osg::Vec2f(44.f, -40.f) })
            EXPECT_GT(worldShare(unlit, lit, glow, point.x(), point.y()), 0.97f) << point.x() << ',' << point.y();
        // The kernel crosses a face edge and corner cleanly.
        for (int step = -6; step <= 6; ++step)
        {
            const float at = static_cast<float>(step);
            EXPECT_GT(worldShare(unlit, lit, glow, at, 12.f), 0.97f) << at;
            EXPECT_GT(worldShare(unlit, lit, glow, at, at + 30.f), 0.97f) << at;
        }

        // A wider source buys no taps: eight, then thirty-two.
        std::ifstream file(
            std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders/lib/light/worldfilter.glsl");
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::smatch search;
        ASSERT_TRUE(std::regex_search(text, search, std::regex(R"(const int sWorldSearch = (\d+);)")));
        EXPECT_LE(std::stoi(search[1]), 8);
        std::smatch filter;
        ASSERT_TRUE(std::regex_search(text, filter, std::regex(R"(int taps = [^?;]+\? (\d+) : (\d+);)")));
        EXPECT_LE(std::max(std::stoi(filter[1]), std::stoi(filter[2])), 32);
        std::smatch widest;
        ASSERT_TRUE(std::regex_search(text, widest, std::regex(R"(const float sWorldWidest = ([\d.]+);)")));
        EXPECT_LE(std::stof(widest[1]), 16.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, lights_grazing_broad_receivers)
    {
        Device& value = shared();
        for (const bool pillar : { false, true })
        {
            CasterScene scene(value, shadowDefines(1));
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            ASSERT_NE(program, nullptr);
            if (pillar)
                placeQuad(scene, *program, osg::Vec3f(0.f, -16.f, -20.f), osg::Vec3f(0.f, 32.f, 0.f),
                    osg::Vec3f(0.f, 0.f, 40.f), Mask_Static);
            WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false, program.get());
            fixture.mRecord.mOrigin = osg::Vec3f(-30.f, 0.f, 4.f);
            for (unsigned int face = 0; face < fixture.mFaces.size(); ++face)
                fixture.mFaces[face]->setViewMatrix(SceneUtil::worldFaceView(fixture.mRecord.mOrigin, face));
            cullWorldFrames(scene, fixture, 4);
            WorldAtlas atlas = makeWorldAtlas(value);
            WorldLeg leg;
            leg.mMapped = 0;
            leg.mLit = false;
            const auto render = [&](unsigned int frame) {
                leg.mMasks = worldMasks(fixture.mRecord, leg.mMapped != 0);
                const auto cluster = worldCluster(leg.mMasks, frame, leg.mLit, fixture.mRecord.mOrigin);
                return renderWorldFrame(value, scene, fixture, atlas, leg, frame, &cluster);
            };
            const ShadowRender unlit = render(1);
            leg.mLit = true;
            const ShadowRender lit = render(2);
            leg.mMapped = 1;
            leg.mSoft = true;
            fixture.mRecord.mSource = 2.f;
            const ShadowRender narrow = render(3);
            fixture.mRecord.mSource = 8.f;
            const ShadowRender broad = render(4);
            if (pillar)
            {
                EXPECT_LT(worldShare(unlit, lit, narrow, 20.f, 0.f), 0.1f);
                EXPECT_LT(worldShare(unlit, lit, broad, 20.f, 0.f), 0.2f);
                EXPECT_GT(worldShare(unlit, lit, broad, 20.f, 30.f), 0.97f);
            }
            else
            {
                for (const float x : { 10.f, 20.f, 30.f, 40.f })
                    for (const float y : { -30.f, -20.f, -10.f, 0.f, 10.f, 20.f, 30.f })
                    {
                        EXPECT_GT(worldShare(unlit, lit, narrow, x, y), 0.97f) << x << ',' << y;
                        EXPECT_GT(worldShare(unlit, lit, broad, x, y), 0.97f) << x << ',' << y;
                    }
            }
            dropWorldAtlas(value, atlas);
        }
    }

    TEST_F(MWRenderGpuSceneVk, reads_a_moving_cube_from_the_fine_atlas)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        cullWorldFrames(scene, fixture, 2);

        WorldAtlas atlas = makeWorldAtlas(value);
        WorldAtlas fine = makeWorldAtlas(value, static_cast<std::uint32_t>(SceneUtil::sWorldFineSize));
        SceneUtil::WorldShadowManager::Record record = fixture.mRecord;
        // A point source: texels alone widen the edge.
        record.mSource = 0.1f;
        WorldLeg leg;
        leg.mMasks = worldMasks(record, true);
        const ShadowRender coarse = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        record.mLayer |= SceneUtil::WorldShadowManager::sFineLayer;
        leg.mMasks = worldMasks(record, true);
        leg.mFine = &fine;
        const ShadowRender sharp = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        ASSERT_EQ(sharp.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // The fine faces shadow as the coarse ones do.
        for (const osg::Vec2f& point : { osg::Vec2f(10.f, 0.f), osg::Vec2f(30.f, 0.f), osg::Vec2f(10.f, 20.f),
                 osg::Vec2f(-20.f, 0.f), osg::Vec2f(40.f, 30.f) })
            EXPECT_NEAR(floorShade(sharp, point.x(), point.y()), floorShade(coarse, point.x(), point.y()), 0.02f)
                << point.x() << ',' << point.y();
        EXPECT_LT(floorShade(sharp, 20.f, 0.f), floorShade(sharp, 20.f, 16.f) - 0.15f);
        // At four times the texels, a sharper edge.
        EXPECT_LT(cubeEdgeWidth(sharp, 20.f), 0.75f * cubeEdgeWidth(coarse, 20.f));
        dropWorldAtlas(value, fine);
        dropWorldAtlas(value, atlas);
    }

    /// The fine cube and the light, moved together.
    ShadowRender renderMovedCube(Device& value, Scene& scene, WorldFixture& fixture, const WorldAtlas& atlas,
        const WorldAtlas& fine, const SceneUtil::WorldShadowManager::Record& record, unsigned int frame, bool mapped)
    {
        WorldLeg leg;
        leg.mMasks = worldMasks(record, mapped);
        leg.mMapped = mapped ? 1 : 0;
        leg.mFine = &fine;
        const GpuSceneVkFixture::Cluster cluster = worldCluster(leg.mMasks, frame, true, record.mOrigin);
        return renderWorldFrame(value, scene, fixture, atlas, leg, frame, &cluster);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_grazing_receivers_free_of_cube_acne)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        // A shelf board: top tilted a degree, normals lean out.
        const float tilt = -0.0193f;
        osg::ref_ptr<osg::Group> top = makeQuadNode(*program, osg::Vec3f(10.f, -8.f, -8.f * tilt),
            osg::Vec3f(36.f, 0.f, 0.f), osg::Vec3f(0.f, 56.f, 56.f * tilt), nullptr, Mask_Static);
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(4);
        std::fill(normals->begin(), normals->end(), osg::Vec3f(-0.7f, 0.f, 0.7f));
        top->getChild(0)->asGeometry()->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        scene.mScene->capture(*top, GpuProducer::Animation, Mask_Static);
        scene.mScene->getNode()->addChild(top);
        // Its front faces the light.
        placeQuad(scene, *program, osg::Vec3f(10.f, -8.f, -8.f * tilt - 4.f), osg::Vec3f(0.f, 56.f, 56.f * tilt),
            osg::Vec3f(0.f, 0.f, 4.f), Mask_Static);
        // A low block standing on the top.
        placeQuad(scene, *program, osg::Vec3f(16.f, 16.f, 16.f * tilt), osg::Vec3f(0.f, 4.f, 4.f * tilt),
            osg::Vec3f(0.f, 0.f, 3.f), Mask_Static);
        WorldFixture fixture = addWorldCameras(scene, worldCasters());
        cullWorldFrames(scene, fixture, 2);

        WorldAtlas atlas = makeWorldAtlas(value);
        WorldAtlas fine = makeWorldAtlas(value, static_cast<std::uint32_t>(SceneUtil::sWorldFineSize));
        WorldLeg dark;
        dark.mMasks = worldMasks(fixture.mRecord, false);
        dark.mMapped = 0;
        dark.mLit = false;
        const ShadowRender unlit = renderWorldFrame(value, scene, fixture, atlas, dark, 1);
        ASSERT_EQ(unlit.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // A carried torch's cube and source.
        SceneUtil::WorldShadowManager::Record record = fixture.mRecord;
        record.mLayer |= SceneUtil::WorldShadowManager::sFineLayer;
        record.mSource = 2.f;
        unsigned int first = 5;
        float before = 0.f;
        // The torch sways through the top's plane, forty units out.
        for (const float rise : { -1.f, -0.5f, -0.2f, -0.08f, -0.04f, -0.02f, 0.f, 0.02f, 0.04f, 0.08f, 0.2f, 0.5f })
        {
            record.mOrigin = osg::Vec3f(-30.f, -7.f, -7.f * tilt + rise);
            for (unsigned int face = 0; face < fixture.mFaces.size(); ++face)
                fixture.mFaces[face]->setViewMatrix(SceneUtil::worldFaceView(record.mOrigin, face));
            for (unsigned int frame = first - 1; frame <= first + 2; ++frame)
            {
                cullFrame(*fixture.mRoot, *fixture.mView, frame);
                scene.mScene->sealFrame(frame);
            }
            const ShadowRender lit = renderMovedCube(value, scene, fixture, atlas, fine, record, first, false);
            const ShadowRender mapped = renderMovedCube(value, scene, fixture, atlas, fine, record, first + 1, true);
            first += 4;
            float low = 1.f;
            float high = 0.f;
            float sum = 0.f;
            int count = 0;
            for (int row = 0; row <= 16; ++row)
                for (int column = 0; column <= 26; ++column)
                {
                    const float x = 12.f + 2.f * static_cast<float>(row);
                    const float y = -6.f + 2.f * static_cast<float>(column);
                    // Leave the block's own shadow out.
                    const float bearing = (y + 7.f) / (x + 30.f);
                    if (bearing > 0.45f && bearing < 0.65f && x > 14.f)
                        continue;
                    const float share = worldShare(unlit, lit, mapped, x, y);
                    low = std::min(low, share);
                    high = std::max(high, share);
                    sum += share;
                    ++count;
                }
            // No stripes: the whole top takes one share.
            EXPECT_LT(high - low, 0.05f) << rise << ": " << low << " to " << high;
            // The share follows the flame without a jump.
            const float mean = sum / static_cast<float>(count);
            if (rise > -1.f)
            {
                EXPECT_GE(mean, before - 0.02f) << rise;
                EXPECT_LT(mean, before + 0.2f) << rise;
            }
            before = mean;
            // Above the plane, the block still casts its shadow.
            if (rise > 0.f)
            {
                for (const osg::Vec2f& point :
                    { osg::Vec2f(24.f, 22.f), osg::Vec2f(34.f, 28.f), osg::Vec2f(44.f, 33.f) })
                    EXPECT_LT(worldShare(unlit, lit, mapped, point.x(), point.y()), 0.1f)
                        << rise << ": " << point.x() << ',' << point.y();
            }
        }
        dropWorldAtlas(value, fine);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, crosses_a_cube_edge_without_a_line)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        for (int step = -6; step <= 6; ++step)
        {
            // The floor crosses an edge at zero.
            expectFloorLit(frames, static_cast<float>(step), 0.f);
            // And a corner, where both minors turn.
            expectFloorLit(frames, static_cast<float>(step), static_cast<float>(step) + 30.f);
        }
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, reads_an_open_face_as_lit)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        // One far caster empties the floor's face.
        WorldFixture fixture
            = makeWorldFixture(scene, { osg::BoundingSphere(worldLight() + osg::Vec3f(120.f, 0.f, 0.f), 8.f) }, false);
        ASSERT_NE(fixture.mRecord.mOpen & (1u << 5), 0u);

        WorldAtlas atlas = makeWorldAtlas(value);
        // No face drawn, every layer shadows.
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, 0u);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        expectFloorLit(frames, -30.f, 0.f);
        expectFloorLit(frames, -20.f, 10.f);
        expectFloorLit(frames, -40.f, -10.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, shadows_lit_normals_on_a_turned_facet)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        // Behind the slab: turned from the light, normals up.
        placeQuad(scene, *program, osg::Vec3f(8.f, -4.f, 12.f), osg::Vec3f(0.f, 8.f, 0.f), osg::Vec3f(9.f, 0.f, -12.f),
            Mask_Static);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        for (const float x : { 10.f, 12.f, 15.f })
            expectFloorDark(frames, x, 0.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, shadows_smooth_actor_surfaces)
    {
        Device& value = shared();
        for (const float slope : { 0.f, -0.02f })
        {
            SCOPED_TRACE(slope);
            CasterScene scene(value, shadowDefines(1));
            osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
            ASSERT_NE(program, nullptr);
            // Smooth normals face a torch below the geometric plane.
            osg::ref_ptr<osg::Group> surface = makeQuadNode(*program, osg::Vec3f(8.f, -32.f, 8.f * slope),
                osg::Vec3f(36.f, 0.f, 36.f * slope), osg::Vec3f(0.f, 64.f, 0.f), nullptr, ~0u);
            auto& geometry = *surface->getChild(0)->asGeometry();
            osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(4);
            std::fill(normals->begin(), normals->end(), osg::Vec3f(-0.7f, 0.f, 0.7f));
            geometry.setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->setNodeMask(Mask_Actor);
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            skeleton->addChild(bone);
            const auto rig = makeRig(*program, false);
            rig->setName("rig");
            skeleton->addChild(rig);
            osg::ref_ptr<osg::Group> object = new osg::Group;
            object->addChild(skeleton);
            object->addChild(surface);
            actor->addChild(object);
            scene.mScene->captureActor(*object, *actor);
            ASSERT_TRUE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, geometry));
            scene.mScene->getNode()->addChild(actor);
            // An external slab must still shade the actor.
            placeQuad(scene, *program, osg::Vec3f(0.f, -4.f, -20.f), osg::Vec3f(0.f, 8.f, 0.f),
                osg::Vec3f(0.f, 0.f, 60.f), Mask_Static);
            WorldFixture fixture = addWorldCameras(scene, worldCasters());
            fixture.mView->setCullMask(Mask_Scene | Mask_Static | Mask_Actor | Mask_RenderToTexture);
            fixture.mRecord.mOrigin = osg::Vec3f(-30.f, 0.f, -0.5f);
            fixture.mRecord.mSource = 2.f;
            fixture.mRecord.mLayer |= SceneUtil::WorldShadowManager::sFineLayer;
            for (unsigned int face = 0; face < fixture.mFaces.size(); ++face)
                fixture.mFaces[face]->setViewMatrix(SceneUtil::worldFaceView(fixture.mRecord.mOrigin, face));
            cullWorldFrames(scene, fixture, 3);
            WorldAtlas atlas = makeWorldAtlas(value);
            WorldAtlas fine = makeWorldAtlas(value, static_cast<std::uint32_t>(SceneUtil::sWorldFineSize));
            WorldLeg leg;
            leg.mFine = &fine;
            leg.mLit = false;
            leg.mMapped = 0;
            const auto render = [&](unsigned int frame) {
                leg.mMasks = worldMasks(fixture.mRecord, leg.mMapped != 0);
                const auto cluster = worldCluster(leg.mMasks, frame, leg.mLit, fixture.mRecord.mOrigin);
                return renderWorldFrame(value, scene, fixture, atlas, leg, frame, &cluster);
            };
            const ShadowRender unlit = render(1);
            leg.mLit = true;
            const ShadowRender lit = render(2);
            leg.mMapped = 1;
            const ShadowRender mapped = render(3);
            ASSERT_EQ(mapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            for (const float x : { 12.f, 24.f, 36.f })
            {
                for (const float y : { -24.f, 24.f })
                {
                    EXPECT_GT(floorShade(lit, x, y) - floorShade(unlit, x, y), 0.15f);
                    EXPECT_GT(worldShare(unlit, lit, mapped, x, y), 0.97f) << x << ',' << y;
                }
                EXPECT_LT(worldShare(unlit, lit, mapped, x, 0.f), 0.1f) << x;
            }
            dropWorldAtlas(value, fine);
            dropWorldAtlas(value, atlas);
        }
    }

    TEST_F(MWRenderGpuSceneVk, shades_light_through_a_leaf_from_behind)
    {
        Device& value = shared();

        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["backlitFoliage"] = "1";
        CasterScene scene(value, defines);
        scene.mScene->setMaterialValues({ 4.f, 0.f, 1.f });
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        ASSERT_NE(program, nullptr);
        // A leaf over the light, facing the eye above.
        osg::ref_ptr<osg::Group> leaf = makeQuadNode(*program, osg::Vec3f(-28.f, -12.f, 70.f),
            osg::Vec3f(30.f, 0.f, 0.f), osg::Vec3f(0.f, 24.f, 0.f), nullptr, Mask_Static);
        leaf->getChild(0)->getOrCreateStateSet()->setUserValue(Misc::OsgUserValues::sFoliage, true);
        scene.mScene->capture(*leaf, GpuProducer::Animation, Mask_Static);
        scene.mScene->getNode()->addChild(leaf);
        // Between the light and the leaf past x -13.
        placeQuad(scene, *program, osg::Vec3f(-21.5f, -24.f, 50.f), osg::Vec3f(11.5f, 0.f, 0.f),
            osg::Vec3f(0.f, 48.f, 0.f), Mask_Static);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The light it passes keeps the blocker's shadow.
        expectFloorDark(frames, -5.f, 0.f);
        expectFloorLit(frames, -21.f, 0.f);
        dropWorldAtlas(value, atlas);
    }

    /// A floor; only the twin layer and slab cast.
    WorldFixture makeSheetFixture(Scene& scene, float gap, bool blended)
    {
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> floor = makeQuadNode(*program, osg::Vec3f(-sWorldExtent, -sWorldExtent, 0.f),
            osg::Vec3f(2.f * sWorldExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sWorldExtent, 0.f), nullptr, Mask_Object);
        if (blended)
        {
            // A waterfall layer: blended, writing no depth.
            osg::StateSet* const state = floor->getChild(0)->getOrCreateStateSet();
            state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->setAttributeAndModes(
                new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE_MINUS_SRC_ALPHA));
            state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
        }
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Object);
        scene.mScene->getNode()->addChild(floor);
        // Only the cube draws the twin and the slab.
        placeQuad(scene, *program, osg::Vec3f(0.f, 8.f, gap), osg::Vec3f(sWorldExtent, 0.f, 0.f),
            osg::Vec3f(0.f, 40.f, 0.f), Mask_Static);
        placeQuad(scene, *program, osg::Vec3f(0.f, -sPillarHalf, 0.f), osg::Vec3f(0.f, 2.f * sPillarHalf, 0.f),
            osg::Vec3f(0.f, 0.f, sPillarHeight), Mask_Static);
        WorldFixture result = addWorldCameras(scene, worldCasters());
        result.mView->setCullMask(Mask_Scene | Mask_Object | Mask_RenderToTexture);
        return result;
    }

    WorldFrames renderSheetLegs(Device& value, float gap, bool blended)
    {
        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeSheetFixture(scene, gap, blended);
        WorldAtlas atlas = makeWorldAtlas(value);
        WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        dropWorldAtlas(value, atlas);
        return frames;
    }

    /// The most light the map takes along a row.
    float worstSheetLoss(const WorldFrames& frames, float y)
    {
        float worst = 0.f;
        // One pixel apart, crossing every texel row.
        for (int step = 0; step <= 64; ++step)
        {
            const float x = 16.f + 0.375f * static_cast<float>(step);
            worst = std::max(worst, floorShade(frames.mLit, x, y) - floorShade(frames.mMapped, x, y));
        }
        return worst;
    }

    TEST_F(MWRenderGpuSceneVk, lights_a_blended_sheet_through_its_twin)
    {
        Device& value = shared();

        // Two texels of depth slope, then the waterfall's gap.
        for (const float gap : { 1.f, 2.6f })
        {
            SCOPED_TRACE(gap);
            const WorldFrames sheet = renderSheetLegs(value, gap, true);
            ASSERT_EQ(sheet.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
            EXPECT_GT(floorShade(sheet.mLit, 28.f, 24.f), floorShade(sheet.mUnlit, 28.f, 24.f) + 0.15f);
            EXPECT_LT(worstSheetLoss(sheet, 24.f), 0.02f);
            EXPECT_LT(worstSheetLoss(sheet, 32.f), 0.02f);
            // The slab still shades the sheet.
            expectFloorDark(sheet, 10.f, 0.f);
            expectFloorDark(sheet, 30.f, 0.f);
        }
        // An opaque floor keeps the layer's shadow.
        const WorldFrames solid = renderSheetLegs(value, 2.6f, false);
        ASSERT_EQ(solid.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        expectFloorDark(solid, 20.f, 24.f);
        expectFloorDark(solid, 32.f, 32.f);
    }

    // Vertex-lit flames shadow per corner, so their floors split.
    constexpr unsigned int sFlameCells = 32;

    osg::ref_ptr<osg::StateSet> makeFlameState(
        Scene& scene, bool perPixel, float emission, float reflection, bool clamped = false)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["forcePPL"] = perPixel ? "1" : "0";
        object.mDefines["particle"] = "1";
        object.mDefines["particlePointLighting"] = "1";
        object.mDefines["simpleLighting"] = "0";
        object.mDefines["clamp"] = clamped ? "1" : "0";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setAmbient({ reflection, reflection, reflection, 1.f });
        material->setDiffuse({ reflection, reflection, reflection, 1.f });
        material->setEmission({ emission, emission, emission, 1.f });
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        // Gray texels keep the flame below readback clipping.
        state->setTextureAttributeAndModes(0, makeTexture(makePixels(1, 1, GL_RGBA, { 64, 64, 64, 255 })));
        state->addUniform(new osg::Uniform("diffuseMap", 0));
        return state;
    }

    /// Draws the view's scene under an effect root.
    void addEffectRoot(osg::Group& root, osg::Node& shared, osgUtil::SceneView& view)
    {
        osg::ref_ptr<osg::Group> effect = new osg::Group;
        effect->setNodeMask(Mask_Effect);
        effect->addChild(&shared);
        root.replaceChild(&shared, effect);
        view.setCullMask(view.getCullMask() | Mask_Effect);
    }

    /// A flame floor's shade, lit and under the cube's shadow.
    std::array<float, 2> mappedFlame(
        Device& value, bool perPixel, bool effect, unsigned int cells, float emission, float reflection)
    {
        CasterScene scene(value, shadowDefines(1));
        const osg::ref_ptr<osg::StateSet> receiver = makeFlameState(scene, perPixel, emission, reflection);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true, nullptr, receiver, cells);
        if (effect)
            addEffectRoot(*fixture.mRoot, *scene.mScene->getNode(), *fixture.mView);
        cullWorldFrames(scene, fixture, 2);
        WorldAtlas atlas = makeWorldAtlas(value);
        WorldLeg leg;
        leg.mMasks = worldMasks(fixture.mRecord, false);
        leg.mMapped = 0;
        const ShadowRender lit = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        leg.mMasks = worldMasks(fixture.mRecord, true);
        leg.mMapped = 1;
        const ShadowRender shadowed = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        dropWorldAtlas(value, atlas);
        const std::size_t size = std::size_t{ sWorldWidth } * sWorldWidth * 4;
        EXPECT_EQ(lit.mPixels.size(), size);
        EXPECT_EQ(shadowed.mPixels.size(), size);
        if (lit.mPixels.size() != size || shadowed.mPixels.size() != size)
            return {};
        return { floorShade(lit, 10.f, 0.f), floorShade(shadowed, 10.f, 0.f) };
    }

    TEST_F(MWRenderGpuSceneVk, preserves_reached_emission)
    {
        Device& value = shared();

        constexpr float emitted = 64.f / 255.f;
        for (const bool perPixel : { false, true })
        {
            SCOPED_TRACE(perPixel);
            std::array<std::array<float, 2>, 3> shades{};
            for (std::size_t material = 0; material < shades.size(); ++material)
            {
                CasterScene scene(value, shadowDefines(1));
                const osg::ref_ptr<osg::StateSet> receiver
                    = makeFlameState(scene, perPixel, material == 0 ? 0.f : 1.f, material == 2 ? 0.f : 1.f);
                PeelFixture fixture = makeDropFixture(scene, receiver, perPixel ? 1 : sFlameCells);
                if (!perPixel)
                    addEffectRoot(*fixture.mRoot, *scene.mScene->getNode(), *fixture.mView);
                cullFrame(*fixture.mRoot, *fixture.mView, 0);
                cullFrame(*fixture.mRoot, *fixture.mView, 1);
                scene.mScene->sealFrame(1);
                SlotAtlas atlas = makeSlotAtlas(value);
                const ShadowRender frame = renderDropFrame(value, scene, fixture, atlas, sPeelMargin);
                ASSERT_EQ(frame.mPixels.size(), sDropWidth * sDropWidth * 4);
                for (std::size_t sample = 0; sample < shades[material].size(); ++sample)
                {
                    const float x = sample == 0 ? -30.f : -10.f;
                    shades[material][sample] = shade(frame, (x + sShadowExtent) / (2.f * sShadowExtent),
                        (sShadowExtent + 28.f) / (2.f * sShadowExtent));
                }
                dropSlotAtlas(value, atlas);
            }
            EXPECT_GT(shades[0][0] - shades[0][1], 0.1f);
            for (std::size_t sample = 0; sample < shades[0].size(); ++sample)
            {
                SCOPED_TRACE(sample);
                EXPECT_NEAR(shades[2][sample], emitted, 2.f / 255.f);
                EXPECT_NEAR(shades[1][sample] - shades[0][sample], emitted, 2.f / 255.f);
                EXPECT_GE(shades[1][sample], emitted - 2.f / 255.f);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, volume_particles_skip_slots)
    {
        Device& value = shared();

        for (const bool perPixel : { false, true })
        {
            SCOPED_TRACE(perPixel);
            std::array<std::array<float, 2>, 2> shades{};
            for (std::size_t volume = 0; volume < shades.size(); ++volume)
            {
                Shader::ShaderManager::DefineMap defines = shadowDefines(1);
                defines["sunVolume"] = volume == 0 ? "0" : "1";
                CasterScene scene(value, defines);
                const osg::ref_ptr<osg::StateSet> receiver = makeFlameState(scene, perPixel, 0.f, 1.f);
                PeelFixture fixture = makeDropFixture(scene, receiver, perPixel ? 1 : sFlameCells);
                cullFrame(*fixture.mRoot, *fixture.mView, 0);
                cullFrame(*fixture.mRoot, *fixture.mView, 1);
                scene.mScene->sealFrame(1);
                SlotAtlas atlas = makeSlotAtlas(value);
                const ShadowRender frame = renderDropFrame(value, scene, fixture, atlas, sPeelMargin);
                ASSERT_EQ(frame.mPixels.size(), sDropWidth * sDropWidth * 4);
                for (std::size_t sample = 0; sample < shades[volume].size(); ++sample)
                {
                    const float x = sample == 0 ? -30.f : -10.f;
                    shades[volume][sample] = shade(frame, (x + sShadowExtent) / (2.f * sShadowExtent),
                        (sShadowExtent + 28.f) / (2.f * sShadowExtent));
                }
                dropSlotAtlas(value, atlas);
            }
            // With the volume, the actor's slot leaves flames lit.
            EXPECT_NEAR(shades[1][0], shades[0][0], 2.f / 255.f);
            EXPECT_GT(shades[1][1] - shades[0][1], 0.1f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_clamped_emission)
    {
        Device& value = shared();

        for (const bool perPixel : { false, true })
        {
            for (const float emission : { 1.f, 2.f })
            {
                SCOPED_TRACE(perPixel);
                SCOPED_TRACE(emission);
                CasterScene scene(value, shadowDefines(1));
                const osg::ref_ptr<osg::StateSet> receiver = makeFlameState(scene, perPixel, emission, 1.f, true);
                PeelFixture fixture = makeDropFixture(scene, receiver);
                cullFrame(*fixture.mRoot, *fixture.mView, 0);
                cullFrame(*fixture.mRoot, *fixture.mView, 1);
                scene.mScene->sealFrame(1);
                SlotAtlas atlas = makeSlotAtlas(value);
                const ShadowRender frame = renderDropFrame(value, scene, fixture, atlas, sPeelMargin);
                ASSERT_EQ(frame.mPixels.size(), sDropWidth * sDropWidth * 4);
                for (const float x : { -30.f, -10.f })
                {
                    const float actual = shade(frame, (x + sShadowExtent) / (2.f * sShadowExtent),
                        (sShadowExtent + 28.f) / (2.f * sShadowExtent));
                    // Available emission stops at the existing white clamp.
                    EXPECT_NEAR(actual, 64.f / 255.f, 2.f / 255.f) << x;
                }
                dropSlotAtlas(value, atlas);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_mapped_emission)
    {
        Device& value = shared();

        constexpr float emitted = 64.f / 255.f;
        // Effect corners, a vertex-lit object, a per-pixel flame.
        for (const auto& [perPixel, effect, cells] :
            { std::tuple{ false, true, sFlameCells }, std::tuple{ false, false, 1u }, std::tuple{ true, false, 1u } })
        {
            SCOPED_TRACE(perPixel);
            SCOPED_TRACE(effect);
            std::array<std::array<float, 2>, 3> shades{};
            for (std::size_t material = 0; material < shades.size(); ++material)
                shades[material]
                    = mappedFlame(value, perPixel, effect, cells, material == 0 ? 0.f : 1.f, material == 2 ? 0.f : 1.f);
            EXPECT_GT(shades[0][0] - shades[0][1], 0.05f);
            for (std::size_t sample = 0; sample < shades[0].size(); ++sample)
            {
                SCOPED_TRACE(sample);
                EXPECT_NEAR(shades[2][sample], emitted, 2.f / 255.f);
                EXPECT_NEAR(shades[1][sample] - shades[0][sample], emitted, 2.f / 255.f);
                EXPECT_GE(shades[1][sample], emitted - 2.f / 255.f);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, shades_effect_particles_per_corner)
    {
        Device& value = shared();

        // One quad: its corners stay outside the cube's shadow.
        const std::array<float, 2> object = mappedFlame(value, false, false, 1, 0.f, 1.f);
        const std::array<float, 2> effect = mappedFlame(value, false, true, 1, 0.f, 1.f);
        EXPECT_GT(object[0] - object[1], 0.05f);
        EXPECT_NEAR(effect[0], object[0], 2.f / 255.f);
        EXPECT_NEAR(effect[1], effect[0], 2.f / 255.f);
    }

    TEST_F(MWRenderGpuSceneVk, prepares_both_particle_shadow_pipelines)
    {
        Device& value = shared();
        Scene scene(value, shadowDefines(1));
        const osg::ref_ptr<osg::StateSet> state = makeFlameState(scene, false, 0.f, 1.f);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
        state->setRenderBinDetails(10, "DepthSortedBin");
        GpuSceneVkFixture::Bucket bucket;
        bucket.mStateSet = state;
        bucket.mProgram = static_cast<const osg::Program*>(state->getAttribute(osg::StateAttribute::PROGRAM));
        ASSERT_NE(bucket.mProgram, nullptr);
        bucket.mBin = 10;
        bucket.mOrder = GpuSceneVkFixture::BinOrder::Depth;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mFirstPersonSamples = VK_SAMPLE_COUNT_4_BIT;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        std::vector<GpuSceneVkFixture::Device::RangeKey> keys;
        ASSERT_TRUE(device.materialKeys(*scene.mScene, bucket, profile, VK_FORMAT_D32_SFLOAT, false, false, {}, keys));
        Clockwork::DrawPass main;
        main.mPhase = Clockwork::DrawPhase::BeforeResolve;
        main.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        main.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        main.mSamples = VK_SAMPLE_COUNT_4_BIT;
        main.mLocalCount = 1;
        GpuSceneVkFixture::Range range;
        range.mStateSet = state.get();
        range.mProgram = bucket.mProgram.get();
        range.mSource = GpuSceneVkFixture::DrawSource::Mutable;
        // Lua may show any particle model as an effect.
        for (const bool effect : { false, true })
        {
            SCOPED_TRACE(effect);
            range.mEffect = effect;
            GpuSceneVkFixture::Device::RangeKey drawn;
            ASSERT_EQ(device.rangeKey(*scene.mScene, main, range, nullptr, false, 0, drawn),
                GpuSceneVkFixture::Device::RangeVerdict::Draw);
            EXPECT_EQ(drawn.mKey.mParticleCorners, effect);
            EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [&](const GpuSceneVkFixture::Device::RangeKey& key) {
                return key.mKey == drawn.mKey && key.mProgram == drawn.mProgram;
            }));
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_unlit_particle_colours)
    {
        Device& value = shared();

        for (const bool simple : { false, true })
        {
            CasterScene scene(value, shadowDefines(1));
            TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
            object.mDefines["diffuseMap"] = "0";
            object.mDefines["forcePPL"] = "0";
            object.mDefines["particle"] = "1";
            object.mDefines["particlePointLighting"] = simple ? "1" : "0";
            object.mDefines["simpleLighting"] = simple ? "1" : "0";
            osg::ref_ptr<osg::Program> program
                = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
            ASSERT_NE(program, nullptr);
            WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true, program);
            cullWorldFrames(scene, fixture, 3);
            WorldAtlas atlas = makeWorldAtlas(value);
            WorldLeg leg;
            leg.mColour = osg::Vec4f(0.f, 1.f, 1.f, 1.f);
            leg.mMasks = worldMasks(fixture.mRecord, false);
            leg.mMapped = 0;
            leg.mLit = false;
            const ShadowRender unlit = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
            leg.mLit = true;
            const ShadowRender lit = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
            leg.mMasks = worldMasks(fixture.mRecord, true);
            leg.mMapped = 1;
            const ShadowRender shadowed = renderWorldFrame(value, scene, fixture, atlas, leg, 3);
            for (const float x : { 10.f, 30.f })
            {
                const std::size_t column
                    = static_cast<std::size_t>((x + sWorldExtent) * sWorldWidth / (2.f * sWorldExtent));
                const std::size_t index = (std::size_t{ sWorldWidth } / 2 * sWorldWidth + column) * 4;
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const int base = std::to_integer<int>(unlit.mPixels[index + channel]);
                    EXPECT_NEAR(base, 51, 2) << simple << ',' << x << ',' << channel;
                    EXPECT_NEAR(std::to_integer<int>(lit.mPixels[index + channel]), base, 2);
                    EXPECT_NEAR(std::to_integer<int>(shadowed.mPixels[index + channel]), base, 2)
                        << simple << ',' << x << ',' << channel;
                }
            }
            dropWorldAtlas(value, atlas);
        }
    }

    TEST_F(MWRenderGpuSceneVk, lights_the_floor_without_a_record)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        cullWorldFrames(scene, fixture, 2);

        WorldAtlas atlas = makeWorldAtlas(value);
        WorldLeg idle;
        // A light past the count has none.
        idle.mMasks = worldMasks(fixture.mRecord, false);
        idle.mMapped = 0;
        const ShadowRender today = renderWorldFrame(value, scene, fixture, atlas, idle, 1);
        WorldLeg beyond = idle;
        // Another light holds a map.
        beyond.mMapped = 1;
        const ShadowRender rendered = renderWorldFrame(value, scene, fixture, atlas, beyond, 2);
        ASSERT_EQ(rendered.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        for (const osg::Vec2f& point : { osg::Vec2f(10.f, 0.f), osg::Vec2f(30.f, 0.f), osg::Vec2f(10.f, 20.f) })
            EXPECT_NEAR(floorShade(rendered, point.x(), point.y()), floorShade(today, point.x(), point.y()), 0.01f)
                << point.x() << ',' << point.y();
        dropWorldAtlas(value, atlas);
    }

    /// Unlit, both lights open, the cube's light mapped.
    WorldFrames renderPairLegs(Device& value, const std::string& strength)
    {
        Shader::ShaderManager::DefineMap defines = shadowDefines(1);
        defines["localShadowStrength"] = strength == "0" ? "0" : "1";
        defines["localShadowStrengthValue"] = strength;
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        WorldAtlas atlas = makeWorldAtlas(value);
        cullWorldFrames(scene, fixture, 3);
        WorldFrames result;
        WorldLeg leg;
        leg.mSecond = true;
        leg.mMasks = worldMasks(fixture.mRecord, false);
        leg.mMapped = 0;
        leg.mLit = false;
        result.mUnlit = renderWorldFrame(value, scene, fixture, atlas, leg, 1);
        leg.mLit = true;
        result.mLit = renderWorldFrame(value, scene, fixture, atlas, leg, 2);
        leg.mMasks = worldMasks(fixture.mRecord, true);
        leg.mMapped = 1;
        result.mMapped = renderWorldFrame(value, scene, fixture, atlas, leg, 3);
        dropWorldAtlas(value, atlas);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, darkens_unmapped_light_by_the_shadowed_share)
    {
        Device& value = shared();

        const WorldFrames off = renderPairLegs(value, "0");
        const WorldFrames full = renderPairLegs(value, "1.0");
        ASSERT_EQ(full.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);

        // Behind the slab the mapped light is gone.
        for (const osg::Vec2f& point : { osg::Vec2f(10.f, 0.f), osg::Vec2f(30.f, 0.f) })
        {
            const float shadowed = floorShade(off.mMapped, point.x(), point.y());
            const float mapped = floorShade(off.mLit, point.x(), point.y()) - shadowed;
            const float unmapped = shadowed - floorShade(off.mUnlit, point.x(), point.y());
            ASSERT_GT(mapped, 0.1f) << point.x();
            ASSERT_GT(unmapped, 0.05f) << point.x();
            // The other light loses the share the shadow took.
            const float expected = shadowed - unmapped * mapped / (mapped + unmapped);
            EXPECT_NEAR(floorShade(full.mMapped, point.x(), point.y()), expected, 0.02f) << point.x();
        }
        // Lit floor and open lights keep their light.
        for (const osg::Vec2f& point : { osg::Vec2f(10.f, 20.f), osg::Vec2f(-20.f, 0.f), osg::Vec2f(30.f, 0.f) })
            EXPECT_NEAR(floorShade(full.mLit, point.x(), point.y()), floorShade(off.mLit, point.x(), point.y()), 0.01f)
                << point.x() << ',' << point.y();
        for (const osg::Vec2f& point : { osg::Vec2f(10.f, 20.f), osg::Vec2f(-20.f, 0.f) })
            EXPECT_NEAR(
                floorShade(full.mMapped, point.x(), point.y()), floorShade(off.mMapped, point.x(), point.y()), 0.01f)
                << point.x() << ',' << point.y();
    }

    /// One chunk of a quad, resident.
    osg::ref_ptr<osg::Node> makeCasterChunk(Scene& scene, osg::Program& program, float height, bool fixture)
    {
        osg::ref_ptr<osg::Group> node = makeShadowQuad(program, height, 8.f, nullptr, Mask_Object);
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*node, ~0u, false);
        if (tmpl == nullptr)
            return nullptr;
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*tmpl, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        EXPECT_EQ(instances.size(), 1u);
        osg::ref_ptr<osg::Node> chunk
            = scene.mScene->createChunk(std::move(instances), osg::BoundingSphere(osg::Vec3f(0.f, 0.f, height), 8.f),
                false, GpuProducer::Animation, Mask_Object, fixture);
        if (chunk != nullptr)
            scene.mScene->addResident(*chunk);
        return chunk;
    }

    TEST_F(MWRenderGpuSceneVk, skips_a_light_fixture_as_a_caster)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Node> prop = makeCasterChunk(scene, *program, 4.f, false);
        ASSERT_NE(prop, nullptr);
        std::vector<osg::BoundingSphere> bounds;
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(), 64.f), bounds);
        ASSERT_EQ(bounds.size(), 1u);
        EXPECT_NEAR(bounds[0].center().z(), 4.f, 0.001f);

        osg::ref_ptr<osg::Node> lamp = makeCasterChunk(scene, *program, 20.f, true);
        ASSERT_NE(lamp, nullptr);
        bounds.clear();
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(), 64.f), bounds);
        ASSERT_EQ(bounds.size(), 1u);
        EXPECT_NEAR(bounds[0].center().z(), 4.f, 0.001f);
    }

    /// A sign chunk that swings about its pivot.
    struct SignFixture
    {
        std::unique_ptr<const GpuTemplate> mTemplate;
        osg::ref_ptr<osg::Node> mChunk;
        osg::Vec3f mPivot;
    };

    std::vector<GpuSceneVkFixture::SceneInstance> signInstances(Scene& scene, const SignFixture& sign, float angle)
    {
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        const osg::Matrixd pose
            = osg::Matrixd::rotate(angle, osg::Vec3d(1., 0., 0.)) * osg::Matrixd::translate(sign.mPivot);
        scene.mScene->appendInstances(*sign.mTemplate, pose, 1.f, { 0.f, 1000.f }, false, instances);
        return instances;
    }

    SignFixture makeSign(Scene& scene, osg::Program& program, const osg::Vec3f& pivot)
    {
        SignFixture result;
        result.mPivot = pivot;
        osg::ref_ptr<osg::Group> node = makeShadowQuad(program, 0.f, 8.f, nullptr, Mask_Object);
        result.mTemplate = scene.mScene->extract(*node, ~0u, false);
        if (result.mTemplate == nullptr)
            return result;
        result.mChunk = scene.mScene->createChunk(signInstances(scene, result, 0.f), osg::BoundingSphere(pivot, 12.f),
            false, GpuProducer::Animation, Mask_Object, false);
        if (result.mChunk != nullptr)
            scene.mScene->addResident(*result.mChunk);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, reports_caster_motion)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        SignFixture sign = makeSign(scene, *program, osg::Vec3f(100.f, 0.f, 50.f));
        ASSERT_NE(sign.mChunk, nullptr);
        std::vector<SceneUtil::CasterChange> changes;
        unsigned int revision = scene.mScene->casterChanges(0, changes);
        // One update, one change.
        const auto move = [&](float angle, const osg::Vec3f& pivot) {
            sign.mPivot = pivot;
            EXPECT_TRUE(scene.mScene->updateChunk(
                *sign.mChunk, signInstances(scene, sign, angle), osg::BoundingSphere(pivot, 12.f)));
            changes.clear();
            revision = scene.mScene->casterChanges(revision, changes);
            EXPECT_EQ(changes.size(), 1u);
            return changes.empty() ? SceneUtil::CasterChange{} : changes.back();
        };
        // The first move has nothing to measure from.
        EXPECT_FALSE(std::isfinite(move(0.f, sign.mPivot).mMotion));
        EXPECT_FLOAT_EQ(move(0.f, sign.mPivot).mMotion, 0.f);
        // Swinging 0.1 radians moves its edge furthest.
        const SceneUtil::CasterChange swing = move(0.1f, sign.mPivot);
        EXPECT_NEAR(swing.mMotion, 16.f * std::sin(0.05f), 1e-3f);
        // A slide moves every corner alike.
        const SceneUtil::CasterChange slide = move(0.1f, sign.mPivot + osg::Vec3f(3.f, 0.f, 0.f));
        EXPECT_NEAR(slide.mMotion, 3.f, 1e-3f);
        // One sphere holds both places.
        EXPECT_NEAR(slide.mBounds.center().x(), swing.mBounds.center().x() + 1.5f, 1e-3f);
        EXPECT_NEAR(slide.mBounds.radius(), swing.mBounds.radius() + 1.5f, 1e-3f);
    }

    TEST_F(MWRenderGpuSceneVk, fills_beside_a_mover)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // The nearer lantern, a sign at its corner.
        const osg::Vec3f lantern(400.f, 0.f, 30.f);
        SignFixture sign = makeSign(scene, *program, lantern + osg::Vec3f(25.f, 25.f, 25.f));
        ASSERT_NE(sign.mChunk, nullptr);

        osg::ref_ptr<SceneUtil::LightManager> lights = new SceneUtil::LightManager(SceneUtil::LightSettings{}, nullptr);
        lights->update(0);
        SceneUtil::WorldShadowManager shadows(*lights, Mask_Static);
        shadows.configure({ .mEnabled = true, .mLights = 2, .mMapSize = static_cast<int>(sWorldFaceWidth) });
        shadows.prepare(true, lantern);
        shadows.setCasterScene(new osg::Group);
        const std::vector<osg::BoundingSphere> floor = worldCasters();
        shadows.setCasterProbe([&](const osg::BoundingSphere& sphere, std::vector<osg::BoundingSphere>& out) {
            scene.mScene->casterBounds(sphere, out);
            out.insert(out.end(), floor.begin(), floor.end());
        });
        shadows.setChangeProbe([&](unsigned int since, auto& out) { return scene.mScene->casterChanges(since, out); });
        std::vector<osg::ref_ptr<SceneUtil::LightSource>> sources;
        for (int index = 0; index < 2; ++index)
        {
            sources.push_back(new SceneUtil::LightSource);
            sources.back()->setLight(SceneUtil::Light{});
            sources.back()->setRadius(sWorldRadius);
            for (unsigned int frame = 0; frame < 2; ++frame)
                sources.back()->getLight(frame)->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        }
        const osg::ref_ptr<osg::StateSet> casting = new osg::StateSet;
        const osg::ref_ptr<osg::StateSet> bin = new osg::StateSet;
        for (unsigned int frame = 1; frame <= 16; ++frame)
        {
            // The sign swings every frame.
            const float angle = (frame % 2 == 0 ? 0.3f : -0.3f);
            ASSERT_TRUE(scene.mScene->updateChunk(
                *sign.mChunk, signInstances(scene, sign, angle), osg::BoundingSphere(sign.mPivot, 12.f)));
            lights->update(frame);
            lights->addLight(sources[0], osg::Matrixf::translate(lantern), frame);
            lights->addLight(sources[1], osg::Matrixf::translate(worldLight()), frame);
            shadows.update(frame, frame * 0.1);
            const osg::ref_ptr<osgUtil::CullVisitor> cull = new osgUtil::CullVisitor;
            cull->setTraversalNumber(frame);
            cull->setStateGraph(new osgUtil::StateGraph);
            cull->setRenderStage(new osgUtil::RenderStage);
            shadows.cullFaces(*cull, *casting, *bin);
        }

        // The far lantern's cube, as the fixture's atlas holds it.
        const auto& status = shadows.getStatus();
        const auto held = std::find_if(status.begin(), status.end(),
            [&](const SceneUtil::WorldShadowManager::Status& entry) { return entry.mLight == sources[1]->getId(); });
        ASSERT_NE(held, status.end());
        SceneUtil::WorldShadowManager::Record record
            = shadows.getRecords()[static_cast<std::size_t>(held - status.begin())];
        EXPECT_FLOAT_EQ(record.mWeight, 1.f);
        record.mLayer = 0;

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, record, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The far cube still holds the pillar's shadow.
        expectFloorDark(frames, 10.f, 0.f);
        expectFloorDark(frames, 30.f, 0.f);
        expectFloorLit(frames, 10.f, 20.f);
        dropWorldAtlas(value, atlas);
    }

    /// Glass round the light, a plate, a floor pipe.
    struct LampFixture
    {
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<SceneUtil::LightSource> mLight = new SceneUtil::LightSource;
        const osg::Drawable* mPipe = nullptr;
    };

    LampFixture makeLamp(osg::Program& program)
    {
        LampFixture result;
        osg::ref_ptr<osg::MatrixTransform> flame = new osg::MatrixTransform(osg::Matrix::translate(worldLight()));
        flame->addChild(result.mLight);
        result.mRoot->addChild(flame);
        const auto add = [&](const osg::Vec3f& corner, const osg::Vec3f& across, const osg::Vec3f& along, bool glass) {
            osg::ref_ptr<osg::Group> node = makeQuadNode(program, corner, across, along, nullptr, Mask_Static);
            osg::Node* quad = node->getChild(0);
            if (glass)
                quad->getStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            result.mRoot->addChild(node);
            return quad->asDrawable();
        };
        constexpr float half = 6.f;
        const osg::Vec3f low = worldLight() - osg::Vec3f(half, half, half);
        const osg::Vec3f x(2.f * half, 0.f, 0.f);
        const osg::Vec3f y(0.f, 2.f * half, 0.f);
        const osg::Vec3f z(0.f, 0.f, 2.f * half);
        for (const osg::Vec3f& step : { osg::Vec3f(), x })
            add(low + step, y, z, true);
        for (const osg::Vec3f& step : { osg::Vec3f(), y })
            add(low + step, x, z, true);
        for (const osg::Vec3f& step : { osg::Vec3f(), z })
            add(low + step, x, y, true);
        // Inside the glass, right under the flame.
        add(worldLight() + osg::Vec3f(-2.f, -2.f, -4.f), osg::Vec3f(4.f, 0.f, 0.f), osg::Vec3f(0.f, 4.f, 0.f), false);
        result.mPipe = add(osg::Vec3f(-16.f, -3.f, 0.f), osg::Vec3f(0.f, 6.f, 0.f), osg::Vec3f(0.f, 0.f, 24.f), false);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, casts_a_lamp_pipe)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        LampFixture lamp = makeLamp(*program);
        const std::vector<const osg::Drawable*> reach = SceneUtil::findFixtureReach(*lamp.mRoot, *lamp.mLight);
        ASSERT_EQ(reach, std::vector<const osg::Drawable*>{ lamp.mPipe });

        // The model splits as the animation splits it.
        const std::unique_ptr<const GpuTemplate> whole = scene.mScene->extract(*lamp.mRoot, ~0u, false);
        ASSERT_NE(whole, nullptr);
        GpuTemplate housing;
        GpuTemplate pipe;
        for (const GpuGeometry& geometry : whole->mGeometries)
            (std::find(reach.begin(), reach.end(), geometry.mDrawable) != reach.end() ? pipe : housing)
                .mGeometries.push_back(geometry);
        std::vector<osg::ref_ptr<osg::Node>> chunks;
        for (const auto& [parts, fixtureChunk] : { std::pair(&housing, true), std::pair(&pipe, false) })
        {
            if (parts->mGeometries.empty())
                continue;
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(*parts, osg::Matrixd(), 1.f, { 0.f, 1000.f }, false, instances);
            chunks.push_back(scene.mScene->createChunk(std::move(instances), osg::BoundingSphere(worldLight(), 40.f),
                false, GpuProducer::Animation, Mask_Static, fixtureChunk));
            ASSERT_NE(chunks.back(), nullptr);
            scene.mScene->addResident(*chunks.back());
        }

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The pipe's shadow starts at its foot, keeping the ambient.
        expectFloorDark(frames, -15.f, 0.f);
        expectFloorDark(frames, -8.f, 0.f);
        expectFloorDark(frames, 10.f, 0.f);
        expectFloorLit(frames, -8.f, 10.f);
        // Neither glass nor plate shades the floor.
        expectFloorLit(frames, -20.f, 0.f);
        expectFloorLit(frames, -30.f, 12.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, casts_from_paged_chunks)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A shelf under the light, as object paging builds it.
        osg::ref_ptr<osg::Group> shelf = makeQuadNode(*program, osg::Vec3f(-10.f, -6.f, 10.f),
            osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 12.f, 0.f), nullptr, Mask_Static);
        const std::unique_ptr<const GpuTemplate> parts = scene.mScene->extract(*shelf, ~0u, false);
        ASSERT_NE(parts, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*parts, osg::Matrixd(), 1.f, { 0.f, 1000.f }, false, instances);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(std::move(instances),
            osg::BoundingSphere(osg::Vec3f(0.f, 0.f, 10.f), 12.f), true, GpuProducer::Paged, Mask_Static | Mask_Object);
        ASSERT_NE(chunk, nullptr);
        scene.mScene->addResident(*chunk);

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The main view skips it, so the floor below shows.
        expectFloorDark(frames, 5.f, 0.f);
        expectFloorDark(frames, 20.f, 0.f);
        expectFloorDark(frames, 24.f, 0.f);
        expectFloorLit(frames, 20.f, 14.f);
        expectFloorLit(frames, -20.f, 0.f);
        dropWorldAtlas(value, atlas);
    }
    TEST_F(MWRenderGpuSceneVk, casts_from_animated_objects)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A shelf under the light, outside the resident list.
        osg::ref_ptr<osg::Group> shelf = makeQuadNode(*program, osg::Vec3f(-10.f, -6.f, 10.f),
            osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 12.f, 0.f), nullptr, Mask_Static);
        scene.mScene->capture(*shelf, GpuProducer::Animation, Mask_Static);
        scene.mScene->setDynamicCaster(*shelf, true);
        for (unsigned int frame = 0; frame < GpuScene::sCasterHold; ++frame)
            scene.mScene->pollDynamicCasters();

        WorldAtlas atlas = makeWorldAtlas(value);
        const WorldFrames frames = renderWorldLegs(value, scene, fixture, atlas, fixture.mRecord, sWorldAll);
        ASSERT_EQ(frames.mMapped.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        // The main view skips it, so the floor below shows.
        expectFloorDark(frames, 5.f, 0.f);
        expectFloorDark(frames, 20.f, 0.f);
        expectFloorDark(frames, 24.f, 0.f);
        expectFloorLit(frames, 20.f, 14.f);
        expectFloorLit(frames, -20.f, 0.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, casts_initial_object_pose)
    {
        Device& value = shared();
        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = addWorldCameras(scene, worldCasters());
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        constexpr float distance = 16.f;
        osg::ref_ptr<osg::Group> house = new osg::Group;
        house->addChild(makeQuadNode(*program, worldLight() + osg::Vec3f(-40.f, distance, -40.f),
            osg::Vec3f(80.f, 0.f, 0.f), osg::Vec3f(0.f, 0.f, 80.f), nullptr, Mask_Static));
        osg::ref_ptr<osg::Switch> windows = new osg::Switch;
        windows->setName(Constants::NightDayLabel);
        for (unsigned int index = 0; index < 2; ++index)
        {
            osg::ref_ptr<osg::Group> window
                = makeQuadNode(*program, worldLight() + osg::Vec3f(30.f, distance - 1.f, -2.f),
                    osg::Vec3f(4.f, 0.f, 0.f), osg::Vec3f(0.f, 0.f, 4.f), nullptr, Mask_Static);
            window->addUpdateCallback(new TestTransparencyUpdater(1.f, 1.f));
            windows->addChild(window, index == 0);
        }
        house->addChild(windows);
        EXPECT_TRUE(hasGeometryUpdaters(*house));
        osg::ref_ptr<osg::MatrixTransform> insert = new osg::MatrixTransform;
        insert->addChild(house);
        scene.mScene->capture(*insert, GpuProducer::Animation, Mask_Static);
        scene.mScene->setDynamicCaster(*insert, true);

        WorldAtlas atlas = makeWorldAtlas(value);
        unsigned int frame = 1;
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        const auto depth = [&](SceneUtil::FaceContent content) {
            for (const osg::ref_ptr<osg::Camera>& face : fixture.mFaces)
                face->setUserValue("clockworkWorldContent", static_cast<int>(content));
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            WorldLeg leg;
            leg.mMasks = worldMasks(fixture.mRecord, true);
            renderWorldFrame(value, scene, fixture, atlas, leg, frame);
            const auto pixels = readLevel(value, (frame++ + 1) % Vulkan::sFramesInFlight, atlas.mImage, 0,
                sWorldFaceWidth * sWorldFaceWidth * 4u, VK_IMAGE_ASPECT_DEPTH_BIT, 2);
            float stored = 1.f;
            std::memcpy(&stored,
                pixels.data() + (sWorldFaceWidth / 2 * sWorldFaceWidth + sWorldFaceWidth / 2) * sizeof(float),
                sizeof(stored));
            return stored;
        };
        const auto expectWall = [&](float stored, float major) {
            const osg::Vec3d point = osg::Vec3d(worldLight()) + osg::Vec3d(0., major, 0.);
            const osg::Vec3d projected
                = point * fixture.mFaces[2]->getViewMatrix() * fixture.mFaces[2]->getProjectionMatrix();
            EXPECT_NEAR(stored, (projected.z() + 1.) * 0.5, 0.0001);
            EXPECT_LT(stored, 0.99f);
        };
        // The first cube includes the newly registered wall.
        expectWall(depth(SceneUtil::FaceContent::Static), distance);
        for (unsigned int poll = 0; poll < GpuScene::sCasterHold; ++poll)
            scene.mScene->pollDynamicCasters();
        expectWall(depth(SceneUtil::FaceContent::Static), distance);
        windows->setSingleChildOn(1);
        scene.mScene->pollDynamicCasters();
        expectWall(depth(SceneUtil::FaceContent::All), distance);
        insert->setMatrix(osg::Matrix::translate(0.f, 8.f, 0.f));
        scene.mScene->pollDynamicCasters();
        expectWall(depth(SceneUtil::FaceContent::All), distance + 8.f);
        for (unsigned int poll = 0; poll < GpuScene::sCasterHold; ++poll)
            scene.mScene->pollDynamicCasters();
        expectWall(depth(SceneUtil::FaceContent::Static), distance + 8.f);
        scene.mScene->setDynamicCaster(*insert, false);
        EXPECT_FLOAT_EQ(depth(SceneUtil::FaceContent::All), 1.f);
        // Removing a fresh registration leaves no cached wall.
        scene.mScene->setDynamicCaster(*insert, true);
        scene.mScene->setDynamicCaster(*insert, false);
        EXPECT_FLOAT_EQ(depth(SceneUtil::FaceContent::All), 1.f);
        dropWorldAtlas(value, atlas);
    }

    /// A part that sways about a place each frame.
    struct Sway
    {
        osg::MatrixTransform* mPart = nullptr;
        osg::Vec3f mAt;
    };

    /// Culls with this face content, then draws three legs.
    WorldFrames renderWorldPhase(Device& value, Scene& scene, WorldFixture& fixture, const WorldAtlas& atlas,
        unsigned int first, SceneUtil::FaceContent content, bool load, const Sway& sway)
    {
        for (const osg::ref_ptr<osg::Camera>& face : fixture.mFaces)
            face->setUserValue("clockworkWorldContent", static_cast<int>(content));
        for (unsigned int frame = first - 1; frame <= first + 2; ++frame)
        {
            // Each frame's poll sees another pose.
            if (sway.mPart != nullptr)
                sway.mPart->setMatrix(
                    osg::Matrix::translate(sway.mAt + osg::Vec3f(0.f, 0.f, 0.01f * static_cast<float>(frame % 2))));
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            if (frame > 0)
                scene.mScene->sealFrame(frame);
        }
        WorldFrames result;
        WorldLeg leg;
        leg.mMasks = worldMasks(fixture.mRecord, false);
        leg.mMapped = 0;
        leg.mLit = false;
        leg.mLoad = load;
        result.mUnlit = renderWorldFrame(value, scene, fixture, atlas, leg, first);
        leg.mLit = true;
        result.mLit = renderWorldFrame(value, scene, fixture, atlas, leg, first + 1);
        leg.mMasks = worldMasks(fixture.mRecord, true);
        leg.mMapped = 1;
        result.mMapped = renderWorldFrame(value, scene, fixture, atlas, leg, first + 2);
        return result;
    }

    /// A banner beside the light, outside the resident list.
    osg::ref_ptr<osg::Group> addBanner(Scene& scene, osg::Program& program, osg::ref_ptr<osg::MatrixTransform>& part)
    {
        part = new osg::MatrixTransform;
        part->addChild(makeQuadNode(program, osg::Vec3f(-10.f, -26.f, 10.f), osg::Vec3f(20.f, 0.f, 0.f),
            osg::Vec3f(0.f, 12.f, 0.f), nullptr, Mask_Static));
        osg::ref_ptr<osg::Group> banner = new osg::Group;
        banner->addChild(part);
        scene.mScene->capture(*banner, GpuProducer::Animation, Mask_Static);
        scene.mScene->setDynamicCaster(*banner, true);
        return banner;
    }

    TEST_F(MWRenderGpuSceneVk, overlays_moving_casters_on_cached_depth)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A still shelf, as object paging builds it.
        osg::ref_ptr<osg::Group> shelf = makeQuadNode(*program, osg::Vec3f(-10.f, -6.f, 10.f),
            osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 12.f, 0.f), nullptr, Mask_Static);
        const std::unique_ptr<const GpuTemplate> parts = scene.mScene->extract(*shelf, ~0u, false);
        ASSERT_NE(parts, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*parts, osg::Matrixd(), 1.f, { 0.f, 1000.f }, false, instances);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(std::move(instances),
            osg::BoundingSphere(osg::Vec3f(0.f, 0.f, 10.f), 12.f), true, GpuProducer::Paged, Mask_Static | Mask_Object);
        ASSERT_NE(chunk, nullptr);
        scene.mScene->addResident(*chunk);
        // A banner that keeps moving.
        osg::ref_ptr<osg::MatrixTransform> part;
        osg::ref_ptr<osg::Group> banner = addBanner(scene, *program, part);
        scene.mScene->pollDynamicCasters();
        part->setMatrix(osg::Matrix::translate(0.f, 0.f, 0.01f));
        scene.mScene->pollDynamicCasters();
        std::vector<SceneUtil::MovingCaster> movers;
        std::vector<SceneUtil::WorldPart> moverParts;
        scene.mScene->moverBounds(movers, moverParts);
        ASSERT_EQ(movers.size(), 1u);
        const Sway sway{ part.get(), osg::Vec3f() };

        WorldAtlas atlas = makeWorldAtlas(value);
        // The bake holds the still shelf alone.
        const WorldFrames still
            = renderWorldPhase(value, scene, fixture, atlas, 1, SceneUtil::FaceContent::Static, false, sway);
        expectFloorDark(still, 20.f, 0.f);
        expectFloorLit(still, 20.f, -30.f);
        // The overlay adds the banner over that depth.
        const WorldFrames overlay
            = renderWorldPhase(value, scene, fixture, atlas, 5, SceneUtil::FaceContent::Movers, true, sway);
        expectFloorDark(overlay, 20.f, 0.f);
        expectFloorDark(overlay, 20.f, -30.f);
        // Drawn alone, the overlay holds the banner only.
        const WorldFrames alone
            = renderWorldPhase(value, scene, fixture, atlas, 9, SceneUtil::FaceContent::Movers, false, sway);
        expectFloorLit(alone, 20.f, 0.f);
        expectFloorDark(alone, 20.f, -30.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, overlays_movers_past_their_pose)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> part;
        osg::ref_ptr<osg::Group> banner = addBanner(scene, *program, part);
        scene.mScene->pollDynamicCasters();
        part->setMatrix(osg::Matrix::translate(0.f, 0.f, 0.01f));
        scene.mScene->pollDynamicCasters();
        // Three units over the floor.
        const Sway low{ part.get(), osg::Vec3f(0.f, 0.f, -7.f) };

        WorldAtlas atlas = makeWorldAtlas(value);
        // Drawn whole, it shades the floor.
        const WorldFrames whole
            = renderWorldPhase(value, scene, fixture, atlas, 1, SceneUtil::FaceContent::All, false, low);
        expectFloorDark(whole, 5.f, -22.f);
        // The overlay draws it past the floor.
        const WorldFrames overlay
            = renderWorldPhase(value, scene, fixture, atlas, 5, SceneUtil::FaceContent::Movers, false, low);
        expectFloorLit(overlay, 5.f, -22.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, moves_a_caster_without_a_stale_shadow)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> part;
        osg::ref_ptr<osg::Group> banner = addBanner(scene, *program, part);
        for (unsigned int frame = 0; frame < GpuScene::sCasterHold; ++frame)
            scene.mScene->pollDynamicCasters();

        WorldAtlas atlas = makeWorldAtlas(value);
        // Held still, it casts from the static depth.
        const WorldFrames before
            = renderWorldPhase(value, scene, fixture, atlas, 1, SceneUtil::FaceContent::Static, false, {});
        expectFloorDark(before, 20.f, -30.f);
        expectFloorLit(before, 20.f, 30.f);
        // A script moves it across the light.
        part->setMatrix(osg::Matrix::translate(0.f, 40.f, 0.f));
        scene.mScene->pollDynamicCasters();
        std::vector<SceneUtil::MovingCaster> movers;
        std::vector<SceneUtil::WorldPart> parts;
        scene.mScene->moverBounds(movers, parts);
        ASSERT_EQ(movers.size(), 1u);
        EXPECT_NEAR(movers[0].mBounds.center().y(), 20.f, 0.5f);
        // Until it holds still, it draws as a mover.
        const Sway sway{ part.get(), osg::Vec3f(0.f, 40.f, 0.f) };
        // The bake drops it; the overlay draws it moved.
        const WorldFrames bake
            = renderWorldPhase(value, scene, fixture, atlas, 5, SceneUtil::FaceContent::Static, false, sway);
        expectFloorLit(bake, 20.f, -30.f);
        expectFloorLit(bake, 20.f, 30.f);
        const WorldFrames after
            = renderWorldPhase(value, scene, fixture, atlas, 9, SceneUtil::FaceContent::Movers, true, sway);
        expectFloorLit(after, 20.f, -30.f);
        expectFloorDark(after, 20.f, 30.f);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, updates_animated_alpha)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, true);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture
            = makeTexture(makePixels(2, 1, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 0 }));
        osg::ref_ptr<osg::Group> sheet = makeQuadNode(*program, osg::Vec3f(-10.f, -6.f, 10.f),
            osg::Vec3f(20.f, 0.f, 0.f), osg::Vec3f(0.f, 12.f, 0.f), texture, Mask_Static);
        osg::StateSet& state = *sheet->getOrCreateStateSet();
        SceneUtil::setupTexMatForStateSet(state, 0, osg::Matrixf::translate(-1.f, 0.f, 0.f));
        state.addUniform(new osg::Uniform("alpha", 1.f));
        sheet->addUpdateCallback(new TestTransparencyUpdater(1.f, 1.f));
        scene.mScene->capture(*sheet, GpuProducer::Animation, Mask_Static);
        scene.mScene->setDynamicCaster(*sheet, true);
        for (unsigned int poll = 0; poll < GpuScene::sCasterHold; ++poll)
            scene.mScene->pollDynamicCasters();

        WorldAtlas atlas = makeWorldAtlas(value);
        unsigned int frame = 0;
        const auto draw = [&](SceneUtil::FaceContent content, bool mapped = true) {
            for (const osg::ref_ptr<osg::Camera>& face : fixture.mFaces)
                face->setUserValue("clockworkWorldContent", static_cast<int>(content));
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            WorldLeg leg;
            leg.mMasks = worldMasks(fixture.mRecord, mapped);
            leg.mMapped = mapped ? 1 : 0;
            return renderWorldFrame(value, scene, fixture, atlas, leg, frame++);
        };
        const ShadowRender lit = draw(SceneUtil::FaceContent::Static, false);
        const float reference = floorShade(lit, 20.f, 0.f);
        const ShadowRender before = draw(SceneUtil::FaceContent::Static);
        EXPECT_LT(floorShade(before, 20.f, 0.f), reference - 0.2f);

        const auto movers = [&] {
            scene.mScene->pollDynamicCasters();
            std::vector<SceneUtil::MovingCaster> bounds;
            std::vector<SceneUtil::WorldPart> parts;
            scene.mScene->moverBounds(bounds, parts);
            EXPECT_TRUE(parts.empty());
            return bounds.size();
        };
        // The geometry holds still while its alpha texels scroll.
        SceneUtil::setupTexMatForStateSet(state, 0, osg::Matrixf::translate(1.f, 0.f, 0.f));
        EXPECT_EQ(movers(), 1u);
        draw(SceneUtil::FaceContent::Static);
        const ShadowRender clear = draw(SceneUtil::FaceContent::Movers);
        EXPECT_NEAR(floorShade(clear, 20.f, 0.f), reference, 0.02f);
        SceneUtil::setupTexMatForStateSet(state, 0, osg::Matrixf::translate(-1.f, 0.f, 0.f));
        EXPECT_EQ(movers(), 1u);
        const ShadowRender covered = draw(SceneUtil::FaceContent::Movers);
        EXPECT_LT(floorShade(covered, 20.f, 0.f), reference - 0.2f);
        // NiAlphaController writes this uniform without moving the mesh.
        state.getUniform("alpha")->set(0.f);
        EXPECT_EQ(movers(), 1u);
        const ShadowRender transparent = draw(SceneUtil::FaceContent::Movers);
        EXPECT_NEAR(floorShade(transparent, 20.f, 0.f), reference, 0.02f);
        state.getUniform("alpha")->set(1.f);
        EXPECT_EQ(movers(), 1u);
        const ShadowRender opaque = draw(SceneUtil::FaceContent::Movers);
        EXPECT_LT(floorShade(opaque, 20.f, 0.f), reference - 0.2f);
        // Repeating equal values allows the static cache to settle.
        for (unsigned int poll = 0; poll < GpuScene::sCasterHold; ++poll)
        {
            SceneUtil::setupTexMatForStateSet(state, 0, osg::Matrixf::translate(-1.f, 0.f, 0.f));
            state.getUniform("alpha")->set(1.f);
            scene.mScene->pollDynamicCasters();
        }
        EXPECT_EQ(movers(), 0u);
        dropWorldAtlas(value, atlas);

        // Opaque casters keep cached depth while their UVs scroll.
        scene.mScene->setDynamicCaster(*sheet, false);
        sheet->getChild(0)->getStateSet()->removeAttribute(osg::StateAttribute::ALPHAFUNC);
        scene.mScene->setDynamicCaster(*sheet, true);
        for (unsigned int poll = 0; poll < GpuScene::sCasterHold; ++poll)
            scene.mScene->pollDynamicCasters();
        std::vector<SceneUtil::CasterChange> changes;
        const unsigned int revision = scene.mScene->casterChanges(0, changes);
        SceneUtil::setupTexMatForStateSet(state, 0, osg::Matrixf::translate(1.f, 0.f, 0.f));
        state.getUniform("alpha")->set(0.f);
        EXPECT_EQ(movers(), 0u);
        changes.clear();
        EXPECT_EQ(scene.mScene->casterChanges(revision, changes), revision);
        EXPECT_TRUE(changes.empty());
    }

    TEST_F(MWRenderGpuSceneVk, reports_animated_caster_changes)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> part = new osg::MatrixTransform;
        part->addChild(makeShadowQuad(*program, 4.f, 8.f, nullptr, Mask_Static));
        osg::ref_ptr<osg::Group> object = new osg::Group;
        object->addChild(part);
        std::vector<SceneUtil::CasterChange> changes;
        unsigned int revision = scene.mScene->casterChanges(0, changes);
        std::vector<osg::BoundingSphere> bounds;
        // Polls a number of frames, then reads the changes.
        const auto poll = [&](unsigned int frames) {
            for (unsigned int frame = 0; frame < frames; ++frame)
                scene.mScene->pollDynamicCasters();
            changes.clear();
            revision = scene.mScene->casterChanges(revision, changes);
            bounds.clear();
            scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(), 64.f), bounds);
        };

        // The initial pose casts before its first poll.
        scene.mScene->setDynamicCaster(*object, true);
        poll(0);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR(changes[0].mBounds.center().z(), 4.f, 0.001f);
        ASSERT_EQ(bounds.size(), 1u);
        EXPECT_NEAR(bounds[0].center().z(), 4.f, 0.001f);
        scene.mScene->setDynamicCaster(*object, true);
        poll(0);
        EXPECT_TRUE(changes.empty());
        ASSERT_EQ(bounds.size(), 1u);
        poll(GpuScene::sCasterHold);
        EXPECT_TRUE(changes.empty());
        // A moving part leaves the faces it met.
        part->setMatrix(osg::Matrix::translate(0.f, 0.f, 20.f));
        poll(1);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR(changes[0].mBounds.center().z(), 4.f, 0.001f);
        EXPECT_FALSE(std::isfinite(changes[0].mMotion));
        EXPECT_TRUE(bounds.empty());
        // Held still again, it casts where it stands.
        poll(GpuScene::sCasterHold);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR(changes[0].mBounds.center().z(), 24.f, 0.001f);
        ASSERT_EQ(bounds.size(), 1u);
        // Leaving redraws where it stood.
        scene.mScene->setDynamicCaster(*object, false);
        poll(0);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR(changes[0].mBounds.center().z(), 24.f, 0.001f);
        EXPECT_TRUE(bounds.empty());
        // Early removal invalidates an unpolled initial pose.
        scene.mScene->setDynamicCaster(*object, true);
        poll(0);
        ASSERT_EQ(changes.size(), 1u);
        scene.mScene->setDynamicCaster(*object, false);
        poll(0);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR(changes[0].mBounds.center().z(), 24.f, 0.001f);
        EXPECT_TRUE(bounds.empty());
    }

    TEST_F(MWRenderGpuSceneVk, bounds_the_animated_caster_poll)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // Particles alone never join.
        osg::ref_ptr<osg::Group> mist = makeShadowQuad(*program, 4.f, 8.f, nullptr, Mask_ParticleSystem);
        scene.mScene->setDynamicCaster(*mist, true);
        std::vector<osg::ref_ptr<osg::MatrixTransform>> parts;
        std::vector<osg::ref_ptr<osg::Group>> objects;
        for (unsigned int index = 0; index < 2 * GpuScene::sCasterPeriod; ++index)
        {
            parts.push_back(new osg::MatrixTransform);
            parts.back()->addChild(makeShadowQuad(*program, 4.f, 8.f, nullptr, Mask_Static));
            objects.push_back(new osg::Group);
            objects.back()->addChild(parts.back());
            scene.mScene->setDynamicCaster(*objects.back(), true);
        }
        std::vector<SceneUtil::CasterChange> changes;
        unsigned int revision = scene.mScene->casterChanges(0, changes);
        EXPECT_EQ(changes.size(), objects.size());
        const auto poll = [&](unsigned int frames) {
            for (unsigned int frame = 0; frame < frames; ++frame)
                scene.mScene->pollDynamicCasters();
            changes.clear();
            revision = scene.mScene->casterChanges(revision, changes);
        };

        // Each frame polls an eighth of them.
        poll(GpuScene::sCasterHold * GpuScene::sCasterPeriod);
        EXPECT_TRUE(changes.empty());
        std::vector<osg::BoundingSphere> bounds;
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(), 64.f), bounds);
        EXPECT_EQ(bounds.size(), objects.size());
        for (const osg::ref_ptr<osg::MatrixTransform>& part : parts)
            part->setMatrix(osg::Matrix::translate(0.f, 0.f, 20.f));
        poll(1);
        EXPECT_EQ(changes.size(), 2u);
        poll(GpuScene::sCasterPeriod - 1);
        EXPECT_EQ(changes.size(), objects.size() - 2);
    }

    TEST_F(MWRenderGpuSceneVk, joins_only_objects_a_world_face_draws)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        const auto blended = [&](float height, osg::BlendFunc::BlendFuncMode destination, unsigned int mask) {
            osg::ref_ptr<osg::Group> node = makeShadowQuad(*program, height, 8.f, nullptr, mask);
            osg::StateSet* state = node->getChild(0)->getOrCreateStateSet();
            state->setMode(GL_BLEND, osg::StateAttribute::ON);
            state->setAttribute(new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, destination));
            osg::ref_ptr<osg::Group> object = new osg::Group;
            object->addChild(node);
            return object;
        };
        // A blended sheet casts through the alpha threshold.
        osg::ref_ptr<osg::Group> sheet = blended(4.f, osg::BlendFunc::ONE_MINUS_SRC_ALPHA, Mask_Static);
        // An additive glow adds light and hides nothing.
        osg::ref_ptr<osg::Group> glow = blended(8.f, osg::BlendFunc::ONE, Mask_Static);
        // A hidden mesh is outside the face's cull mask.
        osg::ref_ptr<osg::Group> hidden = blended(12.f, osg::BlendFunc::ONE_MINUS_SRC_ALPHA, Mask_UpdateVisitor);
        for (osg::Group* object : { sheet.get(), glow.get(), hidden.get() })
            scene.mScene->setDynamicCaster(*object, true);
        for (unsigned int frame = 0; frame < GpuScene::sCasterHold * GpuScene::sCasterPeriod; ++frame)
            scene.mScene->pollDynamicCasters();
        std::vector<osg::BoundingSphere> bounds;
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(), 64.f), bounds);
        ASSERT_EQ(bounds.size(), 1u);
        EXPECT_NEAR(bounds[0].center().z(), 4.f, 0.001f);
    }

    TEST_F(MWRenderGpuSceneVk, holds_a_caster_still_under_moving_particles)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A still bowl beneath a moving flame emitter.
        osg::ref_ptr<osg::Group> object = new osg::Group;
        object->addChild(makeShadowQuad(*program, 4.f, 8.f, nullptr, Mask_Static));
        osg::ref_ptr<osg::MatrixTransform> emitter = new osg::MatrixTransform;
        emitter->setNodeMask(Mask_ParticleSystem);
        emitter->addChild(makeShadowQuad(*program, 8.f, 2.f, nullptr, Mask_ParticleSystem));
        object->addChild(emitter);
        scene.mScene->setDynamicCaster(*object, true);
        std::vector<SceneUtil::CasterChange> changes;
        unsigned int revision = scene.mScene->casterChanges(0, changes);
        ASSERT_EQ(changes.size(), 1u);
        std::vector<SceneUtil::MovingCaster> movers;
        std::vector<SceneUtil::WorldPart> parts;
        // The emitter moves at every poll.
        const auto poll = [&](unsigned int frames) {
            for (unsigned int frame = 0; frame < frames; ++frame)
            {
                emitter->setMatrix(osg::Matrix::translate(0.f, 0.f, static_cast<float>(frame % 2)));
                scene.mScene->pollDynamicCasters();
            }
            changes.clear();
            revision = scene.mScene->casterChanges(revision, changes);
            movers.clear();
            parts.clear();
            scene.mScene->moverBounds(movers, parts);
        };

        // The bowl casts as a still caster.
        poll(2 * GpuScene::sCasterHold);
        EXPECT_TRUE(changes.empty());
        EXPECT_TRUE(movers.empty());
        poll(2 * GpuScene::sCasterHold);
        EXPECT_TRUE(changes.empty());
        EXPECT_TRUE(movers.empty());
    }

    TEST_F(MWRenderGpuSceneVk, holds_a_light_only_in_a_moving_part)
    {
        Device& value = shared();

        Scene scene(value);
        const auto box = [](const osg::Vec3f& center, float half) {
            osg::ref_ptr<osg::Vec3Array> corners = new osg::Vec3Array;
            for (int corner = 0; corner < 8; ++corner)
                corners->push_back(center
                    + osg::Vec3f((corner & 1) != 0 ? half : -half, (corner & 2) != 0 ? half : -half,
                        (corner & 4) != 0 ? half : -half));
            osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
            geometry->setVertexArray(corners);
            geometry->addPrimitiveSet(new osg::DrawArrays(GL_POINTS, 0, 8));
            return geometry;
        };
        // Lamps inside a still hull and a turning orb.
        osg::ref_ptr<osg::Group> object = new osg::Group;
        object->addChild(box(osg::Vec3f(0.f, 0.f, 10.f), 10.f));
        osg::ref_ptr<osg::MatrixTransform> orb = new osg::MatrixTransform(osg::Matrix::translate(0.f, 0.f, 40.f));
        orb->addChild(box(osg::Vec3f(), 4.f));
        object->addChild(orb);
        scene.mScene->setDynamicCaster(*object, true);
        for (unsigned int frame = 0; frame < 2 * GpuScene::sCasterHold; ++frame)
        {
            const float angle = 0.1f * static_cast<float>(frame);
            orb->setMatrix(osg::Matrix::rotate(angle, osg::Z_AXIS) * osg::Matrix::translate(0.f, 0.f, 40.f));
            scene.mScene->pollDynamicCasters();
        }
        std::vector<osg::BoundingSphere> bounds;
        // The orb's lamp draws the object still.
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(0.f, 0.f, 40.f), 64.f), bounds);
        EXPECT_EQ(bounds.size(), 1u);
        // The hull's lamp sees it move.
        bounds.clear();
        scene.mScene->casterBounds(osg::BoundingSphere(osg::Vec3f(0.f, 0.f, 10.f), 64.f), bounds);
        EXPECT_TRUE(bounds.empty());
    }

    TEST_F(MWRenderGpuSceneVk, moves_an_animated_caster_in_the_world)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // The object's insert, as a script moves it.
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> insert = new SceneUtil::PositionAttitudeTransform;
        insert->setNodeMask(Mask_Static);
        insert->addChild(makeShadowQuad(*program, 4.f, 8.f, nullptr, Mask_Static));
        const osg::Vec3f before(0.f, 0.f, 4.f);
        const osg::Vec3f after(100.f, 0.f, 4.f);
        std::vector<SceneUtil::CasterChange> changes;
        unsigned int revision = scene.mScene->casterChanges(0, changes);
        const auto poll = [&](unsigned int frames) {
            for (unsigned int frame = 0; frame < frames; ++frame)
                scene.mScene->pollDynamicCasters();
            changes.clear();
            revision = scene.mScene->casterChanges(revision, changes);
        };
        const auto castsNear = [&](const osg::Vec3f& place) {
            std::vector<osg::BoundingSphere> bounds;
            scene.mScene->casterBounds(osg::BoundingSphere(place, 1.f), bounds);
            return bounds.size();
        };

        scene.mScene->setDynamicCaster(*insert, true);
        poll(GpuScene::sCasterHold);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR((changes[0].mBounds.center() - before).length(), 0.f, 0.001f);
        EXPECT_EQ(castsNear(before), 1u);
        // A move past its radius drops the shadow it cast.
        ASSERT_LT(insert->getBound().radius(), (after - before).length());
        insert->setPosition(after - before);
        poll(1);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR((changes[0].mBounds.center() - before).length(), 0.f, 0.001f);
        EXPECT_FALSE(std::isfinite(changes[0].mMotion));
        EXPECT_EQ(castsNear(before), 0u);
        EXPECT_EQ(castsNear(after), 0u);
        // Held still there, it casts where it stands.
        poll(GpuScene::sCasterHold - 1);
        EXPECT_TRUE(changes.empty());
        EXPECT_EQ(castsNear(after), 0u);
        poll(1);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_NEAR((changes[0].mBounds.center() - after).length(), 0.f, 0.001f);
        EXPECT_EQ(castsNear(before), 0u);
        EXPECT_EQ(castsNear(after), 1u);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_fixture_world_ratios)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["localShadowStrength"] = "0";
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), true);
        ASSERT_EQ(fixture.mRecord.mOpen, 0u);
        WorldAtlas atlas = makeWorldAtlas(value);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);

        const auto masks = [&](std::span<const std::uint32_t> indices, bool shadowed, float weight) {
            auto record = fixture.mRecord;
            record.mWeight = shadowed ? 1.f : 0.f;
            std::vector<std::uint32_t> result = worldMasks(record, true);
            constexpr std::size_t cones
                = 1 + SceneUtil::LightManager::sFixtureLights * SceneUtil::LightManager::sFixtureWords;
            record.mWeight = shadowed ? 0.35f : 0.f;
            std::memcpy(result.data() + cones + Vulkan::Bindings::sWorldWords, &record, sizeof(record));
            result.push_back(2u << Vulkan::Bindings::sShadowSlots);
            result.push_back(0u);
            result[0] = static_cast<std::uint32_t>(indices.size());
            const osg::Vec3f eye = worldLight() * worldEye();
            for (std::size_t i = 0; i < indices.size(); ++i)
            {
                const std::uint32_t light = indices[i];
                osg::Vec3f axis(1.f, light == 0 ? -0.35f : 0.35f, -1.f);
                axis.normalize();
                const std::array<float, 10> cone{ eye.x(), eye.y(), eye.z(), 1.f, 300.f, axis.x(), axis.y(), axis.z(),
                    0.5f, weight };
                const std::size_t base = 1 + i * SceneUtil::LightManager::sFixtureWords;
                result[base] = light;
                std::memcpy(result.data() + base + 1, cone.data(), sizeof(cone));
            }
            return result;
        };
        unsigned int frame = 0;
        const auto render = [&](std::span<const std::uint32_t> indices, bool shadowed = true, float weight = 1.f) {
            ++frame;
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            WorldLeg leg;
            leg.mMasks = masks(indices, shadowed, weight);
            leg.mMapped = 2;
            leg.mColour = osg::Vec4f(0.6f, 0.f, 0.f, 1.f);
            auto cluster = worldCluster(leg.mMasks, frame, true);
            SceneUtil::PointLight green = cluster.mLights.front();
            green.mDiffuse = osg::Vec4f(0.f, 0.6f, 0.f, 1.f);
            cluster.mLights.push_back(green);
            SceneUtil::PointLight absent = green;
            absent.mPosition = osg::Vec4f(100000.f, 100000.f, -100000.f, 1.f);
            absent.mRadius = 1.f;
            absent.mDiffuse = osg::Vec4f();
            absent.mAmbient = osg::Vec4f();
            absent.mSpecular = osg::Vec4f();
            cluster.mLights.push_back(absent);
            return renderWorldFrame(value, scene, fixture, atlas, leg, frame, &cluster);
        };
        const std::array<std::uint32_t, 1> redIndex{ 0 };
        const std::array<std::uint32_t, 1> greenIndex{ 1 };
        const std::array<std::uint32_t, 2> bothIndices{ 0, 1 };
        const std::array<std::uint32_t, 2> reverseIndices{ 1, 0 };
        const std::array<std::uint32_t, 3> uncachedIndices{ 2, 0, 1 };
        const ShadowRender clear = render({}, false);
        const ShadowRender mapped = render({});
        const ShadowRender red = render(redIndex);
        const ShadowRender green = render(greenIndex);
        const ShadowRender both = render(bothIndices);
        const ShadowRender reverse = render(reverseIndices);
        const ShadowRender uncached = render(uncachedIndices);
        const ShadowRender faded = render(bothIndices, true, 0.5f);
        EXPECT_EQ(render(bothIndices, true, 0.f).mPixels, mapped.mPixels);
        EXPECT_EQ(both.mPixels, uncached.mPixels);
        ASSERT_EQ(clear.mPixels.size(), sWorldWidth * sWorldWidth * 4);
        ASSERT_EQ(mapped.mPixels.size(), clear.mPixels.size());
        ASSERT_EQ(red.mPixels.size(), clear.mPixels.size());
        ASSERT_EQ(green.mPixels.size(), clear.mPixels.size());
        ASSERT_EQ(both.mPixels.size(), clear.mPixels.size());
        ASSERT_EQ(reverse.mPixels.size(), clear.mPixels.size());
        ASSERT_EQ(faded.mPixels.size(), clear.mPixels.size());
        std::size_t fadeErrors = 0;
        std::size_t orderErrors = 0;
        std::size_t channelErrors = 0;
        std::size_t redFixture = 0;
        std::size_t greenFixture = 0;
        std::size_t redShadow = 0;
        std::size_t greenShadow = 0;
        for (std::size_t i = 0; i < clear.mPixels.size(); i += 4)
        {
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                orderErrors += both.mPixels[i + channel] != reverse.mPixels[i + channel];
                const int full = std::to_integer<int>(both.mPixels[i + channel]);
                const int none = std::to_integer<int>(mapped.mPixels[i + channel]);
                const int half = std::to_integer<int>(faded.mPixels[i + channel]);
                fadeErrors += std::abs(2 * half - full - none) > 2;
            }
            channelErrors += both.mPixels[i] != red.mPixels[i];
            channelErrors += both.mPixels[i + 1] != green.mPixels[i + 1];
            channelErrors += both.mPixels[i + 2] != mapped.mPixels[i + 2];
            channelErrors += red.mPixels[i + 1] != mapped.mPixels[i + 1];
            channelErrors += green.mPixels[i] != mapped.mPixels[i];
            redFixture += both.mPixels[i] != mapped.mPixels[i];
            greenFixture += both.mPixels[i + 1] != mapped.mPixels[i + 1];
            redShadow += clear.mPixels[i] != mapped.mPixels[i];
            greenShadow += clear.mPixels[i + 1] != mapped.mPixels[i + 1];
        }
        EXPECT_EQ(fadeErrors, 0u);
        EXPECT_EQ(orderErrors, 0u);
        EXPECT_EQ(channelErrors, 0u);
        EXPECT_GT(redFixture, 100u);
        EXPECT_GT(greenFixture, 100u);
        EXPECT_GT(redShadow, 100u);
        EXPECT_GT(greenShadow, 100u);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_slot_world_products)
    {
        Device& value = shared();

        auto defines = shadowDefines(1);
        defines["localShadowStrength"] = "0";
        CasterScene scene(value, defines);
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        ASSERT_EQ(fixture.mRecord.mOpen, 0u);
        WorldAtlas atlas = makeWorldAtlas(value);
        unsigned int frame = 0;
        const auto render = [&](float slotWeight, float worldWeight, bool cone, bool masked = true) {
            ++frame;
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            auto record = fixture.mRecord;
            record.mWeight = worldWeight;
            WorldLeg leg;
            leg.mMasks = worldMasks(record, true);
            leg.mMasks.back() |= masked ? 1u : 0u;
            leg.mQueued = 0;
            if (cone)
            {
                leg.mMasks[0] = 1;
                leg.mMasks[1] = 0;
                const osg::Vec3f eye = worldLight() * worldEye();
                const std::array<float, 10> fixtureData{ eye.x(), eye.y(), eye.z(), 1.f, 10000.f, 0.f, 0.f, -1.f, -1.f,
                    1.f };
                std::memcpy(leg.mMasks.data() + 2, fixtureData.data(), sizeof(fixtureData));
            }
            Clockwork::LocalShadowState local;
            local.mAtlas = atlas.mArray;
            local.mCount = 1;
            local.mFloorMargin = 8.f;
            auto& slot = local.mSlots[0];
            slot.mMatrix = osg::Matrixf::scale(0.001f, 0.001f, 0.001f) * osg::Matrixf::translate(0.5f, 0.5f, 0.5f);
            slot.mProjection = osg::Vec4f(1.f, 1.f, 1.f, 1.f);
            slot.mRect = osg::Vec4f(0.f, 0.f, 1.f, 1.f);
            slot.mAnchor = osg::Vec4f(0.f, 0.f, 0.f, 10000.f);
            slot.mVolume = osg::Vec4f(0.f, 0.f, 0.f, 10000.f);
            slot.mLight = osg::Vec4f(worldLight().x(), worldLight().y(), worldLight().z(), sWorldRadius);
            slot.mWeight = osg::Vec4f(slotWeight, 1.f, 0.f, 0.f);
            return renderWorldFrame(value, scene, fixture, atlas, leg, frame, nullptr, &local);
        };
        const auto equal = [](const ShadowRender& actual, const ShadowRender& expected) {
            ASSERT_EQ(actual.mPixels.size(), expected.mPixels.size());
            std::size_t errors = 0;
            for (std::size_t i = 0; i < actual.mPixels.size(); ++i)
            {
                const int a = std::to_integer<int>(actual.mPixels[i]);
                const int b = std::to_integer<int>(expected.mPixels[i]);
                errors += std::abs(a - b) > (i % 4 == 3 ? 0 : 1);
            }
            EXPECT_EQ(errors, 0u);
        };
        const ShadowRender dark = render(0.f, 1.f, false, false);
        const ShadowRender lit = render(0.f, 0.f, false, false);
        EXPECT_GT(floorShade(lit, 0.f, 0.f), floorShade(dark, 0.f, 0.f) + 0.1f);
        // Full slot cover leaves no world or fixture contribution.
        for (const float weight : { 0.f, 0.25f, 1.f })
            for (const bool cone : { false, true })
                equal(render(1.f, weight, cone), dark);
        // The normal loss uses the darker ratio.
        equal(render(0.5f, 0.25f, false), render(0.f, 0.5f, false, false));
        equal(render(0.25f, 0.75f, false), render(0.f, 0.75f, false, false));
        // Fixture loss uses their product, after the normal loss.
        equal(render(0.5f, 0.5f, true), render(0.f, 0.75f, false, false));
        equal(render(0.5f, 0.25f, true), render(0.f, 0.875f, false, false));
        // Clear slots preserve world shadows with either mask.
        equal(render(0.f, 0.25f, false), render(0.f, 0.25f, false, false));
        equal(render(0.f, 0.25f, true), dark);
        dropWorldAtlas(value, atlas);
    }

    /// Reach darkening needs its light's world cube open.
    TEST_F(MWRenderGpuSceneVk, cubes_hide_reach_darkening)
    {
        Device& value = shared();

        CasterScene scene(value, shadowDefines(1));
        WorldFixture fixture = makeWorldFixture(scene, worldCasters(), false);
        ASSERT_EQ(fixture.mRecord.mOpen, 0u);
        WorldAtlas atlas = makeWorldAtlas(value);
        unsigned int frame = 0;
        // No face draws, so every depth hides.
        const auto render = [&](float worldWeight, bool reach) {
            ++frame;
            cullFrame(*fixture.mRoot, *fixture.mView, frame);
            scene.mScene->sealFrame(frame);
            auto record = fixture.mRecord;
            record.mWeight = worldWeight;
            WorldLeg leg;
            leg.mMasks = worldMasks(record, true);
            leg.mMasks.back() |= 1u;
            leg.mQueued = 0;
            Clockwork::LocalShadowState local;
            local.mAtlas = atlas.mArray;
            local.mCount = 1;
            local.mFloorMargin = 8.f;
            if (reach)
                local.mReach = osg::Vec3f(8.f, 8.f, 64.f);
            auto& slot = local.mSlots[0];
            slot.mMatrix = osg::Matrixf::scale(0.001f, 0.001f, 0.001f) * osg::Matrixf::translate(0.5f, 0.5f, 0.5f);
            slot.mProjection = osg::Vec4f(1.f, 1.f, 1.f, 1.f);
            slot.mRect = osg::Vec4f(0.f, 0.f, 1.f, 1.f);
            slot.mAnchor = osg::Vec4f(0.f, 0.f, 0.f, 10000.f);
            slot.mVolume = osg::Vec4f(0.f, 0.f, 0.f, 10000.f);
            slot.mLight = osg::Vec4f(worldLight().x(), worldLight().y(), worldLight().z(), sWorldRadius);
            slot.mAttenuation = osg::Vec4f(0.f, 0.01f, 0.f, 0.f);
            slot.mColor = osg::Vec4f(1.f, 1.f, 1.f, 0.f);
            slot.mWeight = osg::Vec4f(1.f, 1.f, 0.f, 0.f);
            slot.mWorld = osg::Vec4f(1.f, 0.f, 0.f, 0.f);
            return renderWorldFrame(value, scene, fixture, atlas, leg, frame, nullptr, &local);
        };
        // A receiver the cube lights keeps the darkening.
        const ShadowRender open = render(0.f, false);
        EXPECT_LT(floorShade(render(0.f, true), 0.f, 0.f), floorShade(open, 0.f, 0.f) - 0.1f);
        // A receiver the cube hides takes none.
        const ShadowRender hidden = render(1.f, false);
        const ShadowRender reached = render(1.f, true);
        ASSERT_EQ(reached.mPixels.size(), hidden.mPixels.size());
        std::size_t errors = 0;
        for (std::size_t i = 0; i < reached.mPixels.size(); ++i)
            errors += std::abs(std::to_integer<int>(reached.mPixels[i]) - std::to_integer<int>(hidden.mPixels[i])) > 1;
        EXPECT_EQ(errors, 0u);
        dropWorldAtlas(value, atlas);
    }

    TEST_F(MWRenderGpuSceneVk, grows_the_world_atlas_keeping_its_cubes)
    {
        Device& value = shared();
        constexpr std::uint32_t faces = SceneUtil::WorldShadowManager::sFaces;
        constexpr std::uint32_t size = 16;
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        options.mLayers = 2 * faces;
        const Vulkan::ImageHandle small = Vulkan::createTarget(*value.mDevice, options, "world atlas before");
        options.mLayers = 4 * faces;
        const Vulkan::ImageHandle large = Vulkan::createTarget(*value.mDevice, options, "world atlas after");
        // Every face of both cubes stores its own depth.
        const auto stored = [](std::uint32_t layer) { return 0.125f + 0.0625f * static_cast<float>(layer); };
        value.mRing->begin(0);
        const VkCommandBuffer commands = value.mRing->commands();
        const VkImageSubresourceRange all{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, small.mLayers };
        value.mDevice->commands().barrier(commands,
            Vulkan::imageBarrier(small.mImage, all, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT));
        for (std::uint32_t layer = 0; layer < small.mLayers; ++layer)
        {
            const VkClearDepthStencilValue depth{ stored(layer), 0 };
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1 };
            vkCmdClearDepthStencilImage(
                commands, small.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depth, 1, &range);
        }
        value.mDevice->commands().barrier(commands,
            Vulkan::imageBarrier(small.mImage, all, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
        Vulkan::growDepthTarget(*value.mDevice, commands, small, large);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        for (std::uint32_t layer = 0; layer < large.mLayers; ++layer)
        {
            SCOPED_TRACE(layer);
            const std::vector<std::byte> bytes
                = readLevel(value, 1, large, 0, size * size * 4, VK_IMAGE_ASPECT_DEPTH_BIT, layer);
            std::vector<float> depth(std::size_t{ size } * size);
            std::memcpy(depth.data(), bytes.data(), bytes.size());
            // Copied faces keep their depth; grown ones read far.
            const float expected = layer < small.mLayers ? stored(layer) : 1.f;
            EXPECT_TRUE(std::all_of(depth.begin(), depth.end(), [&](float texel) { return texel == expected; }));
        }
        Vulkan::destroyTarget(*value.mDevice, small);
        Vulkan::destroyTarget(*value.mDevice, large);
    }
}
