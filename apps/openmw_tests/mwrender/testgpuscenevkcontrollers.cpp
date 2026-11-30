#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/nif/base.hpp>
#include <components/nif/data.hpp>
#include <components/nifosg/controller.hpp>
#include <components/sceneutil/controller.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/frame.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/Program>
#include <osg/Texture2D>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    osg::ref_ptr<osg::Program> makeControllerProgram(Scene& scene)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    osg::Group* moveSurfaceState(TransparencySurface& surface)
    {
        auto* branch = static_cast<osg::Group*>(surface.mRoot->getChild(0));
        branch->setStateSet(surface.mGeometry->getStateSet());
        surface.mGeometry->setStateSet(nullptr);
        return branch;
    }

    osg::ref_ptr<SceneUtil::CompositeStateSetUpdater> makeUvUpdater()
    {
        Nif::NiUVData data;
        data.mKeyList[0] = std::make_shared<Nif::FloatKeyMap>();
        data.mKeyList[0]->mInterpolationType = Nif::InterpolationType_Linear;
        data.mKeyList[0]->mKeys = { { 0.f, { 0.f, 0.f, 0.f } }, { 48.f, { -2.f, 0.f, 0.f } } };
        data.mKeyList[1] = std::make_shared<Nif::FloatKeyMap>();
        data.mKeyList[1]->mInterpolationType = Nif::InterpolationType_Linear;
        data.mKeyList[1]->mKeys = { { 0.f, { 0.f, 0.f, 0.f } }, { 48.f, { -2.f, 0.f, 0.f } } };

        Nif::NiTimeController timing;
        timing.mFlags = Nif::NiTimeController::Flag_Active;
        timing.mFrequency = 1.f;
        timing.mPhase = 0.f;
        timing.mTimeStart = 0.f;
        timing.mTimeStop = 48.f;

        osg::ref_ptr<NifOsg::UVController> controller = new NifOsg::UVController(&data, std::set<unsigned int>{ 0 });
        controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
        controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&timing));
        osg::ref_ptr<SceneUtil::CompositeStateSetUpdater> updater = new SceneUtil::CompositeStateSetUpdater;
        updater->addController(controller);
        return updater;
    }

    osg::ref_ptr<osg::Texture2D> makeUvTexture()
    {
        const std::array<unsigned char, 16> alpha{
            16,
            32,
            48,
            64,
            64,
            80,
            96,
            112,
            112,
            128,
            144,
            160,
            160,
            176,
            192,
            208,
        };
        std::vector<unsigned char> pixels;
        pixels.reserve(alpha.size() * 4);
        for (const unsigned char value : alpha)
            pixels.insert(pixels.end(), { 255, 255, 255, value });
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(4, 4, GL_RGBA, pixels));
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
        return texture;
    }

    TransparencySurface makeUvSurface(osg::Program& program, osg::Texture2D& texture)
    {
        TransparencySurface result
            = makeSurface(program, &texture, -96.f, 1.f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        auto* controlled = dynamic_cast<osg::Group*>(result.mRoot->getChild(0));
        controlled->setCullCallback(makeUvUpdater());
        return result;
    }

    TransparencySurface makeUvControl(osg::Program& program)
    {
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 64 }));
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
        TransparencySurface result
            = makeSurface(program, texture, -96.f, 1.f, SceneUtil::VertexColorModes::Diffuse, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        auto& vertices = *static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        for (osg::Vec3f& vertex : vertices)
            vertex.y() = vertex.y() < 0.f ? 82.f : 98.f;
        vertices.dirty();
        result.mGeometry->dirtyBound();
        return result;
    }

    void expectUvMaterial(const GpuSceneVkFixture::Pending& material, const osg::Texture2D& texture, float u, float v)
    {
        const std::array<std::array<float, 4>, 2> expected{
            std::array<float, 4>{ 1.f, 0.f, 0.f, u },
            std::array<float, 4>{ 0.f, 1.f, 0.f, v },
        };
        for (std::size_t row = 0; row < expected.size(); ++row)
            for (std::size_t column = 0; column < expected[row].size(); ++column)
                EXPECT_FLOAT_EQ(material.mRecord.mTexMatRows[row][column], expected[row][column]);
        EXPECT_EQ(material.mSources[0], &texture);
        EXPECT_EQ(material.mTextures[0].get(), &texture);
    }

    void expectUvFrame(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame, std::size_t slot,
        float alpha, std::uint32_t draws)
    {
        SCOPED_TRACE(frame);
        const RenderedScene rendered = renderScene(value, scene, view, frame, slot);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 9, 1, 0.25f);
        expectAlpha(rendered, 3, 17, alpha);
        EXPECT_EQ(rendered.mDraws, draws);
    }

    TEST_F(MWRenderGpuSceneVk, renders_static_uv)
    {
        Device& value = shared();

        Scene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeUvTexture();
        TransparencySurface surface = makeUvSurface(*program, *texture);
        TransparencySurface control = makeUvControl(*program);

        std::unique_ptr<const GpuTemplate> uvTemplate = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(uvTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> uvInstances;
        scene.mScene->appendInstances(*uvTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, uvInstances);
        ASSERT_EQ(uvInstances.size(), 1u);
        const GpuSceneVkFixture::SceneInstance uvInstance = uvInstances.front();
        EXPECT_EQ(uvInstance.mGeometry, surface.mGeometry);
        osg::ref_ptr<osg::Node> uvChunk = scene.mScene->createChunk(
            std::move(uvInstances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(uvChunk, nullptr);

        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
        scene.mScene->appendInstances(
            *controlTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, controlInstances);
        ASSERT_EQ(controlInstances.size(), 1u);
        EXPECT_EQ(controlInstances.front().mBucket, uvInstance.mBucket);
        osg::ref_ptr<osg::Node> controlChunk = scene.mScene->createChunk(
            std::move(controlInstances), control.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(controlChunk, nullptr);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(uvChunk);
        root->addChild(controlChunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto& meshes = GpuSceneVkFixture::meshes(*scene.mScene);
        const auto foundMesh = std::find_if(
            meshes.begin(), meshes.end(), [&](const auto& mesh) { return mesh.mGeometry == surface.mGeometry; });
        ASSERT_NE(foundMesh, meshes.end());
        const std::size_t mesh = static_cast<std::size_t>(std::distance(meshes.begin(), foundMesh));

        cullFrame(*root, *view, 0, 0.0);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, uvInstance.mMaterial), *texture, 0.f, 0.f);
        scene.mScene->sealFrame(0);
        expectUvFrame(value, scene, *view, 0, 0, 64.f / 255.f, 1);
        cullFrame(*root, *view, 1, 0.0);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, uvInstance.mMaterial), *texture, 0.f, 0.f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(1);
        expectUvFrame(value, scene, *view, 1, 1, 64.f / 255.f, 1);
        const std::size_t buckets = GpuSceneVkFixture::bucketCount(*scene.mScene);
        ASSERT_EQ(buckets, 1u);

        cullFrame(*root, *view, 2, 6.0);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, uvInstance.mMaterial), *texture, 0.25f, -0.25f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(2);
        cullFrame(*root, *view, 3, 6.0);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, uvInstance.mMaterial), *texture, 0.25f, -0.25f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(3);
        cullFrame(*root, *view, 4, 12.0);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, uvInstance.mMaterial), *texture, 0.5f, -0.5f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(4);

        ASSERT_LT(mesh, GpuSceneVkFixture::meshes(*scene.mScene).size());
        EXPECT_EQ(GpuSceneVkFixture::meshes(*scene.mScene)[mesh].mGeometry, surface.mGeometry);
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), buckets);
        expectUvFrame(value, scene, *view, 2, 0, 32.f / 255.f, 1);
        expectUvFrame(value, scene, *view, 3, 1, 32.f / 255.f, 1);
        expectUvFrame(value, scene, *view, 4, 0, 192.f / 255.f, 1);
    }

    TEST_F(MWRenderGpuSceneVk, renders_dynamic_uv)
    {
        Device& value = shared();

        Scene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeUvTexture();
        TransparencySurface surface = makeUvSurface(*program, *texture);
        TransparencySurface control = makeUvControl(*program);

        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
        scene.mScene->appendInstances(
            *controlTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, controlInstances);
        ASSERT_EQ(controlInstances.size(), 1u);
        osg::ref_ptr<osg::Node> controlChunk = scene.mScene->createChunk(
            std::move(controlInstances), control.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(controlChunk, nullptr);
        root->addChild(controlChunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0, 0.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame0 = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        ASSERT_EQ(frame0.size(), 1u);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, frame0[0].mMaterial), *texture, 0.f, 0.f);
        scene.mScene->sealFrame(0);
        expectUvFrame(value, scene, *view, 0, 0, 64.f / 255.f, 2);
        cullFrame(*root, *view, 1, 0.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame1 = GpuSceneVkFixture::dynamics(*scene.mScene, 1);
        ASSERT_EQ(frame1.size(), 1u);
        EXPECT_EQ(frame1[0].mMesh, frame0[0].mMesh);
        EXPECT_EQ(frame1[0].mGeneration, frame0[0].mGeneration);
        EXPECT_EQ(frame1[0].mBucket, frame0[0].mBucket);
        EXPECT_EQ(frame1[0].mMaterial, frame0[0].mMaterial);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, frame1[0].mMaterial), *texture, 0.f, 0.f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(1);
        expectUvFrame(value, scene, *view, 1, 1, 64.f / 255.f, 2);
        const std::size_t buckets = GpuSceneVkFixture::bucketCount(*scene.mScene);
        ASSERT_EQ(buckets, 1u);

        cullFrame(*root, *view, 2, 6.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame2 = GpuSceneVkFixture::dynamics(*scene.mScene, 2);
        ASSERT_EQ(frame2.size(), 1u);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, frame2[0].mMaterial), *texture, 0.25f, -0.25f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(2);
        cullFrame(*root, *view, 3, 6.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame3 = GpuSceneVkFixture::dynamics(*scene.mScene, 3);
        ASSERT_EQ(frame3.size(), 1u);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, frame3[0].mMaterial), *texture, 0.25f, -0.25f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(3);
        cullFrame(*root, *view, 4, 12.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame4 = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(frame4.size(), 1u);
        expectUvMaterial(GpuSceneVkFixture::material(*scene.mScene, frame4[0].mMaterial), *texture, 0.5f, -0.5f);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(4);

        for (const GpuSceneVkFixture::Dynamic* frame : { &frame2[0], &frame3[0], &frame4[0] })
        {
            EXPECT_EQ(frame->mMesh, frame0[0].mMesh);
            EXPECT_EQ(frame->mGeneration, frame0[0].mGeneration);
            EXPECT_EQ(frame->mBucket, frame0[0].mBucket);
            EXPECT_EQ(frame->mMaterial, frame0[0].mMaterial);
        }
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), buckets);
        expectUvFrame(value, scene, *view, 2, 0, 32.f / 255.f, 2);
        expectUvFrame(value, scene, *view, 3, 1, 32.f / 255.f, 2);
        expectUvFrame(value, scene, *view, 4, 0, 192.f / 255.f, 2);
    }

    /// The animated quad's material and colour in one frame.
    struct ControlledFrame
    {
        osg::Vec4f mEmission;
        const osg::Texture2D* mTexture;
        std::array<unsigned char, 3> mRgb;
    };

    /// A controlled quad beside a resident control, five frames.
    void checkController(osg::Texture2D& texture, const osg::Vec4f& emission,
        const std::function<osg::ref_ptr<osg::Callback>(const SceneUtil::Material&)>& makeController,
        const std::array<ControlledFrame, 5>& frames,
        const std::function<void(const osg::StateSet&, const SceneUtil::Material&)>& expectSource)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeControllerProgram(scene);
        ASSERT_NE(program, nullptr);
        const auto makeLit = [&](float left) {
            TransparencySurface surface
                = makeSurface(*program, &texture, left, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
            setUnitAlpha(surface);
            osg::StateSet* state = moveSurfaceState(surface)->getStateSet();
            auto* material = static_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL));
            material->setAmbient({ 0.f, 0.f, 0.f, 1.f });
            material->setDiffuse({ 0.f, 0.f, 0.f, 1.f });
            material->setSpecular({ 0.f, 0.f, 0.f, 1.f });
            material->setEmission(emission);
            material->setEmissiveMultiplier(1.f);
            material->updateStateSet(state);
            return surface;
        };
        TransparencySurface animated = makeLit(-72.f);
        auto* animatedBranch = static_cast<osg::Group*>(animated.mRoot->getChild(0));
        osg::StateSet* animatedState = animatedBranch->getStateSet();
        auto* animatedMaterial
            = static_cast<SceneUtil::Material*>(animatedState->getAttribute(osg::StateAttribute::MATERIAL));
        TransparencySurface control = makeLit(56.f);
        animatedBranch->setCullCallback(makeController(*animatedMaterial));

        scene.mScene->capture(*animated.mRoot, GpuProducer::Animation);
        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
        scene.mScene->appendInstances(
            *controlTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, controlInstances);
        ASSERT_EQ(controlInstances.size(), 1u);
        const GpuSceneVkFixture::SceneInstance controlInstance = controlInstances.front();
        osg::ref_ptr<osg::Node> controlChunk = scene.mScene->createChunk(
            std::move(controlInstances), control.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(controlChunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(animated.mRoot);
        root->addChild(controlChunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto expectMaterial = [&](const GpuSceneVkFixture::Pending& material, const ControlledFrame& expected) {
            for (unsigned int i = 0; i < 4; ++i)
                EXPECT_FLOAT_EQ(material.mRecord.mEmission[i], expected.mEmission[i]);
            EXPECT_FLOAT_EQ(material.mRecord.mDiffuse[3], 1.f);
            EXPECT_FLOAT_EQ(material.mRecord.mAlpha, 1.f);
            EXPECT_FLOAT_EQ(material.mRecord.mActorFade, 1.f);
            EXPECT_EQ(material.mSources[0], expected.mTexture);
            EXPECT_EQ(material.mTextures[0].get(), expected.mTexture);
        };
        const auto expectFrame = [&](unsigned int frame, std::size_t slot) {
            SCOPED_TRACE(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, slot);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectRgb(rendered, 22, 16, frames[frame].mRgb);
            expectRgb(rendered, 40, 16, { 0, 0, 0 });
            expectRgb(rendered, 94, 16, { 64, 0, 0 });
            expectAlpha(rendered, 22, 16, 1.f);
            expectAlpha(rendered, 40, 16, 0.73f);
            expectAlpha(rendered, 94, 16, 1.f);
            EXPECT_EQ(rendered.mDraws, 2u);
        };

        cullFrame(*root, *view, 0, 0.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame0 = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        ASSERT_EQ(frame0.size(), 1u);
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, frame0[0].mMaterial), frames[0]);
        scene.mScene->sealFrame(0);
        expectFrame(0, 0);

        cullFrame(*root, *view, 1, 0.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame1 = GpuSceneVkFixture::dynamics(*scene.mScene, 1);
        ASSERT_EQ(frame1.size(), 1u);
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, frame1[0].mMaterial), frames[1]);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(1);
        expectFrame(1, 1);
        const std::size_t buckets = GpuSceneVkFixture::bucketCount(*scene.mScene);

        cullFrame(*root, *view, 2, 1.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame2 = GpuSceneVkFixture::dynamics(*scene.mScene, 2);
        ASSERT_EQ(frame2.size(), 1u);
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, frame2[0].mMaterial), frames[2]);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(2);

        cullFrame(*root, *view, 3, 1.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame3 = GpuSceneVkFixture::dynamics(*scene.mScene, 3);
        ASSERT_EQ(frame3.size(), 1u);
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, frame3[0].mMaterial), frames[3]);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 0u);
        scene.mScene->sealFrame(3);

        cullFrame(*root, *view, 4, 2.0);
        const std::vector<GpuSceneVkFixture::Dynamic> frame4 = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(frame4.size(), 1u);
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, frame4[0].mMaterial), frames[4]);
        EXPECT_EQ(GpuSceneVkFixture::pendingCount(*scene.mScene), 1u);
        scene.mScene->sealFrame(4);

        for (const GpuSceneVkFixture::Dynamic* frame : { &frame1[0], &frame2[0], &frame3[0], &frame4[0] })
        {
            EXPECT_EQ(frame->mMesh, frame0[0].mMesh);
            EXPECT_EQ(frame->mGeneration, frame0[0].mGeneration);
            EXPECT_EQ(frame->mMaterial, frame0[0].mMaterial);
            EXPECT_EQ(frame->mBucket, frame0[0].mBucket);
        }
        EXPECT_EQ(GpuSceneVkFixture::bucketCount(*scene.mScene), buckets);
        expectSource(*animatedState, *animatedMaterial);
        // The control keeps the first frame's material.
        expectMaterial(GpuSceneVkFixture::material(*scene.mScene, controlInstance.mMaterial), frames[0]);

        expectFrame(2, 0);
        expectFrame(3, 1);
        expectFrame(4, 0);
    }

    TEST_F(MWRenderGpuSceneVk, renders_material_color_controller)
    {
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        Nif::NiPosData data;
        data.mKeyList = std::make_shared<Nif::Vector3KeyMap>();
        data.mKeyList->mInterpolationType = Nif::InterpolationType_Linear;
        data.mKeyList->mKeys = {
            { 0.f, { osg::Vec3f(0.25f, 0.f, 0.f), {}, {} } },
            { 1.f, { osg::Vec3f(0.f, 0.5f, 0.f), {}, {} } },
            { 2.f, { osg::Vec3f(0.f, 0.f, 0.75f), {}, {} } },
        };
        Nif::NiMaterialColorController record;
        record.mFlags = Nif::NiTimeController::Flag_Active;
        record.mFrequency = 1.f;
        record.mPhase = 0.f;
        record.mTimeStart = 0.f;
        record.mTimeStop = 4.f;
        record.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        record.mData = Nif::NiPosDataPtr(&data);
        record.mTargetColor = Nif::NiMaterialColorController::TargetColor::Emissive;
        const auto makeController = [&](const SceneUtil::Material& material) {
            osg::ref_ptr<NifOsg::MaterialColorController> controller
                = new NifOsg::MaterialColorController(&record, &material);
            controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
            controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
            return controller;
        };
        const auto expectSource = [](const osg::StateSet&, const SceneUtil::Material& material) {
            const osg::Vec4f original = material.getEmission();
            EXPECT_FLOAT_EQ(original.r(), 0.25f);
            EXPECT_FLOAT_EQ(original.g(), 0.f);
            EXPECT_FLOAT_EQ(original.b(), 0.f);
            EXPECT_FLOAT_EQ(original.a(), 0.375f);
        };
        const osg::Vec4f red(0.25f, 0.f, 0.f, 0.375f);
        const osg::Vec4f green(0.f, 0.5f, 0.f, 0.375f);
        checkController(*texture, red, makeController,
            { ControlledFrame{ red, texture.get(), { 64, 0, 0 } }, { red, texture.get(), { 64, 0, 0 } },
                { green, texture.get(), { 0, 128, 0 } }, { green, texture.get(), { 0, 128, 0 } },
                { osg::Vec4f(0.f, 0.f, 0.75f, 0.375f), texture.get(), { 0, 0, 191 } } },
            expectSource);
    }

    TEST_F(MWRenderGpuSceneVk, renders_static_alpha_controller)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeControllerProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        Nif::NiFloatData data;
        data.mKeyList = std::make_shared<Nif::FloatKeyMap>();
        data.mKeyList->mInterpolationType = Nif::InterpolationType_Linear;
        data.mKeyList->mKeys = { { 0.f, { 1.f, 0.f, 0.f } }, { 2.f, { 0.25f, 0.f, 0.f } } };
        Nif::NiAlphaController record;
        record.mFlags = Nif::NiTimeController::Flag_Active;
        record.mFrequency = 1.f;
        record.mPhase = 0.f;
        record.mTimeStart = 0.f;
        record.mTimeStop = 4.f;
        record.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        record.mData = Nif::NiFloatDataPtr(&data);
        const auto makeAnimated = [&](float left) {
            TransparencySurface surface
                = makeSurface(*program, texture, left, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
            setUnitAlpha(surface);
            osg::Group* branch = moveSurfaceState(surface);
            osg::ref_ptr<NifOsg::AlphaController> controller = new NifOsg::AlphaController(&record);
            controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
            controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
            branch->setCullCallback(controller);
            return surface;
        };
        // The captured copy is the reference for the resident one.
        TransparencySurface captured = makeAnimated(-72.f);
        TransparencySurface resident = makeAnimated(56.f);
        scene.mScene->capture(*captured.mRoot, GpuProducer::Animation);
        std::unique_ptr<const GpuTemplate> residentTemplate = scene.mScene->extract(*resident.mRoot, ~0u, false);
        ASSERT_NE(residentTemplate, nullptr);
        EXPECT_FALSE(residentTemplate->mLegacy);
        EXPECT_TRUE(residentTemplate->mCopyRules);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(
            *residentTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        const GpuScene::Id residentMaterial = instances.front().mMaterial;
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(instances), resident.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured.mRoot);
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto pixel = [](const RenderedScene& rendered, std::size_t column, std::size_t row) {
            const std::size_t at = (row * sTransparencyWidth + column) * 4;
            return std::vector<std::byte>(rendered.mPixels.begin() + at, rendered.mPixels.begin() + at + 4);
        };
        std::vector<std::vector<std::byte>> shown;
        const auto check = [&](unsigned int frame, double time, float alpha) {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame, time);
            const std::vector<GpuSceneVkFixture::Dynamic> dynamics = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            ASSERT_EQ(dynamics.size(), 1u);
            EXPECT_FLOAT_EQ(GpuSceneVkFixture::material(*scene.mScene, dynamics[0].mMaterial).mRecord.mAlpha, alpha);
            EXPECT_FLOAT_EQ(GpuSceneVkFixture::material(*scene.mScene, residentMaterial).mRecord.mAlpha, alpha);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            EXPECT_EQ(rendered.mDraws, 2u);
            EXPECT_EQ(pixel(rendered, 94, 16), pixel(rendered, 22, 16));
            shown.push_back(pixel(rendered, 94, 16));
        };
        check(0, 0.0, 1.f);
        check(1, 1.0, 0.625f);
        check(2, 2.0, 0.25f);
        ASSERT_EQ(shown.size(), 3u);
        EXPECT_NE(shown[0], shown[1]);
        EXPECT_NE(shown[1], shown[2]);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_copy_rules_past_reach)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeControllerProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        Nif::NiFloatData data;
        data.mKeyList = std::make_shared<Nif::FloatKeyMap>();
        data.mKeyList->mInterpolationType = Nif::InterpolationType_Linear;
        data.mKeyList->mKeys = { { 0.f, { 1.f, 0.f, 0.f } }, { 2.f, { 1.f, 0.f, 0.f } } };
        Nif::NiAlphaController record;
        record.mFlags = Nif::NiTimeController::Flag_Active;
        record.mFrequency = 1.f;
        record.mPhase = 0.f;
        record.mTimeStart = 0.f;
        record.mTimeStop = 4.f;
        record.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        record.mData = Nif::NiFloatDataPtr(&data);
        TransparencySurface animated
            = makeSurface(*program, texture, -72.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(animated);
        osg::ref_ptr<NifOsg::AlphaController> controller = new NifOsg::AlphaController(&record);
        controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
        controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
        moveSurfaceState(animated)->setCullCallback(controller);
        TransparencySurface plain
            = makeSurface(*program, texture, 56.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(plain);

        // Both refs lie far past a one-unit paging reach.
        const auto makeChunk = [&](const TransparencySurface& surface, bool copyRules) {
            std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*surface.mRoot, ~0u, true);
            EXPECT_NE(tmpl, nullptr);
            if (tmpl == nullptr)
                return osg::ref_ptr<osg::Node>();
            EXPECT_EQ(tmpl->mCopyRules, copyRules);
            std::vector<GpuSceneVkFixture::SceneInstance> instances;
            scene.mScene->appendInstances(
                *tmpl, osg::Matrixd::identity(), 1.f, { 0.f, std::numeric_limits<float>::max() }, true, instances);
            EXPECT_EQ(instances.size(), 1u);
            for (GpuSceneVkFixture::SceneInstance& instance : instances)
            {
                EXPECT_EQ(instance.mCopyRules, copyRules);
                EXPECT_EQ(instance.mSmallFeatureCulling, !copyRules);
                instance.mPagingReach = 1.f;
            }
            return scene.mScene->createChunk(
                std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Paged);
        };
        osg::ref_ptr<osg::Node> animatedChunk = makeChunk(animated, true);
        osg::ref_ptr<osg::Node> plainChunk = makeChunk(plain, false);
        ASSERT_NE(animatedChunk, nullptr);
        ASSERT_NE(plainChunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(animatedChunk);
        root->addChild(plainChunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto pixel = [](const RenderedScene& rendered, std::size_t column, std::size_t row) {
            const std::size_t at = (row * sTransparencyWidth + column) * 4;
            return std::vector<std::byte>(rendered.mPixels.begin() + at, rendered.mPixels.begin() + at + 4);
        };
        for (unsigned int frame = 0; frame < 2; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame, frame * 0.5);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            // The copy-rule ref draws; the reach drops the plain ref.
            EXPECT_NE(pixel(rendered, 22, 16), pixel(rendered, 40, 16));
            EXPECT_EQ(pixel(rendered, 94, 16), pixel(rendered, 40, 16));
        }
    }

    TEST_F(MWRenderGpuSceneVk, renders_flip_controller)
    {
        osg::ref_ptr<osg::Texture2D> first = makeTexture(makePixels(1, 1, GL_RGBA, { 64, 0, 0, 255 }));
        osg::ref_ptr<osg::Texture2D> second = makeTexture(makePixels(1, 1, GL_RGBA, { 0, 128, 0, 255 }));
        Nif::NiFlipController record;
        record.mFlags = Nif::NiTimeController::Flag_Active;
        record.mFrequency = 1.f;
        record.mPhase = 0.f;
        record.mTimeStart = 0.f;
        record.mTimeStop = 4.f;
        record.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        record.mTexSlot = Nif::NiTexturingProperty::BaseTexture;
        record.mDelta = 1.f;
        const auto makeController = [&](const SceneUtil::Material&) {
            const std::vector<osg::ref_ptr<osg::Texture2D>> textures{ first, second };
            osg::ref_ptr<NifOsg::FlipController> controller = new NifOsg::FlipController(&record, textures);
            controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
            controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
            return controller;
        };
        const auto expectSource = [&](const osg::StateSet& state, const SceneUtil::Material&) {
            EXPECT_EQ(state.getTextureAttribute(0, osg::StateAttribute::TEXTURE), first.get());
        };
        const osg::Vec4f white(1.f, 1.f, 1.f, 1.f);
        checkController(*first, white, makeController,
            { ControlledFrame{ white, first.get(), { 64, 0, 0 } }, { white, first.get(), { 64, 0, 0 } },
                { white, second.get(), { 0, 128, 0 } }, { white, second.get(), { 0, 128, 0 } },
                { white, first.get(), { 64, 0, 0 } } },
            expectSource);
    }

    TEST_F(MWRenderGpuSceneVk, renders_vis_controller)
    {
        Device& value = shared();

        class VisibilityAnimation : public Animation
        {
        public:
            VisibilityAnimation(osg::Group& parent, osg::Group& root)
                : Animation(MWWorld::Ptr{}, &parent, nullptr)
            {
                mObjectRoot = &root;
            }
        };

        const auto runCase = [&](const char* name, bool actorCapture, bool initiallyVisible, bool pruning = false) {
            SCOPED_TRACE(name);
            Scene scene(value);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
            ASSERT_NE(program, nullptr);
            TransparencySurface animated = makeColdSurface(*program, -72.f, 0.25f);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->addChild(animated.mRoot);
            auto* animatedBranch = static_cast<osg::Group*>(animated.mRoot->getChild(0));

            Nif::NiVisData data;
            data.mKeys = std::make_shared<std::vector<std::pair<float, bool>>>();
            data.mKeys->emplace_back(0.f, false);
            data.mKeys->emplace_back(1.f, true);
            data.mKeys->emplace_back(2.f, false);
            data.mKeys->emplace_back(3.f, true);
            Nif::NiVisController record;
            record.mFlags = Nif::NiTimeController::Flag_Active;
            record.mFlags |= Nif::NiTimeController::Constant;
            record.mFrequency = 1.f;
            record.mPhase = 0.f;
            record.mTimeStart = 0.f;
            record.mTimeStop = 4.f;
            record.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
            record.mData = Nif::NiVisDataPtr(&data);
            osg::ref_ptr<NifOsg::VisController> controller = new NifOsg::VisController(&record, Mask_UpdateVisitor);
            controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
            controller->setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
            animatedBranch->setUpdateCallback(controller);
            animatedBranch->setNodeMask(initiallyVisible ? ~0u : Mask_UpdateVisitor);

            std::unique_ptr<VisibilityAnimation> animation;
            if (pruning)
            {
                animation = std::make_unique<VisibilityAnimation>(*scene.mScene->getNode(), *actor);
                animation->setGpuScene(scene.mScene.get());
            }
            else if (actorCapture)
                scene.mScene->captureActor(*actor, *actor);
            else
                scene.mScene->capture(*actor, GpuProducer::Animation);
            EXPECT_EQ(animated.mRoot->getNodeMask(), ~0u);
            EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(animated.mGeometry->getCullCallback()), nullptr);
            EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *animated.mGeometry));

            TransparencySurface control = makeColdSurface(*program, 56.f, 0.5f);
            std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
            ASSERT_NE(controlTemplate, nullptr);
            std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
            scene.mScene->appendInstances(
                *controlTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, controlInstances);
            ASSERT_EQ(controlInstances.size(), 1u);
            osg::ref_ptr<osg::Node> controlChunk = scene.mScene->createChunk(
                std::move(controlInstances), control.mGeometry->getBound(), false, GpuProducer::Animation);
            ASSERT_NE(controlChunk, nullptr);

            osg::Group* root = scene.mScene->getNode();
            root->addChild(actor);
            root->addChild(controlChunk);
            osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
            view->setCullMask(~(Mask_UpdateVisitor | Mask_SimpleWater | Mask_GpuProxy));

            const std::array<osg::Node::NodeMask, 4> masks{ Mask_UpdateVisitor, ~0u, Mask_UpdateVisitor, ~0u };
            const std::array<float, 4> alphas{ 0.73f, 0.25f, 0.73f, 0.25f };
            const std::array<std::uint32_t, 4> draws{ 1, 2, 1, 2 };
            const std::array<std::size_t, 4> counts{ 0, 1, 0, 1 };
            std::array<std::vector<GpuSceneVkFixture::Dynamic>, 4> dynamics;
            for (unsigned int frame = 0; frame < dynamics.size(); ++frame)
            {
                SCOPED_TRACE(frame);
                cullFrame(*root, *view, frame, frame);
                EXPECT_EQ(animatedBranch->getNodeMask(), masks[frame]);
                dynamics[frame] = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
                scene.mScene->sealFrame(frame);
            }

            for (unsigned int frame = 0; frame < dynamics.size(); ++frame)
            {
                SCOPED_TRACE(frame);
                const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
                expectAlpha(rendered, 22, 16, alphas[frame]);
                expectAlpha(rendered, 40, 16, 0.73f);
                expectAlpha(rendered, 94, 16, 0.5f);
                EXPECT_EQ(rendered.mDraws, draws[frame]);
            }

            for (unsigned int frame = 0; frame < dynamics.size(); ++frame)
            {
                SCOPED_TRACE(frame);
                EXPECT_EQ(dynamics[frame].size(), counts[frame]);
                if (dynamics[frame].size() == 1)
                {
                    EXPECT_EQ(dynamics[frame][0].mKind, GpuKind::Transform);
                }
            }
            if (dynamics[1].size() == 1 && dynamics[3].size() == 1)
            {
                EXPECT_EQ(dynamics[3][0].mMesh, dynamics[1][0].mMesh);
                EXPECT_EQ(dynamics[3][0].mGeneration, dynamics[1][0].mGeneration);
                EXPECT_EQ(dynamics[3][0].mMaterial, dynamics[1][0].mMaterial);
                EXPECT_EQ(dynamics[3][0].mBucket, dynamics[1][0].mBucket);
            }
        };

        runCase("ordinary hidden", false, false);
        runCase("actor visible", true, true);
        runCase("actor hidden", true, false);
        runCase("ordinary hidden pruned", false, false, true);
    }
}
