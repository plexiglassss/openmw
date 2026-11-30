#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/gpuscenevk.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>
#include <apps/openmw/mwrender/skyutil.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/nif/base.hpp>
#include <components/nif/data.hpp>
#include <components/nifosg/autotransform.hpp>
#include <components/nifosg/controller.hpp>
#include <components/sceneutil/controller.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/nodecallback.hpp>
#include <components/sceneutil/optimizer.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/sceneutil/templateref.hpp>
#include <components/shader/shadermanager.hpp>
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
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Billboard>
#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/Program>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osg/observer_ptr>
#include <osgUtil/CullVisitor>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// Two alternating states, as the sun's updater keeps them.
    class AlternatingSunState final : public SceneUtil::StateSetUpdater
    {
    protected:
        void setDefaults(osg::StateSet* state) override
        {
            state->addUniform(new osg::Uniform("opacity", 1.f));
            state->addUniform(new osg::Uniform("diffuseColor", osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
        }

        void apply(osg::StateSet*, osg::NodeVisitor*) override {}
    };

    /// Pushes a smaller view or an equal state at cull.
    class SkyPush : public SceneUtil::NodeCallback<SkyPush, osg::Node*, osgUtil::CullVisitor*>
    {
    public:
        SkyPush()
        {
            mPushed->addUniform(
                new osg::Uniform("opacity", 1.f), osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        }

        void operator()(osg::Node* node, osgUtil::CullVisitor* cv)
        {
            if (mState)
                cv->pushStateSet(mPushed);
            if (mScale)
            {
                osg::Matrix modelView = *cv->getModelViewMatrix();
                modelView.preMultScale(osg::Vec3f(0.9f, 0.9f, 0.9f));
                cv->pushModelViewMatrix(new osg::RefMatrix(modelView), osg::Transform::RELATIVE_RF);
            }
            traverse(node, cv);
            if (mScale)
                cv->popModelViewMatrix();
            if (mState)
                cv->popStateSet();
        }

        bool mScale = false;
        bool mState = false;

    private:
        osg::ref_ptr<osg::StateSet> mPushed = new osg::StateSet;
    };

    TransparencySurface makeSmallSurface(osg::Program& program, float alpha, float left = -6.f, float bottom = -6.f)
    {
        TransparencySurface result = makeColdSurface(program, left, alpha);
        auto* vertices = static_cast<osg::Vec3Array*>(result.mGeometry->getVertexArray());
        EXPECT_GE(vertices->size(), 4u);
        (*vertices)[0].set(left, bottom, 0.f);
        (*vertices)[1].set(left + 12.f, bottom, 0.f);
        (*vertices)[2].set(left + 12.f, bottom + 12.f, 0.f);
        (*vertices)[3].set(left, bottom + 12.f, 0.f);
        result.mGeometry->dirtyBound();
        return result;
    }

    void expectNoBatches(GpuScene& scene)
    {
        EXPECT_TRUE(GpuSceneVkFixture::chunks(scene).empty());
        const auto& buckets = GpuSceneVkFixture::buckets(scene);
        EXPECT_TRUE(
            std::all_of(buckets.begin(), buckets.end(), [](const auto& bucket) { return bucket.mBatches.empty(); }));
        EXPECT_EQ(GpuSceneVkFixture::device(scene).mBatchCount, 0u);
    }

    void expectColdFrame(Device& value, Scene& scene, osgUtil::SceneView& view, unsigned int frame, std::size_t slot)
    {
        SCOPED_TRACE(frame);
        const RenderedScene rendered = renderScene(value, scene, view, frame, slot);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        EXPECT_EQ(rendered.mDraws, 1u);
        expectAlpha(rendered, 22, 16, 0.25f);
        expectAlpha(rendered, 40, 16, 0.73f);
    }

    TEST_F(MWRenderGpuSceneVk, captures_selected_masks)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Geometry> visible = makeBound(0.f);
        osg::ref_ptr<osg::Geometry> update = makeBound(1.f);
        osg::ref_ptr<osg::Geometry> proxy = makeBound(2.f);
        update->setNodeMask(Mask_UpdateVisitor);
        proxy->setNodeMask(Mask_GpuProxy);
        root->addChild(visible);
        root->addChild(update);
        root->addChild(proxy);

        scene.mScene->capture(*root, GpuProducer::Animation, ~Mask_GpuProxy);
        osg::Callback* callback = visible->getCullCallback();
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(callback), nullptr);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(update->getCullCallback()), nullptr);
        EXPECT_EQ(proxy->getCullCallback(), nullptr);

        scene.mScene->capture(*root, GpuProducer::Animation, ~Mask_GpuProxy);
        EXPECT_EQ(visible->getCullCallback(), callback);
    }

    TEST_F(MWRenderGpuSceneVk, draws_completed_paged_graphs_after_native_capture)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface source = makeColdSurface(*program, -12.f, 1.f);
        osg::observer_ptr<osg::Group> sourceLifetime(source.mRoot);
        osg::ref_ptr<osg::Group> completed = new osg::Group;
        osg::ref_ptr<osg::Group> mergeGroup = new osg::Group;

        // ObjectPaging's merge path flattens static reference transforms before
        // publishing the completed graph. Keep that exact optimization sequence.
        osg::ref_ptr<osg::MatrixTransform> merged
            = new osg::MatrixTransform(osg::Matrixf::translate(-50.f, 0.f, 0.f));
        merged->setDataVariance(osg::Object::STATIC);
        merged->addChild(static_cast<osg::Node*>(source.mRoot->clone(
            osg::CopyOp::DEEP_COPY_NODES | osg::CopyOp::DEEP_COPY_DRAWABLES | osg::CopyOp::DEEP_COPY_ARRAYS)));
        mergeGroup->addChild(merged);
        SceneUtil::Optimizer optimizer;
        optimizer.optimize(mergeGroup, SceneUtil::Optimizer::FLATTEN_STATIC_TRANSFORMS
                | SceneUtil::Optimizer::REMOVE_REDUNDANT_NODES | SceneUtil::Optimizer::MERGE_GEOMETRY);
        completed->addChild(mergeGroup);

        // The other ordinary paging path keeps a PAT and the selected LOD node.
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> unmerged = new SceneUtil::PositionAttitudeTransform;
        unmerged->setPosition(osg::Vec3f(50.f, 0.f, 0.f));
        osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->addChild(static_cast<osg::Node*>(source.mRoot->clone(osg::CopyOp::DEEP_COPY_NODES)), 0.f, 1000.f);
        unmerged->addChild(lod);
        completed->addChild(unmerged);
        completed->getBound();
        completed->setNodeMask(Mask_Static);
        SceneUtil::addTemplateRef(*completed, source.mRoot);
        source.mRoot = nullptr;
        source.mGeometry = nullptr;
        ASSERT_TRUE(sourceLifetime.valid());

        // This is the backend adapter used after canonical ObjectPaging builds
        // its graph; no donor resident/instance paging path participates.
        scene.mScene->capture(*completed, GpuProducer::Paged);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(completed);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        for (unsigned int frame = 0; frame < 3; ++frame)
        {
            SCOPED_TRACE(frame);
            const bool visible = frame != 1;
            completed->setNodeMask(visible ? static_cast<osg::Node::NodeMask>(Mask_Static) : 0u);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered
                = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectWorldAlpha(rendered, -50.f, 0.f, visible ? 1.f : 0.73f);
            expectWorldAlpha(rendered, 50.f, 0.f, visible ? 1.f : 0.73f);
            expectWorldAlpha(rendered, 0.f, 0.f, 0.73f);
            if (visible)
                EXPECT_GT(rendered.mDraws, 0u);
            else
                EXPECT_EQ(rendered.mDraws, 0u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_sky_layer_order)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        osg::StateSet* state = sky->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);

        const auto layer = [&](int pass, const osg::Vec4f& colour) {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
            osg::StateSet* layerState = geometry->getOrCreateStateSet();
            layerState->addUniform(new osg::Uniform("pass", pass));
            layerState->addUniform(new osg::Uniform("diffuseColor", colour));
            sky->addChild(geometry);
            return geometry;
        };
        // The cloud bucket exists before the atmosphere bucket.
        osg::ref_ptr<osg::Geometry> atmosphere = layer(0, osg::Vec4f(0.f, 0.f, 1.f, 1.f));
        osg::ref_ptr<osg::Geometry> clouds = layer(2, osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        clouds->getOrCreateStateSet()->addUniform(new osg::Uniform("opacity", 1.f));
        clouds->getOrCreateStateSet()->addUniform(new osg::Uniform("diffuseMap", 0));
        clouds->getOrCreateStateSet()->setTextureAttributeAndModes(
            0, new osg::Texture2D(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 })), osg::StateAttribute::ON);
        atmosphere->setNodeMask(0);
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene first = renderScene(value, scene, *view, 0, 0);
        ASSERT_EQ(first.mDraws, 1u);
        expectRgb(first, sTransparencyWidth / 2, sTransparencyHeight / 2, { 255, 255, 255 });

        atmosphere->setNodeMask(~0u);
        for (unsigned int frame = 1; frame <= 3; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mDraws, 2u);
            expectRgb(rendered, sTransparencyWidth / 2, sTransparencyHeight / 2, { 255, 255, 255 });
        }
    }

    TEST_F(MWRenderGpuSceneVk, binds_each_record_of_interleaved_blends)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        osg::StateSet* state = sky->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);

        const auto layerState = [](const osg::Vec4f& colour) {
            osg::ref_ptr<osg::StateSet> layer = new osg::StateSet;
            layer->addUniform(new osg::Uniform("pass", 0));
            layer->addUniform(new osg::Uniform("diffuseColor", colour));
            return layer;
        };
        const auto quad = [&](osg::StateSet* layer) {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
            geometry->setStateSet(layer);
            sky->addChild(geometry);
        };
        // Red, green, then red again: three draws, two records.
        osg::ref_ptr<osg::StateSet> red = layerState(osg::Vec4f(1.f, 0.f, 0.f, 0.5f));
        osg::ref_ptr<osg::StateSet> green = layerState(osg::Vec4f(0.f, 1.f, 0.f, 0.5f));
        quad(red);
        quad(green);
        quad(red);
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        for (unsigned int frame = 0; frame < 2; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mDraws, 3u);
            expectRgb(rendered, sTransparencyWidth / 2, sTransparencyHeight / 2, { 159, 64, 0 });
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_pushed_sky_order)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        osg::StateSet* state = sky->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        state->addUniform(new osg::Uniform("diffuseMap", 0));

        osg::ref_ptr<osg::Group> sun = new osg::Group;
        sun->addUpdateCallback(new AlternatingSunState);
        sky->addChild(sun);
        const auto sprite = [](osg::Group& parent, int pass) {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
            osg::StateSet* spriteState = geometry->getOrCreateStateSet();
            spriteState->addUniform(new osg::Uniform("pass", pass));
            spriteState->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
            spriteState->setRenderBinDetails(RenderBin_SunGlare, "RenderBin");
            spriteState->setNestRenderBins(false);
            parent.addChild(geometry);
            return spriteState;
        };
        // The flash culls first, then the additive glare.
        osg::ref_ptr<osg::Group> flash = new osg::Group;
        osg::ref_ptr<SkyPush> push = new SkyPush;
        flash->addCullCallback(push);
        sun->addChild(flash);
        sprite(*flash, 4)->setTextureAttributeAndModes(
            0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 128 })), osg::StateAttribute::ON);
        osg::StateSet* glare = sprite(*sun, 6);
        glare->addUniform(new osg::Uniform("diffuseColor", osg::Vec4f(0.8f, 0.4f, 0.2f, 0.5f)));
        glare->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE));
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // Plain frames meet both states first; pushes come later.
        constexpr std::array<std::pair<bool, bool>, 6> paths{ { { false, false }, { false, false }, { true, false },
            { false, true }, { true, true }, { false, false } } };
        for (unsigned int frame = 0; frame < paths.size(); ++frame)
        {
            SCOPED_TRACE(frame);
            push->mScale = paths[frame].first;
            push->mState = paths[frame].second;
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mDraws, 2u);
            // The glare adds over the flash, in cull order.
            expectRgb(rendered, sTransparencyWidth / 2, sTransparencyHeight / 2, { 230, 179, 153 });
        }
    }

    TEST_F(MWRenderGpuSceneVk, clouds_cover_celestial_sprites)
    {
        Device& value = shared();

        for (const bool layers : { false, true })
        {
            SCOPED_TRACE(layers);
            for (const int pass : { 3, 4 })
            {
                SCOPED_TRACE(pass);
                Scene scene(value);
                const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
                osg::ref_ptr<osg::Program> program
                    = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
                ASSERT_NE(program, nullptr);
                osg::ref_ptr<osg::Group> sky = new osg::Group;
                osg::StateSet* state = sky->getOrCreateStateSet();
                state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
                state->setAttributeAndModes(program, osg::StateAttribute::ON);
                state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
                state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
                state->setMode(GL_BLEND, osg::StateAttribute::ON);
                state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
                state->addUniform(new osg::Uniform("diffuseMap", 0));
                const auto layer = [&]() {
                    osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                        osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
                    sky->addChild(geometry);
                    return geometry;
                };
                osg::ref_ptr<osg::Geometry> sprite = layer();
                osg::StateSet* spriteState = sprite->getOrCreateStateSet();
                spriteState->addUniform(new osg::Uniform("pass", pass));
                spriteState->addUniform(new osg::Uniform("opacity", 1.f));
                spriteState->setTextureAttributeAndModes(
                    0, makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 })), osg::StateAttribute::ON);
                if (pass == 3)
                {
                    spriteState->addUniform(new osg::Uniform("maskMap", sSkyMaskMapUnit));
                    spriteState->addUniform(new osg::Uniform("moonBlend", osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
                    spriteState->addUniform(new osg::Uniform("atmosphereFade", osg::Vec4f(0.f, 0.f, 0.f, 1.f)));
                    spriteState->setTextureAttributeAndModes(sSkyMaskMapUnit,
                        makeTexture(makePixels(1, 1, GL_RGBA, { 0, 0, 0, 255 })), osg::StateAttribute::ON);
                    spriteState->setAttributeAndModes(new osg::BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
                }
                osg::ref_ptr<osg::Geometry> clouds = layer();
                osg::ref_ptr<CloudUpdater> updater = new CloudUpdater;
                updater->setTexture(makeTexture(
                    makePixels(3, 1, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 128, 255, 255, 255, 0 })));
                updater->setEmissionColor(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
                updater->setOpacity(1.f);
                clouds->addUpdateCallback(updater);
                scene.mScene->capture(*sky, GpuProducer::Sky);
                osg::Group* root = scene.mScene->getNode();
                root->addChild(sky);
                osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
                for (unsigned int frame = 0; frame < 6; ++frame)
                {
                    SCOPED_TRACE(frame);
                    // Rising sprites follow both cloud state buffers' creation.
                    sprite->setNodeMask(frame < 2 ? 0 : ~0u);
                    cullFrame(*root, *view, frame);
                    scene.mScene->sealFrame(frame);
                    value.mRing->begin(frame % Vulkan::sFramesInFlight);
                    scene.mScene->setLayers(layers, sTransparencyWidth, sTransparencyHeight, VK_SAMPLE_COUNT_1_BIT);
                    value.mRing->submit({}, {});
                    value.mDevice->waitIdle();
                    const RenderedScene rendered
                        = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                    ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
                    if (frame >= 2)
                    {
                        expectRgb(rendered, 26, 16, { 255, 255, 255 });
                        expectRgb(rendered, 56, 16, { 255, 128, 128 });
                        expectRgb(rendered, 86, 16, { 255, 0, 0 });
                    }
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, batches_constant_sky_uniforms)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::StateSet> first = new osg::StateSet;
        first->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        first->setAttributeAndModes(program, osg::StateAttribute::ON);
        first->addUniform(new osg::Uniform("pass", 2));
        first->addUniform(new osg::Uniform("opacity", 0.5f));
        first->addUniform(new osg::Uniform("diffuseColor", osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
        osg::ref_ptr<osg::StateSet> second = new osg::StateSet(*first, osg::CopyOp::DEEP_COPY_UNIFORMS);
        EXPECT_NE(first->getUniform("opacity"), second->getUniform("opacity"));
        EXPECT_EQ(GpuSceneVkFixture::bucket(*scene.mScene, *first, *program),
            GpuSceneVkFixture::bucket(*scene.mScene, *second, *program));
    }

    TEST_F(MWRenderGpuSceneVk, blends_changing_cloud_layers)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        osg::StateSet* state = sky->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        state->addUniform(new osg::Uniform("diffuseMap", 0));

        const auto layer = [&]() {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
            sky->addChild(geometry);
            return geometry;
        };
        osg::ref_ptr<osg::Geometry> atmosphere = layer();
        atmosphere->getOrCreateStateSet()->addUniform(new osg::Uniform("pass", 0));
        atmosphere->getOrCreateStateSet()->addUniform(new osg::Uniform("diffuseColor", osg::Vec4f(0.f, 0.f, 1.f, 1.f)));
        osg::ref_ptr<osg::Geometry> current = layer();
        osg::ref_ptr<osg::Geometry> next = layer();
        osg::ref_ptr<CloudUpdater> currentUpdater = new CloudUpdater;
        osg::ref_ptr<CloudUpdater> nextUpdater = new CloudUpdater;
        currentUpdater->setTexture(makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 })));
        nextUpdater->setTexture(makeTexture(makePixels(1, 1, GL_RGBA, { 0, 255, 0, 255 })));
        currentUpdater->setEmissionColor(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        nextUpdater->setEmissionColor(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        current->addUpdateCallback(currentUpdater);
        next->addUpdateCallback(nextUpdater);
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const std::array<float, 8> blends{ 0.f, 0.f, 0.25f, 0.5f, 0.75f, 1.f, 0.75f, 0.25f };
        for (unsigned int frame = 0; frame < blends.size(); ++frame)
        {
            SCOPED_TRACE(frame);
            const float blend = blends[frame];
            currentUpdater->setOpacity(1.f - blend);
            nextUpdater->setOpacity(blend);
            next->setNodeMask(blend > 0.f ? ~0u : 0);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectRgb(rendered, sTransparencyWidth / 2, sTransparencyHeight / 2,
                { static_cast<unsigned char>(255.f * (1.f - blend) * (1.f - blend) + 0.5f),
                    static_cast<unsigned char>(255.f * blend + 0.5f),
                    static_cast<unsigned char>(255.f * blend * (1.f - blend) + 0.5f) });
        }
    }

    TEST_F(MWRenderGpuSceneVk, occludes_stars_with_moon)
    {
        Device& value = shared();

        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        osg::StateSet* state = sky->getOrCreateStateSet();
        state->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);

        const auto layer = [&](int pass, osg::Image* image) {
            osg::ref_ptr<osg::Geometry> geometry = osg::createTexturedQuadGeometry(
                osg::Vec3f(-80.f, -80.f, 0.f), osg::Vec3f(160.f, 0.f, 0.f), osg::Vec3f(0.f, 160.f, 0.f));
            osg::StateSet* layerState = geometry->getOrCreateStateSet();
            layerState->addUniform(new osg::Uniform("pass", pass));
            layerState->addUniform(new osg::Uniform("diffuseMap", 0));
            layerState->setTextureAttributeAndModes(0, makeTexture(image), osg::StateAttribute::ON);
            sky->addChild(geometry);
            return geometry;
        };
        osg::ref_ptr<osg::Geometry> stars = layer(1, makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        stars->getOrCreateStateSet()->addUniform(new osg::Uniform("opacity", 1.f));
        osg::ref_ptr<osg::Geometry> moon
            = layer(3, makePixels(3, 1, GL_RGBA, { 0, 0, 0, 0, 255, 0, 0, 255, 0, 0, 0, 0 }));
        osg::StateSet* moonState = moon->getOrCreateStateSet();
        moonState->addUniform(new osg::Uniform("maskMap", sSkyMaskMapUnit));
        moonState->addUniform(new osg::Uniform("moonBlend", osg::Vec4f(1.f, 1.f, 1.f, 1.f)));
        moonState->addUniform(new osg::Uniform("atmosphereFade", osg::Vec4f(0.f, 0.f, 0.f, 1.f)));
        moonState->setTextureAttributeAndModes(sSkyMaskMapUnit,
            makeTexture(makePixels(3, 1, GL_RGBA, { 0, 0, 0, 0, 0, 0, 0, 255, 0, 0, 0, 255 })),
            osg::StateAttribute::ON);
        moonState->setAttributeAndModes(new osg::BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));

        // Daylight creates the moon bucket before the stars appear.
        stars->setNodeMask(0);
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        const RenderedScene first = renderScene(value, scene, *view, 0, 0);
        ASSERT_EQ(first.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        ASSERT_EQ(first.mDraws, 1u);
        expectRgb(first, 26, 16, { 0, 0, 0 });
        expectRgb(first, 56, 16, { 255, 0, 0 });
        expectRgb(first, 86, 16, { 0, 0, 0 });

        stars->setNodeMask(~0u);
        for (unsigned int frame = 1; frame <= 3; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            ASSERT_EQ(rendered.mDraws, 2u);
            expectRgb(rendered, 26, 16, { 255, 255, 255 });
            expectRgb(rendered, 56, 16, { 255, 0, 0 });
            expectRgb(rendered, 86, 16, { 0, 0, 0 });
        }
    }

    TEST_F(MWRenderGpuSceneVk, seals_mutable_frames)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Geometry> geometry = makeTriangles(3, 0.f);
        geometry->setDataVariance(osg::Object::DYNAMIC);
        geometry->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(3);
        osg::ref_ptr<osg::Vec2Array> uv = new osg::Vec2Array(3);
        osg::ref_ptr<osg::UIntArray> materials = new osg::UIntArray(3);
        std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 0.f, 0.f, 1.f));
        std::fill(uv->begin(), uv->end(), osg::Vec2f(0.f, 0.f));
        std::fill(materials->begin(), materials->end(), 4u);
        geometry->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(0, uv);
        geometry->setVertexAttribArray(7, materials, osg::Array::BIND_PER_VERTEX);

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(geometry);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> firstView = makeCullView(*root);
        osg::ref_ptr<osgUtil::SceneView> secondView = makeCullView(*root);
        const auto cull = [&](osgUtil::SceneView& view, unsigned int frame) {
            view.getFrameStamp()->setFrameNumber(frame);
            view.cull();
        };

        std::vector<std::uint8_t> firstBytes;
        std::vector<std::uint32_t> firstIndices;
        ASSERT_TRUE(SceneUtil::packGeometry(*geometry, firstBytes, firstIndices));
        cull(*firstView, 4);
        cull(*secondView, 4);
        const auto firstLive = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(firstLive.size(), 1u);
        EXPECT_EQ(firstLive[0].mKind, GpuKind::Mesh);
        EXPECT_EQ(firstLive[0].mGeometry, geometry);
        scene.mScene->sealFrame(4);
        const auto first = GpuSceneVkFixture::sealed(*scene.mScene, 4);
        ASSERT_EQ(first.size(), 2u);
        ASSERT_NE(first[0], nullptr);
        EXPECT_EQ(first[0], first[1]);
        ASSERT_EQ(first[0]->mRanges.size(), 1u);
        EXPECT_EQ(first[0]->mVertices, firstBytes);
        EXPECT_EQ(first[0]->mIndices, firstIndices);
        const std::size_t sealedBytes = sizeof(GpuSceneVkFixture::Sealed) + first[0]->mVertices.capacity()
            + first[0]->mIndices.capacity() * sizeof(std::uint32_t)
            + first[0]->mRanges.capacity() * sizeof(first[0]->mRanges[0])
            + first[0]->mPoses.mMatrices.capacity() * sizeof(GpuSceneVkFixture::SkinMatrix)
            + first[0]->mPoses.mTasks.capacity() * sizeof(GpuSceneVkFixture::PoseTask);
        const GpuState state = scene.mScene->state();
        EXPECT_EQ(state.mSealedFrameCpuBytes, sealedBytes + state.mMaterialFrameCpuBytes);
        EXPECT_EQ(state.mCaptureBatchCount, 2u);
        EXPECT_EQ(state.mCaptureBatchCapacity, 2u);
        EXPECT_EQ(state.mCaptureEntryCapacity, 2u);
        const std::size_t captureBytes
            = state.mCaptureBatchCapacity * sizeof(std::shared_ptr<GpuSceneVkFixture::Capture>)
            + state.mCaptureBatchCount * sizeof(GpuSceneVkFixture::Capture)
            + state.mCaptureEntryCapacity * sizeof(GpuSceneVkFixture::Capture::Entry);
        EXPECT_GE(state.mViewCpuBytes, sealedBytes + state.mMaterialFrameCpuBytes + captureBytes);

        auto& positions = *static_cast<osg::Vec3Array*>(geometry->getVertexArray());
        auto& normals = *static_cast<osg::Vec3Array*>(geometry->getNormalArray());
        positions[0].x() = 20.f;
        normals[0] = { 0.f, 1.f, 0.f };
        (*colours)[0] = { 0.f, 1.f, 0.f, 1.f };
        (*uv)[0] = { 0.5f, 0.25f };
        (*materials)[0] = 9;
        geometry->removePrimitiveSet(0);
        osg::ref_ptr<osg::DrawElementsUInt> changed = new osg::DrawElementsUInt(GL_TRIANGLES);
        changed->push_back(2);
        changed->push_back(1);
        changed->push_back(0);
        geometry->addPrimitiveSet(changed);
        geometry->dirtyBound();
        std::vector<std::uint8_t> secondBytes;
        std::vector<std::uint32_t> secondIndices;
        ASSERT_TRUE(SceneUtil::packGeometry(*geometry, secondBytes, secondIndices));
        cull(*firstView, 5);
        const auto liveDynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(liveDynamic.size(), 1u);
        GpuSceneVkFixture::Dynamic persistent = liveDynamic[0];
        persistent.mGeometry = nullptr;
        persistent.mKind = GpuKind::Transform;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 5, std::move(persistent));
        scene.mScene->sealFrame(5);
        const auto second = GpuSceneVkFixture::sealed(*scene.mScene, 5);
        ASSERT_EQ(second.size(), 1u);
        ASSERT_NE(second[0], nullptr);
        EXPECT_EQ(second[0]->mVertices, secondBytes);
        EXPECT_EQ(second[0]->mIndices, secondIndices);
        EXPECT_NE(second[0]->mVertices, first[0]->mVertices);
        EXPECT_NE(second[0]->mIndices, first[0]->mIndices);
        const auto secondDynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(secondDynamic.size(), 2u);
        const auto mutableDynamic = std::find_if(secondDynamic.begin(), secondDynamic.end(),
            [](const auto& instance) { return instance.mKind == GpuKind::Mesh; });
        ASSERT_NE(mutableDynamic, secondDynamic.end());
        EXPECT_EQ(mutableDynamic->mSnapshot, 0u);

        (*changed)[0] = 1;
        (*changed)[1] = 0;
        (*changed)[2] = 2;
        cull(*firstView, 9);
        scene.mScene->sealFrame(9);
        const auto indexOnly = GpuSceneVkFixture::sealed(*scene.mScene, 9);
        ASSERT_EQ(indexOnly.size(), 1u);
        EXPECT_EQ(indexOnly[0]->mVertices, secondBytes);
        EXPECT_NE(indexOnly[0]->mIndices, secondIndices);

        positions[0].x() = 40.f;
        (*changed)[0] = 0;
        EXPECT_EQ(first[0]->mVertices, firstBytes);
        EXPECT_EQ(first[0]->mIndices, firstIndices);
        EXPECT_EQ(second[0]->mVertices, secondBytes);
        EXPECT_EQ(second[0]->mIndices, secondIndices);

        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        for (std::size_t slot = 0; slot < Vulkan::sFramesInFlight; ++slot)
        {
            device.mMutableVertices[slot].mHost = true;
            device.mMutableIndices[slot].mHost = true;
        }
        value.mRing->begin(1);
        scene.mScene->recordFrame(4, 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        value.mRing->begin(0);
        scene.mScene->recordFrame(5, 0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        value.mRing->pollRetired();
        const auto firstVertices = mapArena<std::uint8_t>(value, device.mMutableVertices[1], 0, firstBytes.size());
        const auto firstElements = mapArena<std::uint32_t>(value, device.mMutableIndices[1], 0, firstIndices.size());
        const auto secondVertices = mapArena<std::uint8_t>(value, device.mMutableVertices[0], 0, secondBytes.size());
        const auto secondElements = mapArena<std::uint32_t>(value, device.mMutableIndices[0], 0, secondIndices.size());
        EXPECT_TRUE(std::equal(firstVertices.begin(), firstVertices.end(), firstBytes.begin()));
        EXPECT_TRUE(std::equal(firstElements.begin(), firstElements.end(), firstIndices.begin()));
        EXPECT_TRUE(std::equal(secondVertices.begin(), secondVertices.end(), secondBytes.begin()));
        EXPECT_TRUE(std::equal(secondElements.begin(), secondElements.end(), secondIndices.begin()));
        EXPECT_EQ(device.dynamicRange(0, mutableDynamic->mBucket, GpuSceneVkFixture::DrawSource::Dynamic).second, 1u);
        EXPECT_EQ(device.dynamicRange(0, mutableDynamic->mBucket, GpuSceneVkFixture::DrawSource::Mutable).second, 1u);

        cull(*firstView, 6);
        scene.mScene->sealFrame(6);
        const std::vector<GpuSceneVkFixture::Dynamic> stale = GpuSceneVkFixture::dynamics(*scene.mScene, 6);
        ASSERT_EQ(stale.size(), 1u);
        scene.mScene->discardFrame(5);
        scene.mScene->discardFrame(6);
        scene.mScene->discardFrame(9);
        GpuSceneVkFixture::update(*scene.mScene, 10);
        osg::ref_ptr<osg::Geometry> replacement = makeTriangles(3, 100.f);
        const GpuScene::Id reused
            = GpuSceneVkFixture::reuseMesh(*scene.mScene, *geometry, stale[0].mMesh, *replacement);
        ASSERT_EQ(reused, stale[0].mMesh);
        EXPECT_NE(GpuSceneVkFixture::meshes(*scene.mScene)[reused].mGeneration, stale[0].mGeneration);
        cull(*firstView, 6);
        GpuSceneVkFixture::Dynamic staleInstance = stale[0];
        staleInstance.mGeometry = geometry;
        staleInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 6, std::move(staleInstance));
        scene.mScene->sealFrame(6);
        const auto staleSealed = GpuSceneVkFixture::sealed(*scene.mScene, 6);
        const auto staleRecorded = GpuSceneVkFixture::dynamics(*scene.mScene, 6);
        ASSERT_EQ(staleSealed.size(), 1u);
        ASSERT_NE(staleSealed[0], nullptr);
        ASSERT_EQ(staleRecorded.size(), 1u);
        ASSERT_LT(staleRecorded[0].mSnapshot, staleSealed[0]->mRanges.size());
        value.mRing->begin(1);
        scene.mScene->recordFrame(6, 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        ASSERT_EQ(device.mDynamicViews.size(), 1u);
        EXPECT_EQ(device.mDynamicViews[0].second, 0u);

        positions.resize(6, osg::Vec3f(2.f, 2.f, 0.f));
        normals.resize(6, osg::Vec3f(0.f, 0.f, 1.f));
        colours->resize(6, osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        uv->resize(6, osg::Vec2f(0.f, 0.f));
        materials->resize(6, 4u);
        geometry->removePrimitiveSet(0);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 6));
        geometry->dirtyBound();
        cull(*firstView, 7);
        GpuSceneVkFixture::Dynamic grownInstance = stale[0];
        grownInstance.mGeometry = geometry;
        grownInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 7, std::move(grownInstance));
        scene.mScene->sealFrame(7);
        const auto grown = GpuSceneVkFixture::sealed(*scene.mScene, 7);
        ASSERT_EQ(grown.size(), 1u);
        ASSERT_EQ(grown[0]->mRanges.size(), 1u);
        EXPECT_EQ(grown[0]->mRanges[0].mVertexCount, 6u);
        EXPECT_EQ(grown[0]->mRanges[0].mIndexCount, 6u);

        positions.resize(3);
        normals.resize(3);
        colours->resize(3);
        uv->resize(3);
        materials->resize(3);
        geometry->removePrimitiveSet(0);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
        geometry->dirtyBound();
        cull(*firstView, 8);
        GpuSceneVkFixture::Dynamic shrunkInstance = stale[0];
        shrunkInstance.mGeometry = geometry;
        shrunkInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 8, std::move(shrunkInstance));
        scene.mScene->sealFrame(8);
        const auto shrunk = GpuSceneVkFixture::sealed(*scene.mScene, 8);
        ASSERT_EQ(shrunk.size(), 1u);
        ASSERT_EQ(shrunk[0]->mRanges.size(), 1u);
        EXPECT_EQ(shrunk[0]->mRanges[0].mVertexCount, 3u);
        EXPECT_EQ(shrunk[0]->mRanges[0].mIndexCount, 3u);

        // Only triangles past the arrays, so nothing packs.
        geometry->removePrimitiveSet(0);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 3, 3));
        cull(*firstView, 10);
        GpuSceneVkFixture::Dynamic rejectedInstance = stale[0];
        rejectedInstance.mGeometry = geometry;
        rejectedInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 10, std::move(rejectedInstance));
        scene.mScene->sealFrame(10);
        const auto rejected = GpuSceneVkFixture::sealed(*scene.mScene, 10);
        ASSERT_EQ(rejected.size(), 1u);
        EXPECT_TRUE(rejected[0]->mRanges.empty());
        const auto rejectedDynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 10);
        ASSERT_EQ(rejectedDynamic.size(), 1u);
        EXPECT_EQ(rejectedDynamic[0].mSnapshot, GpuScene::sInvalid);

        positions.clear();
        normals.clear();
        colours->clear();
        uv->clear();
        materials->clear();
        geometry->removePrimitiveSet(0);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 0));
        cull(*firstView, 11);
        GpuSceneVkFixture::Dynamic emptyInstance = stale[0];
        emptyInstance.mGeometry = geometry;
        emptyInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 11, std::move(emptyInstance));
        scene.mScene->sealFrame(11);
        const auto empty = GpuSceneVkFixture::sealed(*scene.mScene, 11);
        ASSERT_EQ(empty.size(), 1u);
        EXPECT_TRUE(empty[0]->mRanges.empty());

        osg::ref_ptr<osg::Geometry> firstTopology = makeTriangles(3, 200.f);
        osg::ref_ptr<osg::Geometry> secondTopology = makeTriangles(3, 300.f);
        const bool firstBefore = std::less<const osg::Geometry*>{}(firstTopology.get(), secondTopology.get());
        osg::ref_ptr<osg::Geometry> partial = firstBefore ? firstTopology : secondTopology;
        osg::ref_ptr<osg::Geometry> neighbor = firstBefore ? secondTopology : firstTopology;
        partial->addPrimitiveSet(new osg::DrawArrays(GL_LINES, 0, 2));
        std::vector<std::uint8_t> neighborBytes;
        std::vector<std::uint32_t> neighborIndices;
        ASSERT_TRUE(SceneUtil::packGeometry(*neighbor, neighborBytes, neighborIndices));
        cull(*firstView, 12);
        GpuSceneVkFixture::Dynamic partialInstance = stale[0];
        partialInstance.mGeometry = partial;
        partialInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 12, std::move(partialInstance));
        GpuSceneVkFixture::Dynamic neighborInstance = stale[0];
        neighborInstance.mGeometry = neighbor;
        neighborInstance.mSnapshot = GpuScene::sInvalid;
        GpuSceneVkFixture::appendDynamic(*scene.mScene, 12, std::move(neighborInstance));
        scene.mScene->sealFrame(12);
        const auto survived = GpuSceneVkFixture::sealed(*scene.mScene, 12);
        ASSERT_EQ(survived.size(), 1u);
        ASSERT_EQ(survived[0]->mRanges.size(), 1u);
        EXPECT_EQ(survived[0]->mVertices, neighborBytes);
        EXPECT_EQ(survived[0]->mIndices, neighborIndices);
    }

    TEST_F(MWRenderGpuSceneVk, reuses_sealed_buffers)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Geometry> geometry = makeTriangles(3, 0.f);
        geometry->setDataVariance(osg::Object::DYNAMIC);
        geometry->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(geometry);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto seal = [&](unsigned int frame) {
            view->getFrameStamp()->setFrameNumber(frame);
            view->cull();
            scene.mScene->sealFrame(frame);
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
            return sealed.empty() ? nullptr : sealed.front();
        };

        const std::uint8_t* firstData = nullptr;
        {
            const auto first = seal(4);
            ASSERT_NE(first, nullptr);
            ASSERT_FALSE(first->mVertices.empty());
            firstData = first->mVertices.data();
        }
        scene.mScene->discardFrame(4);

        // A shorter frame reuses the buffer without stale bytes.
        auto& positions = *static_cast<osg::Vec3Array*>(geometry->getVertexArray());
        positions[0].x() = 20.f;
        geometry->removePrimitiveSet(0);
        osg::ref_ptr<osg::DrawElementsUInt> shorter = new osg::DrawElementsUInt(GL_TRIANGLES);
        for (const std::uint32_t index : { 2u, 1u, 0u })
            shorter->push_back(index);
        geometry->addPrimitiveSet(shorter);
        geometry->dirtyBound();
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        ASSERT_TRUE(SceneUtil::packGeometry(*geometry, bytes, indices));
        const auto second = seal(5);
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(second->mVertices.data(), firstData);
        EXPECT_EQ(second->mVertices, bytes);
        EXPECT_EQ(second->mIndices, indices);
    }

    TEST_F(MWRenderGpuSceneVk, freezes_auto_transform)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 0.25f);
        osg::ref_ptr<NifOsg::AutoTransform> transform
            = new NifOsg::AutoTransform(Nif::NiTransform::getIdentity(), NifOsg::AutoTransform::Mode::AlwaysFaceCamera);
        transform->addChild(surface.mRoot);
        scene.mScene->capture(*transform, GpuProducer::Animation);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(transform);
        osg::ref_ptr<osgUtil::SceneView> firstView = makeCullView(*root);
        osg::ref_ptr<osgUtil::SceneView> secondView = makeCullView(*root);
        firstView->setViewMatrixAsLookAt({ 0., 0., 80. }, {}, { 0., 1., 0. });
        secondView->setViewMatrixAsLookAt({ 80., 0., 0. }, {}, { 0., 0., 1. });

        cullFrame(*root, *firstView, 30);
        scene.mScene->sealFrame(30);
        cullFrame(*root, *secondView, 31);
        scene.mScene->sealFrame(31);
        const std::vector<GpuSceneVkFixture::Dynamic> first = GpuSceneVkFixture::dynamics(*scene.mScene, 30);
        const std::vector<GpuSceneVkFixture::Dynamic> second = GpuSceneVkFixture::dynamics(*scene.mScene, 31);
        ASSERT_EQ(first.size(), 1u);
        ASSERT_EQ(second.size(), 1u);
        EXPECT_EQ(first[0].mKind, GpuKind::Transform);
        EXPECT_EQ(second[0].mKind, GpuKind::Transform);

        const auto facing = [](const osg::Matrixf& matrix) {
            osg::Matrixf rotation(matrix);
            rotation.setTrans(0.f, 0.f, 0.f);
            osg::Vec3f result = osg::Vec3f(0.f, 0.f, 1.f) * rotation;
            result.normalize();
            return result;
        };
        const osg::Vec3f firstFacing = facing(first[0].mWorld);
        const osg::Vec3f secondFacing = facing(second[0].mWorld);
        EXPECT_NEAR(firstFacing.x(), 0.f, 0.0001f);
        EXPECT_NEAR(firstFacing.y(), 0.f, 0.0001f);
        EXPECT_NEAR(firstFacing.z(), 1.f, 0.0001f);
        EXPECT_NEAR(secondFacing.x(), 1.f, 0.0001f);
        EXPECT_NEAR(secondFacing.y(), 0.f, 0.0001f);
        EXPECT_NEAR(secondFacing.z(), 0.f, 0.0001f);
        EXPECT_NE(first[0].mWorld, second[0].mWorld);

        transform->setTranslation({ 40.f, 0.f, 0.f });
        const std::vector<GpuSceneVkFixture::Dynamic> retainedFirst = GpuSceneVkFixture::dynamics(*scene.mScene, 30);
        const std::vector<GpuSceneVkFixture::Dynamic> retainedSecond = GpuSceneVkFixture::dynamics(*scene.mScene, 31);
        ASSERT_EQ(retainedFirst.size(), 1u);
        ASSERT_EQ(retainedSecond.size(), 1u);
        EXPECT_EQ(retainedFirst[0].mWorld, first[0].mWorld);
        EXPECT_EQ(retainedSecond[0].mWorld, second[0].mWorld);
    }

    TEST_F(MWRenderGpuSceneVk, freezes_named_controllers)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface keySurface = makeSmallSurface(*program, 0.25f);
        TransparencySurface pathSurface = makeSmallSurface(*program, 0.4f);
        TransparencySurface rollSurface = makeSmallSurface(*program, 0.6f, 20.f);
        TransparencySurface lookSurface = makeSmallSurface(*program, 0.8f, 20.f);
        TransparencySurface control = makeSmallSurface(*program, 0.5f);

        const auto setup = [](Nif::NiTimeController& record) {
            record.mFlags = Nif::NiTimeController::Flag_Active;
            record.mFrequency = 1.f;
            record.mPhase = 0.f;
            record.mTimeStart = 0.f;
            record.mTimeStop = 0.5f;
        };
        const auto drive = [](SceneUtil::Controller& controller, const Nif::NiTimeController& record) {
            controller.setSource(std::make_shared<SceneUtil::FrameTimeSource>());
            controller.setFunction(std::make_shared<NifOsg::ControllerFunction>(&record));
        };

        Nif::NiKeyframeData keyData;
        keyData.mTranslations = std::make_shared<Nif::Vector3KeyMap>();
        keyData.mTranslations->mInterpolationType = Nif::InterpolationType_Linear;
        keyData.mTranslations->mKeys = {
            { 0.f, { osg::Vec3f(-40.f, -70.f, 0.f), {}, {} } },
            { 0.25f, { osg::Vec3f(0.f, -70.f, 0.f), {}, {} } },
            { 0.5f, { osg::Vec3f(40.f, -70.f, 0.f), {}, {} } },
        };
        Nif::NiKeyframeController keyRecord;
        setup(keyRecord);
        keyRecord.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        keyRecord.mData = Nif::NiKeyframeDataPtr(&keyData);
        osg::ref_ptr<NifOsg::KeyframeController> keyController = new NifOsg::KeyframeController(&keyRecord);
        drive(*keyController, keyRecord);
        osg::ref_ptr<NifOsg::MatrixTransform> key = new NifOsg::MatrixTransform(Nif::NiTransform::getIdentity());
        key->setUpdateCallback(keyController);
        key->addChild(keySurface.mRoot);

        Nif::NiPosData pathData;
        pathData.mKeyList = std::make_shared<Nif::Vector3KeyMap>();
        pathData.mKeyList->mInterpolationType = Nif::InterpolationType_Linear;
        pathData.mKeyList->mKeys = {
            { 0.f, { osg::Vec3f(-40.f, -30.f, 0.f), {}, {} } },
            { 0.5f, { osg::Vec3f(0.f, -30.f, 0.f), {}, {} } },
            { 1.f, { osg::Vec3f(40.f, -30.f, 0.f), {}, {} } },
        };
        Nif::NiFloatData percentData;
        percentData.mKeyList = std::make_shared<Nif::FloatKeyMap>();
        percentData.mKeyList->mInterpolationType = Nif::InterpolationType_Linear;
        percentData.mKeyList->mKeys = {
            { 0.f, { 0.f, 0.f, 0.f } },
            { 0.25f, { 0.5f, 0.f, 0.f } },
            { 0.5f, { 1.f, 0.f, 0.f } },
        };
        Nif::NiPathController pathRecord;
        setup(pathRecord);
        pathRecord.mPathFlags = 0;
        pathRecord.mPathData = Nif::NiPosDataPtr(&pathData);
        pathRecord.mPercentData = Nif::NiFloatDataPtr(&percentData);
        osg::ref_ptr<NifOsg::PathController> pathController = new NifOsg::PathController(&pathRecord);
        drive(*pathController, pathRecord);
        osg::ref_ptr<NifOsg::MatrixTransform> path = new NifOsg::MatrixTransform(Nif::NiTransform::getIdentity());
        path->setUpdateCallback(pathController);
        path->addChild(pathSurface.mRoot);

        Nif::NiFloatData rollData;
        rollData.mKeyList = std::make_shared<Nif::FloatKeyMap>();
        rollData.mKeyList->mInterpolationType = Nif::InterpolationType_Constant;
        rollData.mKeyList->mKeys = { { 0.f, { static_cast<float>(osg::PI / 30.), 0.f, 0.f } } };
        Nif::NiRollController rollRecord;
        setup(rollRecord);
        rollRecord.mInterpolator = Nif::NiInterpolatorPtr(nullptr);
        rollRecord.mData = Nif::NiFloatDataPtr(&rollData);
        osg::ref_ptr<NifOsg::RollController> rollController = new NifOsg::RollController(&rollRecord);
        drive(*rollController, rollRecord);
        osg::ref_ptr<NifOsg::MatrixTransform> roll = new NifOsg::MatrixTransform(Nif::NiTransform::getIdentity());
        roll->setUpdateCallback(rollController);
        roll->addChild(rollSurface.mRoot);
        osg::ref_ptr<osg::MatrixTransform> rollParent = new osg::MatrixTransform;
        rollParent->setMatrix(osg::Matrixd::translate(0.f, 20.f, 0.f));
        rollParent->addChild(roll);

        Nif::NiLookAtController lookRecord;
        setup(lookRecord);
        lookRecord.mLookAtFlags = Nif::NiLookAtController::Flag_Flip;
        osg::ref_ptr<NifOsg::LookAtController> lookController = new NifOsg::LookAtController(lookRecord);
        osg::ref_ptr<NifOsg::MatrixTransform> look = new NifOsg::MatrixTransform(Nif::NiTransform::getIdentity());
        look->setUpdateCallback(lookController);
        look->addChild(lookSurface.mRoot);
        osg::ref_ptr<osg::MatrixTransform> lookParent = new osg::MatrixTransform;
        lookParent->setMatrix(osg::Matrixd::translate(0.f, 60.f, 0.f));
        lookParent->addChild(look);
        osg::ref_ptr<osg::MatrixTransform> target = new osg::MatrixTransform;
        lookController->setTarget(target);

        osg::ref_ptr<osg::Group> animated = new osg::Group;
        animated->addChild(key);
        animated->addChild(path);
        animated->addChild(rollParent);
        animated->addChild(lookParent);
        animated->addChild(target);
        scene.mScene->capture(*animated, GpuProducer::Animation);

        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
        scene.mScene->appendInstances(
            *controlTemplate, osg::Matrixd::translate(80.f, 80.f, 0.f), 1.f, { 0.f, 1000.f }, false, controlInstances);
        ASSERT_EQ(controlInstances.size(), 1u);
        osg::ref_ptr<osg::Node> controlNode = scene.mScene->createChunk(std::move(controlInstances),
            osg::BoundingSphere(osg::Vec3f(80.f, 80.f, 0.f), 10.f), false, GpuProducer::Animation);
        ASSERT_NE(controlNode, nullptr);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(animated);
        root->addChild(controlNode);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        std::array<osg::Vec3f, 3> keyCenters;
        std::array<osg::Vec3f, 3> pathCenters;
        std::array<osg::Vec3f, 3> rollCenters;
        std::array<osg::Vec3f, 3> lookCenters;
        const std::array<osg::Vec3f, 3> targets{
            osg::Vec3f(100.f, 60.f, 0.f),
            osg::Vec3f(0.f, 160.f, 0.f),
            osg::Vec3f(-100.f, 60.f, 0.f),
        };
        for (std::size_t i = 0; i < targets.size(); ++i)
        {
            target->setMatrix(osg::Matrixd::translate(targets[i]));
            const unsigned int frame = 60 + static_cast<unsigned int>(i);
            cullFrame(*root, *view, frame, static_cast<double>(i) * 0.25);
            scene.mScene->sealFrame(frame);
            keyCenters[i] = key->getMatrix().getTrans();
            pathCenters[i] = path->getMatrix().getTrans();
            rollCenters[i] = osg::Vec3f(26.f, 0.f, 0.f) * roll->getMatrix() * rollParent->getMatrix();
            lookCenters[i] = osg::Vec3f(26.f, 0.f, 0.f) * look->getMatrix() * lookParent->getMatrix();
            EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, frame).size(), 4u);
        }

        const std::array<float, 3> x{ -40.f, 0.f, 40.f };
        for (std::size_t i = 0; i < x.size(); ++i)
        {
            EXPECT_NEAR(keyCenters[i].x(), x[i], 0.0001f);
            EXPECT_NEAR(keyCenters[i].y(), -70.f, 0.0001f);
            EXPECT_NEAR(pathCenters[i].x(), x[i], 0.0001f);
            EXPECT_NEAR(pathCenters[i].y(), -30.f, 0.0001f);
        }
        const std::array<osg::Vec3f, 3> expectedTurn{
            osg::Vec3f(26.f, 20.f, 0.f),
            osg::Vec3f(0.f, 46.f, 0.f),
            osg::Vec3f(-26.f, 20.f, 0.f),
        };
        const std::array<osg::Vec3f, 3> expectedLook{
            osg::Vec3f(26.f, 60.f, 0.f),
            osg::Vec3f(0.f, 86.f, 0.f),
            osg::Vec3f(-26.f, 60.f, 0.f),
        };
        for (std::size_t i = 0; i < expectedTurn.size(); ++i)
        {
            EXPECT_NEAR((rollCenters[i] - expectedTurn[i]).length(), 0.f, 0.0001f);
            EXPECT_NEAR((lookCenters[i] - expectedLook[i]).length(), 0.f, 0.0001f);
        }

        for (std::size_t i = 0; i < x.size(); ++i)
        {
            const RenderedScene rendered
                = renderScene(value, scene, *view, 60 + static_cast<unsigned int>(i), i % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectWorldAlpha(rendered, x[i], -70.f, 0.25f);
            expectWorldAlpha(rendered, x[i], -30.f, 0.4f);
            expectWorldAlpha(rendered, expectedTurn[i].x(), expectedTurn[i].y(), 0.6f);
            expectWorldAlpha(rendered, expectedLook[i].x(), expectedLook[i].y(), 0.8f);
            expectWorldAlpha(rendered, 80.f, 80.f, 0.5f);
            if (i != 0)
                expectWorldAlpha(rendered, -40.f, -70.f, 0.73f);
            if (i != 2)
                expectWorldAlpha(rendered, 40.f, -70.f, 0.73f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, captures_generic_billboards)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeSmallSurface(*program, 0.25f);
        osg::ref_ptr<CullMatrixWitness> witness = new CullMatrixWitness;
        surface.mGeometry->setCullCallback(witness);

        osg::ref_ptr<osg::Billboard> billboard = new osg::Billboard;
        billboard->setMode(osg::Billboard::AXIAL_ROT);
        ASSERT_TRUE(billboard->addDrawable(surface.mGeometry, osg::Vec3f(-30.f, 0.f, 0.f)));
        ASSERT_TRUE(billboard->addDrawable(surface.mGeometry, osg::Vec3f(30.f, 0.f, 0.f)));
        EXPECT_EQ(scene.mScene->extract(*billboard, ~0u, false), nullptr);
        scene.mScene->capture(*billboard, GpuProducer::Animation);

        osg::ref_ptr<osg::MatrixTransform> parent = new osg::MatrixTransform;
        parent->setMatrix(osg::Matrixd::translate(10.f, 20.f, 0.f));
        parent->addChild(billboard);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(parent);

        const std::array<osg::Vec3f, 2> eyes{
            osg::Vec3f(0.f, -100.f, 0.f),
            osg::Vec3f(100.f, 0.f, 0.f),
        };
        osg::ref_ptr<osgUtil::SceneView> firstView = makeCullView(*root);
        osg::ref_ptr<osgUtil::SceneView> secondView = makeCullView(*root);
        firstView->setCullVisitor(GpuScene::makeCullVisitor());
        secondView->setCullVisitor(GpuScene::makeCullVisitor());
        firstView->setViewMatrixAsLookAt(eyes[0], {}, { 0.f, 0.f, 1.f });
        secondView->setViewMatrixAsLookAt(eyes[1], {}, { 0.f, 0.f, 1.f });

        cullFrame(*root, *firstView, 70);
        scene.mScene->sealFrame(70);
        cullFrame(*root, *secondView, 71);
        scene.mScene->sealFrame(71);
        billboard->setPosition(0, osg::Vec3f(-80.f, 0.f, 0.f));
        billboard->setPosition(1, osg::Vec3f(80.f, 0.f, 0.f));

        ASSERT_EQ(witness->mMatrices.size(), 4u);
        const auto expectMatrix = [](const osg::Matrixf& actual, const osg::Matrixf& expected) {
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    EXPECT_NEAR(actual(row, column), expected(row, column), 0.0001f);
        };
        const osg::Matrixf firstParent(parent->getMatrix() * firstView->getViewMatrix());
        const osg::Matrixf secondParent(parent->getMatrix() * secondView->getViewMatrix());
        expectMatrix(witness->mMatrices[0], firstParent);
        expectMatrix(witness->mMatrices[1], firstParent);
        expectMatrix(witness->mMatrices[2], secondParent);
        expectMatrix(witness->mMatrices[3], secondParent);

        const std::array<osg::Vec3f, 2> centers{
            osg::Vec3f(-20.f, 20.f, 0.f),
            osg::Vec3f(40.f, 20.f, 0.f),
        };
        const auto expectFrame = [&](unsigned int frame, const osg::Vec3f& eye) {
            const std::vector<GpuSceneVkFixture::Dynamic> dynamics = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            ASSERT_EQ(dynamics.size(), centers.size());
            for (std::size_t i = 0; i < dynamics.size(); ++i)
            {
                SCOPED_TRACE(i);
                EXPECT_EQ(dynamics[i].mKind, GpuKind::Transform);
                EXPECT_EQ(dynamics[i].mProducer, GpuProducer::Animation);
                EXPECT_NEAR((dynamics[i].mCenter + eye - centers[i]).length(), 0.f, 0.0001f);
                osg::Matrixf rotation(dynamics[i].mWorld);
                rotation.setTrans(0.f, 0.f, 0.f);
                osg::Vec3f facing = osg::Vec3f(0.f, -1.f, 0.f) * rotation;
                facing.z() = 0.f;
                facing.normalize();
                osg::Vec3f expected = eye - centers[i];
                expected.z() = 0.f;
                expected.normalize();
                EXPECT_GT(facing * expected, 0.9999f);
            }
            EXPECT_EQ(dynamics[0].mMesh, dynamics[1].mMesh);
            EXPECT_NE(dynamics[0].mWorld, dynamics[1].mWorld);
        };
        expectFrame(70, eyes[0]);
        expectFrame(71, eyes[1]);
    }

    TEST_F(MWRenderGpuSceneVk, evicts_capture_paths)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 0.25f);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        std::vector<osg::ref_ptr<osg::MatrixTransform>> paths;
        for (int i = 0; i < 5; ++i)
        {
            osg::ref_ptr<osg::MatrixTransform> path = new osg::MatrixTransform;
            path->setMatrix(osg::Matrixd::translate(-80.f + i * 40.f, 0.f, 0.f));
            path->getOrCreateStateSet()->addUniform(new osg::Uniform("pathMarker", i));
            path->addChild(surface.mGeometry);
            captured->addChild(path);
            paths.push_back(std::move(path));
        }
        scene.mScene->capture(*captured, GpuProducer::Animation);
        ASSERT_NE(dynamic_cast<GpuCaptureCallback*>(surface.mGeometry->getCullCallback()), nullptr);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 30);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 30).size(), 5u);
        scene.mScene->sealFrame(30);

        ASSERT_TRUE(captured->removeChildren(1, 4));
        cullFrame(*root, *view, 31);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 31).size(), 1u);
        scene.mScene->sealFrame(31);
        osg::observer_ptr<const osg::Geometry> held = surface.mGeometry.get();
        ASSERT_TRUE(root->removeChild(captured));
        captured = nullptr;
        paths.clear();
        surface.mRoot = nullptr;
        surface.mGeometry = nullptr;
        surface.mUpdater = nullptr;
        EXPECT_TRUE(held.valid());

        const RenderedScene first = renderScene(value, scene, *view, 30, 0);
        ASSERT_EQ(first.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        for (const float x : { -80.f, -40.f, 0.f, 40.f, 80.f })
            expectWorldAlpha(first, x, 0.f, 0.25f);
        EXPECT_TRUE(held.valid());

        const RenderedScene second = renderScene(value, scene, *view, 31, 1);
        ASSERT_EQ(second.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(second, -80.f, 0.f, 0.25f);
        for (const float x : { -40.f, 0.f, 40.f, 80.f })
            expectWorldAlpha(second, x, 0.f, 0.73f);
        GpuSceneVkFixture::update(*scene.mScene, 33);
        EXPECT_FALSE(held.valid());
    }

    TEST_F(MWRenderGpuSceneVk, renders_cold_capture)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -72.f, 0.25f);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        GpuScene::Id mesh = GpuScene::sInvalid;
        std::uint32_t generation = 0;
        GpuScene::Id material = GpuScene::sInvalid;
        for (unsigned int frame = 0; frame < 3; ++frame)
        {
            cullFrame(*root, *view, frame);
            const std::vector<GpuSceneVkFixture::Dynamic> dynamic = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            ASSERT_EQ(dynamic.size(), 1u);
            EXPECT_EQ(dynamic[0].mKind, GpuKind::Transform);
            EXPECT_NE(dynamic[0].mMesh, GpuScene::sInvalid);
            EXPECT_NE(dynamic[0].mMaterial, GpuScene::sInvalid);
            if (frame == 0)
            {
                mesh = dynamic[0].mMesh;
                generation = dynamic[0].mGeneration;
                material = dynamic[0].mMaterial;
                const GpuSceneVkFixture::Pending captured = GpuSceneVkFixture::material(*scene.mScene, material);
                EXPECT_FLOAT_EQ(captured.mRecord.mDiffuse[3], 0.25f);
                EXPECT_FLOAT_EQ(captured.mRecord.mAlpha, 1.f);
                EXPECT_FLOAT_EQ(captured.mRecord.mActorFade, 1.f);
            }
            else
            {
                EXPECT_EQ(dynamic[0].mMesh, mesh);
                EXPECT_EQ(dynamic[0].mGeneration, generation);
                EXPECT_EQ(dynamic[0].mMaterial, material);
            }
            expectNoBatches(*scene.mScene);
            scene.mScene->sealFrame(frame);
            expectColdFrame(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        }
    }

    TEST_F(MWRenderGpuSceneVk, captures_insert_effects)
    {
        Device& value = shared();

        class InsertAnimation : public Animation
        {
        public:
            InsertAnimation(osg::Group& insert, osg::Group& root)
                : Animation(MWWorld::Ptr{}, &insert, nullptr)
            {
                mObjectRoot = &root;
            }
        };

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface body = makeColdSurface(*program, -72.f, 0.25f);
        TransparencySurface effect = makeColdSurface(*program, 56.f, 0.5f);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> insert = new SceneUtil::PositionAttitudeTransform;
        insert->addChild(body.mRoot);
        // Animation::addEffect parents bone-less effects to the insert node.
        EffectParams params;
        params.mAnimTime = std::make_shared<EffectAnimationTime>();
        params.mMaxControllerLength = 10.f;
        params.mLoop = true;
        osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
        transform->addUpdateCallback(new UpdateVfxCallback(params));
        effect.mRoot->setNodeMask(Mask_Effect);
        transform->addChild(effect.mRoot);
        insert->addChild(transform);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(insert);

        auto animation = std::make_unique<InsertAnimation>(*insert, *body.mRoot);
        animation->setGpuScene(scene.mScene.get());
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(body.mGeometry->getCullCallback()), nullptr);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(effect.mGeometry->getCullCallback()), nullptr);

        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        const std::vector<GpuSceneVkFixture::Dynamic> dynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        EXPECT_EQ(dynamic.size(), 2u);
        EXPECT_EQ(std::count_if(dynamic.begin(), dynamic.end(),
                      [](const GpuSceneVkFixture::Dynamic& entry) { return entry.mProducer == GpuProducer::Effect; }),
            1);
        scene.mScene->sealFrame(0);
        const RenderedScene rendered = renderScene(value, scene, *view, 0, 0);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(rendered, 22, 16, 0.25f);
        expectAlpha(rendered, 40, 16, 0.73f);
        expectAlpha(rendered, 94, 16, 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, retains_hidden_capture_material)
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
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 }));
        TransparencySurface surface
            = makeSurface(*program, texture, -72.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(surface);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0);
        GpuScene::Id mesh = GpuScene::sInvalid;
        std::uint32_t generation = 0;
        GpuScene::Id material = GpuScene::sInvalid;
        {
            const std::vector<GpuSceneVkFixture::Dynamic> first = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
            ASSERT_EQ(first.size(), 1u);
            mesh = first[0].mMesh;
            generation = first[0].mGeneration;
            material = first[0].mMaterial;
        }
        scene.mScene->sealFrame(0);
        const RenderedScene initial = renderScene(value, scene, *view, 0, 0);
        ASSERT_EQ(initial.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectRgb(initial, 22, 16, { 255, 0, 0 });
        EXPECT_EQ(initial.mDraws, 1u);
        const GpuState resident = scene.mScene->state();
        ASSERT_EQ(resident.mMaterials, 1u);
        const std::size_t evictions = resident.mTextureEvictions;

        surface.mRoot->setNodeMask(0);
        RenderedScene hidden;
        for (unsigned int frame = 1; frame <= 5; ++frame)
        {
            cullFrame(*root, *view, frame);
            EXPECT_TRUE(GpuSceneVkFixture::dynamics(*scene.mScene, frame).empty());
            scene.mScene->sealFrame(frame);
            hidden = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        }
        ASSERT_EQ(hidden.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectRgb(hidden, 22, 16, { 0, 0, 0 });
        EXPECT_EQ(hidden.mDraws, 0u);
        EXPECT_EQ(scene.mScene->state().mMaterials, 1u);
        EXPECT_EQ(scene.mScene->state().mTextureEvictions, evictions);

        surface.mRoot->setNodeMask(~0u);
        cullFrame(*root, *view, 6);
        {
            const std::vector<GpuSceneVkFixture::Dynamic> restored = GpuSceneVkFixture::dynamics(*scene.mScene, 6);
            ASSERT_EQ(restored.size(), 1u);
            EXPECT_EQ(restored[0].mMesh, mesh);
            EXPECT_EQ(restored[0].mGeneration, generation);
            EXPECT_EQ(restored[0].mMaterial, material);
        }
        scene.mScene->sealFrame(6);
        const RenderedScene shown = renderScene(value, scene, *view, 6, 0);
        ASSERT_EQ(shown.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectRgb(shown, 22, 16, { 255, 0, 0 });
        EXPECT_EQ(shown.mDraws, 1u);
        EXPECT_EQ(scene.mScene->state().mTextureEvictions, evictions);

        ASSERT_TRUE(root->removeChild(surface.mRoot));
        surface.mRoot = nullptr;
        surface.mGeometry = nullptr;
        surface.mUpdater = nullptr;
        for (unsigned int frame = 7; frame <= 12; ++frame)
        {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        }
        EXPECT_EQ(scene.mScene->state().mMaterials, 0u);
        EXPECT_EQ(scene.mScene->state().mTextureEvictions, evictions + 1);
    }

    TEST_F(MWRenderGpuSceneVk, retains_capture_lifecycle)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface old = makeColdSurface(*program, -12.f, 0.25f);
        osg::ref_ptr<osg::Group> slot = new osg::Group;
        slot->addChild(old.mRoot);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> transform = new SceneUtil::PositionAttitudeTransform;
        transform->addChild(slot);
        scene.mScene->capture(*transform, GpuProducer::Animation);
        osg::Callback* const callback = old.mGeometry->getCullCallback();
        ASSERT_NE(dynamic_cast<GpuCaptureCallback*>(callback), nullptr);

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
        root->addChild(transform);
        root->addChild(controlChunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 0).size(), 1u);
        slot->setNodeMask(0);
        cullFrame(*root, *view, 1);
        EXPECT_TRUE(GpuSceneVkFixture::dynamics(*scene.mScene, 1).empty());
        slot->setNodeMask(~0u);
        cullFrame(*root, *view, 2);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 2).size(), 1u);

        ASSERT_TRUE(slot->removeChild(old.mRoot));
        cullFrame(*root, *view, 3);
        EXPECT_TRUE(GpuSceneVkFixture::dynamics(*scene.mScene, 3).empty());
        slot->addChild(old.mRoot);
        scene.mScene->capture(*transform, GpuProducer::Animation);
        EXPECT_EQ(old.mGeometry->getCullCallback(), callback);

        transform->setPosition({ -40.f, 0.f, 0.f });
        transform->setAttitude(osg::Quat(osg::DegreesToRadians(180.f), osg::Vec3f(1.f, 0.f, 0.f)));
        transform->setScale({ 0.5f, 0.5f, 0.5f });
        osg::Matrix oldWorld = osg::Matrix::identity();
        transform->computeLocalToWorldMatrix(oldWorld, nullptr);
        cullFrame(*root, *view, 4);
        const std::vector<GpuSceneVkFixture::Dynamic> oldFrame = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(oldFrame.size(), 1u);
        EXPECT_EQ(oldFrame[0].mWorld, osg::Matrixf(oldWorld));
        EXPECT_EQ(oldFrame[0].mKind, GpuKind::Transform);
        ASSERT_LT(oldFrame[0].mMesh, GpuSceneVkFixture::meshes(*scene.mScene).size());
        EXPECT_EQ(GpuSceneVkFixture::meshes(*scene.mScene)[oldFrame[0].mMesh].mGeometry, old.mGeometry);
        EXPECT_EQ(GpuSceneVkFixture::meshes(*scene.mScene)[oldFrame[0].mMesh].mGeneration, oldFrame[0].mGeneration);
        scene.mScene->sealFrame(4);

        TransparencySurface replacement = makeColdSurface(*program, -12.f, 0.75f);
        ASSERT_TRUE(slot->removeChild(old.mRoot));
        slot->addChild(replacement.mRoot);
        scene.mScene->capture(*transform, GpuProducer::Animation);
        ASSERT_NE(dynamic_cast<GpuCaptureCallback*>(replacement.mGeometry->getCullCallback()), nullptr);
        EXPECT_NE(replacement.mGeometry->getCullCallback(), callback);
        transform->setPosition({ -10.f, 0.f, 0.f });
        transform->setAttitude(osg::Quat(osg::DegreesToRadians(30.f), osg::Vec3f(0.f, 1.f, 0.f)));
        transform->setScale({ 0.75f, 0.75f, 0.75f });
        osg::Matrix newWorld = osg::Matrix::identity();
        transform->computeLocalToWorldMatrix(newWorld, nullptr);
        cullFrame(*root, *view, 5);
        const std::vector<GpuSceneVkFixture::Dynamic> newFrame = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(newFrame.size(), 1u);
        EXPECT_EQ(newFrame[0].mWorld, osg::Matrixf(newWorld));
        EXPECT_EQ(newFrame[0].mKind, GpuKind::Transform);
        EXPECT_NE(std::pair(oldFrame[0].mMesh, oldFrame[0].mGeneration),
            std::pair(newFrame[0].mMesh, newFrame[0].mGeneration));
        ASSERT_LT(newFrame[0].mMesh, GpuSceneVkFixture::meshes(*scene.mScene).size());
        EXPECT_EQ(GpuSceneVkFixture::meshes(*scene.mScene)[newFrame[0].mMesh].mGeometry, replacement.mGeometry);
        EXPECT_EQ(GpuSceneVkFixture::meshes(*scene.mScene)[newFrame[0].mMesh].mGeneration, newFrame[0].mGeneration);
        scene.mScene->sealFrame(5);

        for (unsigned int frame = 0; frame < 4; ++frame)
            scene.mScene->discardFrame(frame);
        GpuSceneVkFixture::update(*scene.mScene, 6);
        const GpuState queued = scene.mScene->state();
        EXPECT_EQ(queued.mCaptureBatchCount, 2u);
        EXPECT_GE(queued.mCaptureBatchCapacity, queued.mCaptureBatchCount);
        EXPECT_EQ(queued.mCaptureEntryCapacity, 2u);
        osg::observer_ptr<const osg::Geometry> heldOld = old.mGeometry.get();
        old.mRoot = nullptr;
        old.mGeometry = nullptr;
        old.mUpdater = nullptr;
        EXPECT_TRUE(heldOld.valid());
        const std::vector<GpuSceneVkFixture::Dynamic> retainedOld = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        const std::vector<GpuSceneVkFixture::Dynamic> retainedNew = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(retainedOld.size(), 1u);
        ASSERT_EQ(retainedNew.size(), 1u);
        EXPECT_EQ(retainedOld[0].mWorld, osg::Matrixf(oldWorld));
        EXPECT_EQ(retainedOld[0].mMesh, oldFrame[0].mMesh);
        EXPECT_EQ(retainedOld[0].mGeneration, oldFrame[0].mGeneration);
        EXPECT_EQ(retainedNew[0].mWorld, osg::Matrixf(newWorld));
        EXPECT_EQ(retainedNew[0].mMesh, newFrame[0].mMesh);
        EXPECT_EQ(retainedNew[0].mGeneration, newFrame[0].mGeneration);

        const RenderedScene oldRendered = renderScene(value, scene, *view, 4, 0);
        ASSERT_EQ(oldRendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(oldRendered, 34, 16, 0.25f);
        expectAlpha(oldRendered, 50, 16, 0.73f);
        expectAlpha(oldRendered, 94, 16, 0.5f);
        EXPECT_EQ(oldRendered.mDraws, 2u);
        EXPECT_TRUE(heldOld.valid());

        GpuSceneVkFixture::update(*scene.mScene, 7);
        EXPECT_FALSE(heldOld.valid());
        EXPECT_EQ(scene.mScene->state().mCaptureBatchCount, 1u);

        const RenderedScene newRendered = renderScene(value, scene, *view, 5, 1);
        ASSERT_EQ(newRendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(newRendered, 34, 16, 0.73f);
        expectAlpha(newRendered, 50, 16, 0.75f);
        expectAlpha(newRendered, 94, 16, 0.5f);
        EXPECT_EQ(newRendered.mDraws, 2u);
        GpuSceneVkFixture::update(*scene.mScene, 8);
        EXPECT_EQ(scene.mScene->state().mCaptureBatchCount, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, renders_cold_mutable)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -72.f, 0.25f);
        surface.mGeometry->setDataVariance(osg::Object::DYNAMIC);
        scene.mScene->capture(*surface.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(surface.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 0);
        const std::vector<GpuSceneVkFixture::Dynamic> live = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        ASSERT_EQ(live.size(), 1u);
        EXPECT_EQ(live[0].mKind, GpuKind::Mesh);
        EXPECT_EQ(live[0].mGeometry, surface.mGeometry);
        EXPECT_EQ(live[0].mSnapshot, GpuScene::sInvalid);
        EXPECT_NE(live[0].mMesh, GpuScene::sInvalid);
        EXPECT_NE(live[0].mMaterial, GpuScene::sInvalid);
        expectNoBatches(*scene.mScene);
        scene.mScene->sealFrame(0);

        const std::vector<GpuSceneVkFixture::Dynamic> sealedDynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 0);
        ASSERT_EQ(sealedDynamic.size(), 1u);
        ASSERT_EQ(sealed.size(), 1u);
        ASSERT_NE(sealed[0], nullptr);
        EXPECT_EQ(sealedDynamic[0].mGeometry, nullptr);
        ASSERT_LT(sealedDynamic[0].mSnapshot, sealed[0]->mRanges.size());
        EXPECT_FALSE(sealed[0]->mVertices.empty());
        EXPECT_FALSE(sealed[0]->mIndices.empty());
        EXPECT_FALSE(sealed[0]->mRanges.empty());

        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const VkBuffer commonVertex = device.mVertex.mBuffer;
        const VkBuffer commonIndex = device.mIndex.mBuffer;
        expectColdFrame(value, scene, *view, 0, 0);
        RecordProperty("common_vertex_before", std::to_string(Vulkan::objectHandle(commonVertex)));
        RecordProperty("common_index_before", std::to_string(Vulkan::objectHandle(commonIndex)));
        RecordProperty("common_vertex_after", std::to_string(Vulkan::objectHandle(device.mVertex.mBuffer)));
        RecordProperty("common_index_after", std::to_string(Vulkan::objectHandle(device.mIndex.mBuffer)));
        RecordProperty("mutable_vertex", std::to_string(Vulkan::objectHandle(device.mMutableVertices[0].mBuffer)));
        RecordProperty("mutable_index", std::to_string(Vulkan::objectHandle(device.mMutableIndices[0].mBuffer)));
        EXPECT_EQ(device.mMutableSlot, 0u);
        EXPECT_NE(device.mMutableVertices[0].mBuffer, VK_NULL_HANDLE);
        EXPECT_NE(device.mMutableIndices[0].mBuffer, VK_NULL_HANDLE);
    }

    TEST_F(MWRenderGpuSceneVk, reseals_mutable_meshes_exactly)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        std::vector<TransparencySurface> surfaces;
        const auto add = [&](osg::Group& parent, float left) {
            surfaces.push_back(makeColdSurface(*program, left, 0.25f));
            surfaces.back().mGeometry->setDataVariance(osg::Object::DYNAMIC);
            scene.mScene->capture(*surfaces.back().mRoot, GpuProducer::Animation);
            parent.addChild(surfaces.back().mRoot);
        };
        osg::Group* root = scene.mScene->getNode();
        for (int i = 0; i < 3; ++i)
            add(*root, -72.f + 30.f * static_cast<float>(i));
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        std::size_t checked = 0;
        for (unsigned int frame = 1; frame < 14; ++frame)
        {
            SCOPED_TRACE(frame);
            // One mesh moves, one leaves and one arrives.
            if (frame == 5 || frame == 6)
            {
                auto& positions = static_cast<osg::Vec3Array&>(*surfaces[1].mGeometry->getVertexArray());
                positions[0].z() += 0.5f;
                positions.dirty();
            }
            if (frame == 8)
                root->removeChild(surfaces[2].mRoot);
            if (frame == 10)
                add(*root, 40.f);
            cullFrame(*root, *view, frame);
            const std::vector<GpuSceneVkFixture::Dynamic> live = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            scene.mScene->sealFrame(frame);
            const std::vector<GpuSceneVkFixture::Dynamic> sealedDynamic
                = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
            ASSERT_EQ(sealed.size(), 1u);
            ASSERT_EQ(live.size(), sealedDynamic.size());
            for (std::size_t i = 0; i < live.size(); ++i)
            {
                if (live[i].mKind != GpuKind::Mesh)
                    continue;
                ASSERT_LT(sealedDynamic[i].mSnapshot, sealed[0]->mRanges.size());
                const auto& range = sealed[0]->mRanges[sealedDynamic[i].mSnapshot];
                std::vector<std::uint8_t> vertices;
                std::vector<std::uint32_t> indices;
                ASSERT_TRUE(SceneUtil::packGeometry(*live[i].mGeometry, vertices, indices));
                ASSERT_EQ(range.mVertexCount * sizeof(SceneUtil::PackedVertex), vertices.size());
                ASSERT_EQ(range.mIndexCount, indices.size());
                EXPECT_EQ(
                    std::memcmp(sealed[0]->mVertices.data() + range.mFirstVertex * sizeof(SceneUtil::PackedVertex),
                        vertices.data(), vertices.size()),
                    0);
                EXPECT_TRUE(
                    std::equal(indices.begin(), indices.end(), sealed[0]->mIndices.begin() + range.mFirstIndex));
                ++checked;
            }
            // A dropped frame hands its buffers to the next seal.
            scene.mScene->discardFrame(frame);
        }
        EXPECT_EQ(checked, 37u);
    }

    TEST_F(MWRenderGpuSceneVk, retires_static_capture)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface captured = makeColdSurface(*program, -72.f, 0.25f);
        TransparencySurface control = makeColdSurface(*program, 56.f, 0.5f);
        scene.mScene->capture(*captured.mRoot, GpuProducer::Animation);

        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> controlInstances;
        scene.mScene->appendInstances(
            *controlTemplate, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, controlInstances);
        ASSERT_EQ(controlInstances.size(), 1u);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(controlInstances), control.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured.mRoot);
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 0);
        const std::vector<GpuSceneVkFixture::Dynamic> first = GpuSceneVkFixture::dynamics(*scene.mScene, 0);
        ASSERT_EQ(first.size(), 1u);
        EXPECT_EQ(first[0].mKind, GpuKind::Transform);
        scene.mScene->sealFrame(0);

        const RenderedScene initial = renderScene(value, scene, *view, 0, 0);
        ASSERT_EQ(initial.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(initial, 22, 16, 0.25f);
        expectAlpha(initial, 50, 16, 0.73f);
        expectAlpha(initial, 94, 16, 0.5f);
        EXPECT_EQ(initial.mDraws, 2u);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        EXPECT_GT(device.mBatchCount, 0u);
        EXPECT_GT(device.mCommandCount, 0u);

        ASSERT_TRUE(root->removeChild(chunk));
        chunk = nullptr;
        for (unsigned int frame = 1; frame < 4; ++frame)
        {
            cullFrame(*root, *view, frame);
            const std::vector<GpuSceneVkFixture::Dynamic> dynamic = GpuSceneVkFixture::dynamics(*scene.mScene, frame);
            ASSERT_EQ(dynamic.size(), 1u);
            EXPECT_EQ(dynamic[0].mMesh, first[0].mMesh);
            EXPECT_EQ(dynamic[0].mGeneration, first[0].mGeneration);
            EXPECT_EQ(dynamic[0].mMaterial, first[0].mMaterial);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectAlpha(rendered, 22, 16, 0.25f);
            expectAlpha(rendered, 94, 16, 0.73f);
            EXPECT_EQ(rendered.mDraws, frame == 1 ? 2u : 1u);
        }

        EXPECT_EQ(scene.mScene->state().mChunks, 0u);
        EXPECT_GT(device.mBatchCount, 0u);
        EXPECT_EQ(device.mCommandCount, 0u);
        const auto& buckets = GpuSceneVkFixture::buckets(*scene.mScene);
        EXPECT_TRUE(
            std::all_of(buckets.begin(), buckets.end(), [](const auto& bucket) { return bucket.mCommandCount == 0; }));

        view->setViewMatrix(osg::Matrixd::translate(-24.f, 0.f, 0.f));
        cullFrame(*root, *view, 4);
        const std::vector<GpuSceneVkFixture::Dynamic> shifted = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(shifted.size(), 1u);
        EXPECT_EQ(shifted[0].mMesh, first[0].mMesh);
        EXPECT_EQ(shifted[0].mGeneration, first[0].mGeneration);
        EXPECT_EQ(shifted[0].mMaterial, first[0].mMaterial);
        scene.mScene->sealFrame(4);
        const RenderedScene final = renderScene(value, scene, *view, 4, 0);
        ASSERT_EQ(final.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(final, 9, 16, 0.25f);
        expectAlpha(final, 22, 16, 0.73f);
        expectAlpha(final, 80, 16, 0.73f);
        EXPECT_EQ(final.mDraws, 1u);

        const GpuState state = scene.mScene->state();
        EXPECT_EQ(state.mChunks, 0u);
        ASSERT_EQ(state.mViews.size(), 1u);
        EXPECT_EQ(state.mViews[0].mCommands, 0u);
        EXPECT_EQ(state.mViews[0].mDynamic, 1u);
        EXPECT_EQ(state.mViews[0].mDynamicCommands, 1u);
    }

    TEST_F(MWRenderGpuSceneVk, lists_views_in_dispatch_order)
    {
        Device& value = shared();

        Scene scene(value, shadowDefines(1));
        scene.mScene->setCasterPrograms(casterPrograms(scene));
        ShadowFixture fixture = makeShadowFixture(scene, nullptr, true);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        const std::optional<ShadowViews> views = captureShadowViews(*fixture.mView, *fixture.mCascade);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(1);
        const Vulkan::ImageHandle cascade = makeCascadeTarget(value);
        renderShadowFrame(value, scene, *views, cascade, Clockwork::ShadowCasting{ 1.1f, 4.f, false }, true);
        Vulkan::destroyTarget(*value.mDevice, cascade);

        // The main view leads, whatever the camera addresses.
        const GpuState state = scene.mScene->state();
        ASSERT_EQ(state.mViews.size(), 2u);
        EXPECT_EQ(state.mViews[0].mRole, GpuState::Role::Main);
        EXPECT_EQ(state.mViews[1].mRole, GpuState::Role::Cascade);
        EXPECT_EQ(state.mViews[1].mCascade, 0);
    }
}
