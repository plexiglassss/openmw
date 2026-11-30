#include "gpuscenevkfixture.hpp"
#include "apps/openmw/mwworld/weather.hpp"
#include <apps/openmw/mwrender/skyutil.hpp>
#include <components/nif/data.hpp>
#include <components/nifosg/controller.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/particleview.hpp>
#include <osg/LOD>
#include <osgParticle/ModularProgram>
#include <osgUtil/CullVisitor>
#include <osgViewer/Viewer>
#include <typeinfo>

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwbase/environment.hpp>
#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/clockwork/device/renderer.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/mwrender/renderbin.hpp>
#include <apps/openmw/mwrender/ripplesimulation.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/fallback/fallback.hpp>
#include <components/misc/constants.hpp>
#include <components/misc/osguservalues.hpp>
#include <components/misc/rng.hpp>
#include <components/nifosg/particle.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/clone.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/particlesimulation.hpp>
#include <components/sceneutil/particlesystem.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/testing/util.hpp>
#include <components/toutf8/toutf8.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geode>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/PositionAttitudeTransform>
#include <osg/Program>
#include <osg/Switch>
#include <osg/Texture2D>
#include <osg/Transform>
#include <osg/Uniform>
#include <osg/Viewport>
#include <osg/observer_ptr>
#include <osgParticle/BoxPlacer>
#include <osgParticle/ConstantRateCounter>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    osg::ref_ptr<osg::Program> makeParticleProgram(Scene& scene, bool soft = false, bool occlusion = false)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["particle"] = "1";
        object.mDefines["particleOcclusion"] = occlusion ? "1" : "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = soft ? "1" : "0";
        object.mDefines["useTreeAnim"] = "0";
        return scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
    }

    osg::ref_ptr<NifOsg::ParticleSystem> makeParticles(osg::Program& program, float alpha, float size,
        SceneUtil::VertexColorModes mode = SceneUtil::VertexColorModes::Diffuse)
    {
        osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
        particles->setCullingActive(false);
        particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        particles->setLevelOfDetail(1);
        particles->setUseVertexArray(false);
        particles->setUseShaders(false);
        particles->setDoublePassRendering(false);
        osgParticle::Particle& particle = particles->getDefaultParticleTemplate();
        particle.setShape(osgParticle::Particle::QUAD);
        particle.setLifeTime(100.f);
        particle.setSizeRange(osgParticle::rangef(size, size));
        particle.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        particle.setColorRange(
            osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, alpha), osg::Vec4f(1.f, 1.f, 1.f, alpha)));

        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, alpha));
        material->setVertexColorMode(mode);
        osg::StateSet* state = particles->getOrCreateStateSet();
        state->setAttributeAndModes(&program, osg::StateAttribute::ON);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, true));
        state->addUniform(new osg::Uniform("alpha", 1.f));
        state->addUniform(new osg::Uniform("actorFade", 1.f));
        state->addUniform(new osg::Uniform("alphaRef", 0.f));
        state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setRenderBinDetails(0, "DepthSortedBin");
        return particles;
    }

    osg::ref_ptr<osg::Geode> particleNode(NifOsg::ParticleSystem& particles)
    {
        osg::ref_ptr<osg::Geode> result = new osg::Geode;
        result->addDrawable(&particles);
        return result;
    }

    struct PrecipViews
    {
        Clockwork::ViewDesc mMain;
        Clockwork::ViewDesc mDepth;
    };

    struct PrecipScene
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::ref_ptr<osg::Texture2D> mDepth;
        osg::ref_ptr<osgUtil::SceneView> mView;
        osg::ref_ptr<osg::StateSet> mConsumerState;
        TransparencySurface mConsumers;
    };

    osg::Vec3f precipPoint(float x, float y, float z)
    {
        return { 4096.f + x, -2048.f + y, 1024.f + z };
    }

    TransparencySurface makePrecipRoof(Scene& scene)
    {
        osg::ref_ptr<osg::Program> program = makeDepthProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::Texture2D> texture = makeTexture(makePixels(
            2, 2, GL_RGBA, { 255, 255, 255, 255, 255, 255, 255, 127, 255, 255, 255, 128, 255, 255, 255, 255 }));
        TransparencySurface result
            = makeSurface(*program, texture, 0.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(result);
        result.mGeometry->setDataVariance(osg::Object::DYNAMIC);
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back(precipPoint(-2.f, -3.f, 0.f));
        vertices->push_back(precipPoint(6.f, -3.f, 0.f));
        vertices->push_back(precipPoint(6.f, 5.f, 0.f));
        vertices->push_back(precipPoint(-2.f, 5.f, 0.f));
        result.mGeometry->setVertexArray(vertices);
        osg::ref_ptr<osg::Vec2Array> texCoords = new osg::Vec2Array;
        texCoords->push_back({ 0.f, 0.f });
        texCoords->push_back({ 1.f, 0.f });
        texCoords->push_back({ 1.f, 1.f });
        texCoords->push_back({ 0.f, 1.f });
        result.mGeometry->setTexCoordArray(0, texCoords, osg::Array::BIND_PER_VERTEX);
        result.mGeometry->dirtyBound();
        result.mRoot->setNodeMask(Mask_Static);
        return result;
    }

    TransparencySurface makePrecipConsumers(Scene& scene)
    {
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        TransparencySurface result
            = makeSurface(*program, nullptr, 0.f, 0.25f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        const std::array<osg::Vec3f, 6> centres{ osg::Vec3f(0.f, -1.f, -2.f), osg::Vec3f(4.f, -1.f, -2.f),
            osg::Vec3f(-1.f, -2.f, 2.f), osg::Vec3f(0.f, 3.f, -2.f), osg::Vec3f(4.f, 3.f, -2.f),
            osg::Vec3f(-4.f, -1.f, -2.f) };
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->reserve(centres.size() * 4);
        for (const osg::Vec3f& centre : centres)
        {
            vertices->push_back(precipPoint(centre.x() - 0.35f, centre.y() - 0.35f, centre.z()));
            vertices->push_back(precipPoint(centre.x() + 0.35f, centre.y() - 0.35f, centre.z()));
            vertices->push_back(precipPoint(centre.x() + 0.35f, centre.y() + 0.35f, centre.z()));
            vertices->push_back(precipPoint(centre.x() - 0.35f, centre.y() + 0.35f, centre.z()));
        }
        result.mGeometry->setVertexArray(vertices);
        result.mGeometry->setTexCoordArray(0, nullptr);
        result.mGeometry->removePrimitiveSet(0, result.mGeometry->getNumPrimitiveSets());
        result.mGeometry->addPrimitiveSet(new osg::DrawArrays(GL_QUADS, 0, static_cast<GLsizei>(vertices->size())));
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(static_cast<unsigned int>(vertices->size()));
        std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        result.mGeometry->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        result.mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
        result.mGeometry->dirtyBound();
        result.mRoot->setNodeMask(Mask_WeatherParticles);
        setUnitAlpha(result);
        return result;
    }

    void movePrecipCameras(PrecipScene& fixture, float shift)
    {
        fixture.mView->setViewMatrixAsLookAt(
            precipPoint(shift, 0.f, 10.f), precipPoint(shift, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
        fixture.mCamera->setViewMatrixAsLookAt(
            precipPoint(2.f + shift, 1.f, 20.f), precipPoint(2.f + shift, 1.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
    }

    /// @param leaves The roof carries the flora mark.
    PrecipScene makePrecipScene(Scene& scene, bool nativeParticles = false, bool leaves = false)
    {
        PrecipScene result;
        result.mRoot = new osg::Group;
        osg::Group* const shared = scene.mScene->getNode();
        TransparencySurface roof = makePrecipRoof(scene);
        if (leaves)
            roof.mGeometry->getOrCreateStateSet()->setUserValue(Misc::OsgUserValues::sFoliage, true);
        scene.mScene->capture(*roof.mRoot, GpuProducer::Animation, Mask_Static);
        shared->addChild(roof.mRoot);
        if (nativeParticles)
        {
            osg::ref_ptr<osg::Program> program = makeParticleProgram(scene, false, true);
            EXPECT_NE(program, nullptr);
            osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 0.35f);
            particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
            particles->setParticleScaleReferenceFrame(osgParticle::ParticleSystem::WORLD_COORDINATES);
            particles->setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
            const std::array<osg::Vec3f, 6> centres{ osg::Vec3f(0.f, -1.f, -2.f), osg::Vec3f(4.f, -1.f, -2.f),
                osg::Vec3f(-1.f, -2.f, 2.f), osg::Vec3f(0.f, 3.f, -2.f), osg::Vec3f(4.f, 3.f, -2.f),
                osg::Vec3f(-4.f, -1.f, -2.f) };
            for (const osg::Vec3f& centre : centres)
            {
                osgParticle::Particle* const particle = particles->createParticle(nullptr);
                EXPECT_NE(particle, nullptr);
                if (particle != nullptr)
                {
                    particle->setPosition(precipPoint(centre.x(), centre.y(), centre.z()));
                    particle->setVelocity(osg::Vec3f());
                }
            }
            osg::ref_ptr<osg::Geode> node = particleNode(*particles);
            node->setNodeMask(Mask_WeatherParticles);
            osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
            updater->addParticleSystem(particles);
            osg::ref_ptr<osg::Group> consumers = new osg::Group;
            consumers->addChild(node);
            consumers->addChild(updater);
            scene.mScene->capture(*consumers, GpuProducer::Animation, Mask_WeatherParticles);
            shared->addChild(consumers);
            result.mConsumerState = particles->getOrCreateStateSet();
        }
        else
        {
            result.mConsumers = makePrecipConsumers(scene);
            scene.mScene->capture(*result.mConsumers.mRoot, GpuProducer::Animation, Mask_WeatherParticles);
            shared->addChild(result.mConsumers.mRoot);
            result.mConsumerState = result.mConsumers.mGeometry->getOrCreateStateSet();
        }
        result.mRoot->addChild(shared);

        result.mDepth = new osg::Texture2D;
        result.mDepth->setTextureSize(256, 256);
        result.mDepth->setSourceFormat(GL_DEPTH_COMPONENT);
        result.mDepth->setInternalFormat(GL_DEPTH_COMPONENT24);
        result.mDepth->setSourceType(GL_UNSIGNED_INT);
        result.mCamera = new osg::Camera;
        result.mCamera->setUserValue("clockworkPrecipitation", true);
        result.mCamera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        result.mCamera->setRenderOrder(osg::Camera::PRE_RENDER);
        result.mCamera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        result.mCamera->setReferenceFrame(osg::Camera::ABSOLUTE_RF_INHERIT_VIEWPOINT);
        result.mCamera->setNodeMask(Mask_RenderToTexture);
        result.mCamera->setCullMask(Mask_Scene | Mask_Object | Mask_Static);
        result.mCamera->setViewport(0, 0, 256, 256);
        result.mCamera->setProjectionMatrixAsOrtho(-4.f, 4.f, -4.f, 4.f, 0.f, 40.f);
        result.mCamera->setCullingMode(result.mCamera->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        result.mCamera->attach(osg::Camera::DEPTH_BUFFER, result.mDepth);
        result.mCamera->addChild(shared);
        result.mRoot->addChild(result.mCamera);

        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, 128, 64);
        result.mView->setProjectionMatrixAsOrtho(-8.f, 8.f, -4.f, 4.f, 1.f, 21.f);
        result.mView->setCullMask(Mask_Scene | Mask_WeatherParticles | Mask_RenderToTexture);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        movePrecipCameras(result, 0.f);
        result.mConsumerState->addUniform(new osg::Uniform(
            "depthSpaceMatrix", osg::Matrixf(result.mCamera->getViewMatrix() * result.mCamera->getProjectionMatrix())));
        return result;
    }

    std::optional<PrecipViews> capturePrecipViews(osgUtil::SceneView& view, osg::Camera& depth)
    {
        osgUtil::RenderStage* const main = view.getRenderStage();
        if (main == nullptr)
            return std::nullopt;
        PrecipViews result;
        result.mMain = Clockwork::describeView(*main, view.getProjectionMatrix(), view.getCamera());
        for (const auto& [order, stage] : main->getPreRenderList())
            if (stage->getCamera() == &depth)
            {
                result.mDepth = Clockwork::describeView(*stage, depth.getProjectionMatrix(), view.getCamera());
                return result;
            }
        return std::nullopt;
    }

    Vulkan::ImageHandle makePrecipTarget(Device& value)
    {
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = 256;
        options.mHeight = 256;
        return Vulkan::createTarget(*value.mDevice, options, "precipitation test depth");
    }

    Clockwork::DrawPass makePrecipPass(std::uint32_t width, std::uint32_t height)
    {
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
        pass.mWidth = width;
        pass.mHeight = height;
        return pass;
    }

    std::uint32_t recordPrecipFrame(Device& value, Scene& scene, unsigned int frame, std::size_t slot,
        const DepthTargets& targets, const Vulkan::ImageHandle& ortho, const PrecipViews& views, bool ready,
        const Clockwork::MainSamples* samples = nullptr)
    {
        scene.mScene->setPrepassCamera(views.mMain.mCamera);
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass depth = makePrecipPass(ortho.mWidth, ortho.mHeight);
        depth.mDepthFormat = ortho.mFormat;
        depth.mCamera = views.mDepth.mCamera.get();
        depth.mProjectionCorrected = views.mDepth.mProjectionCorrected;
        depth.mPrecipitation = true;
        Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), ortho, depth, ready, 0.f);

        Clockwork::DrawPass main = makePrecipPass(targets.mColour.mWidth, targets.mColour.mHeight);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = views.mMain.mCamera.get();
        main.mOrthoDepth = ortho.mView;
        main.mOrthoDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        main.mDepthSpace = views.mDepth.mDepthSpace;
        main.mHasDepthSpace = true;
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { targets.mColour.mWidth, targets.mColour.mHeight }, clear, main, false,
            false, nullptr, nullptr, samples);
        const std::uint32_t draws = GpuSceneVkFixture::drawCount(*scene.mScene);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        return draws;
    }

    DepthFrame readPrecipFrame(Device& value, std::size_t slot, const DepthTargets& targets, std::uint32_t draws)
    {
        DepthFrame result;
        result.mPixels
            = readLevel(value, slot, targets.mColour, 0, targets.mColour.mWidth * targets.mColour.mHeight * 4);
        result.mWidth = targets.mColour.mWidth;
        result.mHeight = targets.mColour.mHeight;
        result.mDraws = draws;
        return result;
    }

    DepthFrame renderPrecipFrame(Device& value, Scene& scene, unsigned int frame, std::size_t slot,
        const DepthTargets& targets, const Vulkan::ImageHandle& ortho, const PrecipViews& views, bool ready)
    {
        const std::uint32_t draws = recordPrecipFrame(value, scene, frame, slot, targets, ortho, views, ready);
        value.mDevice->waitIdle();
        return readPrecipFrame(value, (slot + 1) % Vulkan::sFramesInFlight, targets, draws);
    }

    void expectPrecipA(const DepthFrame& frame)
    {
        expectPixel(frame, 0.5f, 0.625f, 0.73f);
        expectPixel(frame, 0.75f, 0.625f, 0.25f);
        expectPixel(frame, 0.4375f, 0.75f, 0.25f);
        expectPixel(frame, 0.5f, 0.125f, 0.73f);
        expectPixel(frame, 0.75f, 0.125f, 0.73f);
        expectPixel(frame, 0.25f, 0.625f, 0.25f);
    }

    void addParticleDepth(Scene& scene, osg::Group& captured)
    {
        osg::ref_ptr<osg::Program> depth = makeDepthProgram(scene, false, true);
        osg::ref_ptr<osg::Program> soft = makeParticleProgram(scene, true, false);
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
        }

        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*soft, 1.f, 0.25f);
        particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        particles->setParticleScaleReferenceFrame(osgParticle::ParticleSystem::LOCAL_COORDINATES);
        particles->setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
        osg::StateSet* state = particles->getOrCreateStateSet();
        state->setRenderBinDetails(2, "TraversalOrderBin", osg::StateSet::USE_RENDERBIN_DETAILS);
        state->setNestRenderBins(false);
        state->addUniform(new osg::Uniform("particleSize", 30.f));
        state->addUniform(new osg::Uniform("particleFade", false));
        state->addUniform(new osg::Uniform("softFalloffDepth", 100.f));
        const std::array<osg::Vec3f, 9> positions{ osg::Vec3f(-4.3f, 2.5f, -5.f), osg::Vec3f(-4.3f, -2.5f, -5.f),
            osg::Vec3f(-3.7f, 2.5f, -5.f), osg::Vec3f(-3.7f, -2.5f, -5.f), osg::Vec3f(-2.f, 0.f, -5.f),
            osg::Vec3f(0.f, 0.f, -5.f), osg::Vec3f(2.f, 0.f, -5.f), osg::Vec3f(4.f, 0.f, -5.f),
            osg::Vec3f(-1.f, 3.5f, -5.f) };
        for (const osg::Vec3f& position : positions)
        {
            osgParticle::Particle* const particle = particles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(position);
            particle->setVelocity(osg::Vec3f());
        }
        captured.addChild(particleNode(*particles));
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        captured.addChild(updater);

        TransparencySurface control
            = makeSurface(*plain, nullptr, 0.f, 0.6f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(control);
        placeSurface(control, -0.2f, -7.f, 0.65f, 0.75f);
        setDepthBin(control, 3, false);
        control.mGeometry->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0, 1, false));
        captured.addChild(control.mRoot);
    }

    TEST_F(MWRenderGpuSceneVk, captures_precipitation_depth)
    {
        Device& value = shared();

        // Leaves fill half the texels; drops still stop at them.
        for (const bool leaves : { false, true })
        {
            Scene scene(value, { { "surfaceWeather", leaves ? "1" : "0" } });
            PrecipScene fixture = makePrecipScene(scene, false, leaves);
            cullFrame(*fixture.mRoot, *fixture.mView, 0);
            const std::optional<PrecipViews> views = capturePrecipViews(*fixture.mView, *fixture.mCamera);
            ASSERT_TRUE(views.has_value());
            scene.mScene->sealFrame(0);

            DepthTargets targets = makeTargets(value, 128, 64, VK_FORMAT_D32_SFLOAT);
            const Vulkan::ImageHandle ortho = makePrecipTarget(value);
            const DepthFrame rendered = renderPrecipFrame(value, scene, 0, 0, targets, ortho, *views, false);

            ASSERT_EQ(rendered.mPixels.size(), std::size_t{ 128 } * 64 * 4);
            expectPrecipA(rendered);
            EXPECT_EQ(rendered.mDraws, 2u);
            dropTargets(value, targets);
            Vulkan::destroyTarget(*value.mDevice, ortho);
        }
    }

    TEST_F(MWRenderGpuSceneVk, captures_precipitation_depth_at_one_sample_under_four)
    {
        Device& value = shared();

        Scene scene(value);
        PrecipScene fixture = makePrecipScene(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        const std::optional<PrecipViews> views = capturePrecipViews(*fixture.mView, *fixture.mCamera);
        ASSERT_TRUE(views.has_value());
        scene.mScene->sealFrame(0);

        const DepthTargets targets = makeTargets(value, 128, 64, VK_FORMAT_D32_SFLOAT);
        const SampledTargets sampled = makeSampledTargets(value, targets, VK_SAMPLE_COUNT_4_BIT);
        const Clockwork::MainSamples drawn = sampled.samples();
        const Vulkan::ImageHandle ortho = makePrecipTarget(value);
        const std::uint32_t draws = recordPrecipFrame(value, scene, 0, 0, targets, ortho, *views, false, &drawn);
        value.mDevice->waitIdle();
        const DepthFrame rendered = readPrecipFrame(value, 1, targets, draws);

        expectPrecipA(rendered);
        expectSampleCounts(*scene.mScene, VK_SAMPLE_COUNT_4_BIT);
        dropSampledTargets(value, sampled);
        dropTargets(value, targets);
        Vulkan::destroyTarget(*value.mDevice, ortho);
    }

    TEST_F(MWRenderGpuSceneVk, queues_precipitation_views)
    {
        Device& value = shared();

        Scene scene(value);
        PrecipScene fixture = makePrecipScene(scene);
        cullFrame(*fixture.mRoot, *fixture.mView, 0);
        const std::optional<PrecipViews> first = capturePrecipViews(*fixture.mView, *fixture.mCamera);
        ASSERT_TRUE(first.has_value());
        scene.mScene->sealFrame(0);

        osg::Uniform* const live = fixture.mConsumerState->getUniform("depthSpaceMatrix");
        ASSERT_NE(live, nullptr);
        live->set(osg::Matrixf::identity());
        movePrecipCameras(fixture, 4.f);
        cullFrame(*fixture.mRoot, *fixture.mView, 1);
        const std::optional<PrecipViews> second = capturePrecipViews(*fixture.mView, *fixture.mCamera);
        ASSERT_TRUE(second.has_value());
        scene.mScene->sealFrame(1);

        DepthTargets firstTargets = makeTargets(value, 128, 64, VK_FORMAT_D32_SFLOAT);
        DepthTargets secondTargets = makeTargets(value, 128, 64, VK_FORMAT_D32_SFLOAT);
        const Vulkan::ImageHandle ortho = makePrecipTarget(value);
        const std::uint32_t firstDraws = recordPrecipFrame(value, scene, 0, 0, firstTargets, ortho, *first, false);
        const std::uint32_t secondDraws = recordPrecipFrame(value, scene, 1, 1, secondTargets, ortho, *second, true);
        value.mDevice->waitIdle();
        const DepthFrame firstFrame = readPrecipFrame(value, 0, firstTargets, firstDraws);
        const DepthFrame secondFrame = readPrecipFrame(value, 1, secondTargets, secondDraws);

        expectPrecipA(firstFrame);
        expectPixel(secondFrame, 0.25f, 0.625f, 0.25f);
        expectPixel(secondFrame, 0.5f, 0.625f, 0.25f);
        expectPixel(secondFrame, 0.1875f, 0.75f, 0.25f);
        expectPixel(secondFrame, 0.25f, 0.125f, 0.25f);
        expectPixel(secondFrame, 0.5f, 0.125f, 0.73f);
        EXPECT_EQ(firstFrame.mDraws, 2u);
        EXPECT_EQ(secondFrame.mDraws, 2u);
        dropTargets(value, firstTargets);
        dropTargets(value, secondTargets);
        Vulkan::destroyTarget(*value.mDevice, ortho);
    }

    TEST_F(MWRenderGpuSceneVk, renders_weather_before_dispatch)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        auto particles = makeParticles(*program, 0.6f, 8.f);
        particles->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
        particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        particles->setAlignVectors(osg::Vec3f(0.1f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
        particles->createParticle(nullptr)->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Group> weather = new osg::Group;
        weather->addChild(particleNode(*particles));
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        weather->addChild(updater);
        root->addChild(weather);
        root->addChild(scene.mScene->getNode());
        scene.mScene->capture(*weather, GpuProducer::Sky);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1);
        scene.mScene->discardFrame(1);
        for (unsigned int frame : { 2u, 3u })
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const auto rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            expectWorldAlpha(rendered, -40.f, 0.f, 0.6f * 0.6f + 0.73f * 0.4f);
            expectWorldAlpha(rendered, 40.f, 0.f, 0.73f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, renders_particle_frames)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 8.f);
        particles->setParticleAlignment(osgParticle::ParticleSystem::BILLBOARD);
        particles->setParticleScaleReferenceFrame(osgParticle::ParticleSystem::WORLD_COORDINATES);
        particles->setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, 0.5f, 0.f));
        osgParticle::Particle* particle = particles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));

        osg::ref_ptr<osg::Geode> particleRoot = particleNode(*particles);
        osg::ref_ptr<osg::MatrixTransform> first = new osg::MatrixTransform;
        first->setMatrix(osg::Matrixd::translate(-30.f, 0.f, 0.f));
        first->addChild(particleRoot);
        osg::ref_ptr<osg::MatrixTransform> second = new osg::MatrixTransform;
        second->setMatrix(
            osg::Matrixd::rotate(osg::PI_2, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrixd::translate(30.f, 0.f, 0.f));
        second->addChild(particleRoot);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(first);
        captured->addChild(second);
        captured->addChild(updater);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 1.0);
        scene.mScene->sealFrame(2);

        particle->setPosition(osg::Vec3f(20.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f());
        particle->setColorRange(osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, 0.5f), osg::Vec4f(1.f, 1.f, 1.f, 0.5f)));
        cullFrame(*root, *view, 3, 2.0);
        scene.mScene->sealFrame(3);

        for (unsigned int frame : { 2u, 3u })
        {
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
            ASSERT_FALSE(sealed.empty());
            ASSERT_NE(sealed.front(), nullptr);
            EXPECT_TRUE(sealed.front()->mVertices.empty());
            EXPECT_TRUE(sealed.front()->mIndices.empty());
        }

        osg::observer_ptr<NifOsg::ParticleSystem> source = particles;
        captured->removeChildren(0, captured->getNumChildren());
        particle = nullptr;
        particles = nullptr;
        particleRoot = nullptr;
        first = nullptr;
        second = nullptr;
        updater = nullptr;
        EXPECT_FALSE(source.valid());

        const RenderedScene oldFrame = renderScene(value, scene, *view, 2, 0);
        ASSERT_EQ(oldFrame.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(oldFrame, -50.f, 0.f, 0.25f);
        expectWorldAlpha(oldFrame, -50.f, 12.f, 0.25f);
        expectWorldAlpha(oldFrame, 30.f, -20.f, 0.25f);
        expectWorldAlpha(oldFrame, 30.f, -8.f, 0.25f);
        expectWorldAlpha(oldFrame, -38.f, 0.f, 0.73f);
        expectWorldAlpha(oldFrame, -10.f, 0.f, 0.73f);
        expectWorldAlpha(oldFrame, 30.f, 20.f, 0.73f);
        EXPECT_EQ(scene.mScene->state().mSkippedProgram, 0u);

        const RenderedScene newFrame = renderScene(value, scene, *view, 3, 1);
        ASSERT_EQ(newFrame.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(newFrame, -10.f, 0.f, 0.5f);
        expectWorldAlpha(newFrame, -10.f, 12.f, 0.5f);
        expectWorldAlpha(newFrame, 30.f, 20.f, 0.5f);
        expectWorldAlpha(newFrame, 30.f, 32.f, 0.5f);
        expectWorldAlpha(newFrame, -50.f, 0.f, 0.73f);
        expectWorldAlpha(newFrame, 30.f, -20.f, 0.73f);
        EXPECT_EQ(scene.mScene->state().mSkippedProgram, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_effect_sun_ambient)
    {
        Device& value = shared();

        Scene scene(value, { { "skyLight", "1" } });
        osg::ref_ptr<osg::Program> particleProgram = makeParticleProgram(scene);
        ASSERT_NE(particleProgram, nullptr);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        // Spell effects light with white, whatever the cell's ambient.
        osg::ref_ptr<osg::Group> effect = new osg::Group;
        SceneUtil::configureSunAmbientOverride(osg::Vec4f(1.f, 1.f, 1.f, 1.f), effect->getOrCreateStateSet());
        osg::ref_ptr<NifOsg::ParticleSystem> particles
            = makeParticles(*particleProgram, 1.f, 30.f, SceneUtil::VertexColorModes::AmbientAndDiffuse);
        osgParticle::Particle* particle = particles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-70.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        particles->update(0.0, visitor);
        effect->addChild(particleNode(*particles));
        TransparencySurface vertexColours = makeSurface(
            *program, nullptr, -40.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 1.f, 1.f, 0.f, false);
        effect->addChild(vertexColours.mRoot);
        TransparencySurface red
            = makeSurface(*program, nullptr, -8.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        auto* redMaterial = static_cast<SceneUtil::Material*>(
            red.mGeometry->getStateSet()->getAttribute(osg::StateAttribute::MATERIAL));
        redMaterial->setAmbient(osg::Vec4f(1.f, 0.f, 0.f, 1.f));
        effect->addChild(red.mRoot);
        TransparencySurface plain = makeSurface(
            *program, nullptr, 40.f, 1.f, SceneUtil::VertexColorModes::AmbientAndDiffuse, 1.f, 1.f, 0.f, false);
        // Facing the camera, the sky gain applies fully.
        for (TransparencySurface* surface : { &vertexColours, &red, &plain })
        {
            osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(4);
            std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
            surface->mGeometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        }

        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(effect);
        captured->addChild(plain.mRoot);
        scene.mScene->capture(*captured, GpuProducer::Effect);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 1);
        scene.mScene->discardFrame(1);

        // A dim cell: no sun, a fifth of white ambient.
        float skyGain = 0.f;
        const auto dim = [&](Clockwork::DrawPass& pass) {
            pass.mScene.mSunPosition = { 0.f, 0.f, 1.f, 0.f };
            pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
            pass.mScene.mSunAmbient = { 0.2f, 0.2f, 0.2f, 1.f };
            pass.mScene.mWeather.mSkyLight = osg::Vec3f(skyGain, skyGain, skyGain);
        };
        const auto render = [&](unsigned int frame) {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            return renderScene(
                value, scene, *view, frame, frame % Vulkan::sFramesInFlight, false, false, false, nullptr, dim);
        };
        const auto expectLit = [&](const RenderedScene& rendered, unsigned char cell) {
            ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
            expectRgb(rendered, 16, 16, { 255, 255, 255 });
            expectRgb(rendered, 40, 16, { 255, 255, 255 });
            expectRgb(rendered, 58, 16, { 255, 0, 0 });
            // Without the override the cell's ambient stays.
            expectRgb(rendered, 85, 16, { cell, cell, cell });
        };
        // Half the sky share dims the cell, not the effect.
        const auto expectShares = [&](unsigned int frame) {
            skyGain = 0.f;
            expectLit(render(frame), 51);
            SCOPED_TRACE("half sky share");
            skyGain = -0.5f;
            expectLit(render(frame + 1), 26);
            skyGain = 0.f;
        };
        {
            SCOPED_TRACE("vertex lighting");
            expectShares(2);
        }

        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        // The next frame starts the rebuild.
        render(4);
        unsigned int frame = 5;
        // The twin compile runs beside the pipeline builds.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!scene.mScene->twinsCurrent() && std::chrono::steady_clock::now() < deadline)
        {
            scene.mScene->pipelines()->waitDone(std::chrono::seconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            render(frame++);
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());
        SCOPED_TRACE("per-pixel lighting");
        expectShares(frame);
    }

    TEST_F(MWRenderGpuSceneVk, clamps_effect_particles_at_one)
    {
        Device& value = shared();

        Scene scene(value);
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "0";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["particle"] = "1";
        object.mDefines["particleOcclusion"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        // Lighting past one, as with clamp lighting off.
        object.mDefines["clamp"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        // Half alpha over black, lit to 1.6 by emission.
        std::vector<osg::ref_ptr<NifOsg::ParticleSystem>> systems;
        for (const float x : { -70.f, 70.f })
        {
            osg::ref_ptr<NifOsg::ParticleSystem> particles
                = makeParticles(*program, 0.5f, 30.f, SceneUtil::VertexColorModes::AmbientAndDiffuse);
            osg::StateSet* state = particles->getOrCreateStateSet();
            static_cast<SceneUtil::Material*>(state->getAttribute(osg::StateAttribute::MATERIAL))
                ->setEmission(osg::Vec4f(0.6f, 0.6f, 0.6f, 1.f));
            state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->setAttributeAndModes(
                new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
            state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false));
            osgParticle::Particle* particle = particles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(x, 0.f, 0.f));
            osg::NodeVisitor visitor;
            particles->update(0.0, visitor);
            systems.push_back(particles);
        }
        // Only the spell effect takes its own sun ambient.
        osg::ref_ptr<osg::Group> effect = new osg::Group;
        SceneUtil::configureSunAmbientOverride(osg::Vec4f(1.f, 1.f, 1.f, 1.f), effect->getOrCreateStateSet());
        effect->addChild(particleNode(*systems[0]));
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(effect);
        captured->addChild(particleNode(*systems[1]));
        scene.mScene->capture(*captured, GpuProducer::Effect);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        const auto ambientOnly = [](Clockwork::DrawPass& pass) {
            pass.mScene.mSunDiffuse = { 0.f, 0.f, 0.f, 1.f };
            pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        };
        cullFrame(*root, *view, 1);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2);
        scene.mScene->sealFrame(2);
        const RenderedScene rendered = renderScene(value, scene, *view, 2, 2 % Vulkan::sFramesInFlight, false, false,
            false, nullptr, ambientOnly, VK_FORMAT_R16G16B16A16_SFLOAT);
        ASSERT_EQ(rendered.mPixels.size(), std::size_t{ sTransparencyWidth } * sTransparencyHeight * 8);
        const auto channel = [&](std::size_t column, std::size_t index) {
            std::uint16_t half = 0;
            std::memcpy(&half,
                rendered.mPixels.data() + ((std::size_t{ 16 } * sTransparencyWidth + column) * 4 + index) * 2,
                sizeof(half));
            const int exponent = (half >> 10) & 0x1f;
            return std::ldexp(static_cast<float>((half & 0x3ff) | 0x400), exponent - 25);
        };
        for (std::size_t index = 0; index < 3; ++index)
        {
            // The effect clamps at one before blending, as OpenGL does.
            EXPECT_NEAR(channel(16, index), 0.5f, 0.01f) << index;
            // The fire keeps its light past one.
            EXPECT_NEAR(channel(95, index), 0.8f, 0.01f) << index;
        }
    }

    struct alignas(16) ParticleTask
    {
        VkDeviceAddress mStates;
        VkDeviceAddress mSteps;
        std::uint32_t mCapacity;
        std::uint32_t mFirst;
        std::uint32_t mCount;
        std::uint32_t mSlots;
    };
    static_assert(sizeof(ParticleTask) == 32);

    struct alignas(16) ParticleParams
    {
        VkDeviceAddress mTasks;
        std::uint32_t mMode = 0;
        std::uint32_t mPadding = 0;
    };
    static_assert(sizeof(ParticleParams) == 16);

    std::vector<std::uint32_t> particleSlots(
        std::uint32_t capacity, std::uint32_t used, std::span<const std::uint32_t> free)
    {
        const std::uint32_t orderCount = std::bit_ceil(capacity);
        const std::size_t orderBase = 4 + ((static_cast<std::size_t>(capacity) + 1) & ~std::size_t{ 1 });
        std::vector<std::uint32_t> result(orderBase + 2 * static_cast<std::size_t>(orderCount));
        result[0] = used;
        result[1] = static_cast<std::uint32_t>(free.size());
        result[2] = orderCount;
        std::copy(free.begin(), free.end(), result.begin() + 4);
        for (std::uint32_t rank = 0; rank < orderCount; ++rank)
            result[orderBase + 2 * static_cast<std::size_t>(rank) + 1]
                = rank < used ? rank : std::numeric_limits<std::uint32_t>::max();
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, retains_particle_simulation)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        constexpr std::uint32_t capacity = 130;
        std::uint32_t used = 0;
        std::array<SceneUtil::ParticleState, capacity> initial{};
        std::array<SceneUtil::ParticleStep, 2> steps{};
        auto& spawn = steps[0];
        spawn.mAction = SceneUtil::ParticleAction::Spawn;
        spawn.mCount = capacity + 7;
        spawn.mSeed = 42;
        spawn.mBoxMin.set(-40.f, 0.f, 0.f, 0.f);
        spawn.mBoxMax = spawn.mBoxMin;
        spawn.mDirection.set(0.f, 0.f, static_cast<float>(osg::PI_2), 0.f);
        spawn.mSpeedLife.set(20.f, 20.f, 1.f, 0.f);
        spawn.mTemplate.mSizeAlpha.set(4.f, 4.f, 1.f, 1.f);
        spawn.mTemplate.mColorStart.set(1.f, 1.f, 1.f, 0.25f);
        spawn.mTemplate.mColorEnd = spawn.mTemplate.mColorStart;
        spawn.mTemplate.mTiles.set(1.f, 1.f, 0.f, 0.f);
        steps[1].mDt = 0.5f;
        const auto execute = [&](unsigned int frame, std::uint32_t first, std::uint32_t count) {
            value.mRing->begin(frame % Vulkan::sFramesInFlight);
            if (frame == 0)
            {
                const auto slots = particleSlots(capacity, used, {});
                EXPECT_TRUE(device.grow(device.mHit, sizeof(initial) + slots.size() * sizeof(slots.front())));
                device.upload(device.mHit, 0, initial.data(), sizeof(initial));
                device.upload(device.mHit, sizeof(initial), slots.data(), slots.size() * sizeof(slots.front()));
            }
            EXPECT_NE(device.stream(device.mParticles, steps.data(), sizeof(steps)), 0);
            const ParticleTask task{ device.mHit.mAddress, device.mParticles.mAddress, capacity, first, count,
                sizeof(initial) / sizeof(std::uint32_t) };
            EXPECT_NE(device.stream(device.mParticleSteps, &task, sizeof(task)), 0);
            device.barrier();
            const ParticleParams params{ device.mParticleSteps.mAddress };
            EXPECT_TRUE(device.dispatch(GpuSceneVkFixture::Device::StageSimulate, &params, sizeof(params), 1, 1));
            device.barrier();
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            return mapArena<SceneUtil::ParticleState>(value, device.mHit, 0, capacity);
        };
        const auto born = execute(0, 0, 2);
        for (const auto& particle : born)
        {
            EXPECT_FLOAT_EQ(particle.mAngleAlive.w(), 1.f);
            EXPECT_NEAR(particle.mPositionAge.x(), -30.f, 0.0001f);
            EXPECT_FLOAT_EQ(particle.mPositionAge.w(), 0.5f);
            EXPECT_FLOAT_EQ(particle.mColor.a(), 0.25f);
        }
        const auto frozen = execute(1, 0, 0);
        EXPECT_FLOAT_EQ(frozen.back().mPositionAge.w(), 0.5f);
        steps[1].mDt = 0.75f;
        const auto last = execute(2, 1, 1);
        EXPECT_FLOAT_EQ(last.back().mAngleAlive.w(), 1.f);
        EXPECT_NEAR(last.back().mPositionAge.x(), -15.f, 0.0001f);
        const auto expired = execute(3, 1, 1);
        for (const auto& particle : expired)
            EXPECT_FLOAT_EQ(particle.mAngleAlive.w(), 0.f);
        spawn.mCount = 1;
        steps[1].mDt = 0.25f;
        const auto reused = execute(4, 0, 2);
        EXPECT_FLOAT_EQ(reused.back().mAngleAlive.w(), 1.f);
        EXPECT_NEAR(reused.back().mPositionAge.x(), -35.f, 0.0001f);
        EXPECT_FLOAT_EQ(reused.front().mAngleAlive.w(), 0.f);

        used = capacity;
        std::array<osgParticle::Particle, capacity> reference;
        for (std::uint32_t i = 0; i < capacity; ++i)
        {
            auto& particle = reference[i];
            particle = NifOsg::ParticleAgeSetter(i * 0.01f);
            particle.setLifeTime(i == 0 ? 0.0 : 1.0);
            particle.setSizeRange(osgParticle::rangef(2.f, i == 0 ? 2.f : 4.f));
            particle.setAlphaRange(osgParticle::rangef(0.2f, i == 0 ? 0.2f : 0.8f));
            particle.setColorRange(osgParticle::rangev4(osg::Vec4f(0.2f, 0.4f, 0.6f, 1.f),
                i == 0 ? osg::Vec4f(0.2f, 0.4f, 0.6f, 1.f) : osg::Vec4f(0.8f, 0.6f, 0.4f, 1.f)));
            particle.setPosition(osg::Vec3f(static_cast<float>(i), 2.f, 3.f));
            particle.setVelocity(osg::Vec3f(1.f, 2.f, 3.f));
            particle.setAngle(osg::Vec3f(6.f, -6.f, 1.f));
            particle.setAngularVelocity(osg::Vec3f(3.f, -3.f, 1.f));
            particle.setTextureTileRange(4, 2, 1, 7);
            initial[i] = SceneUtil::packParticle(particle);
        }
        steps[1].mDt = 0.125f;
        for (std::uint32_t frame = 0; frame < 3; ++frame)
        {
            const auto states = execute(frame, 1, 1);
            for (std::uint32_t i = 0; i < capacity; ++i)
            {
                auto& expected = reference[i];
                if (expected.isAlive())
                    expected.update(steps[1].mDt, false);
                const auto actual = SceneUtil::unpackParticle(states[i], expected);
                ASSERT_EQ(actual.isAlive(), expected.isAlive()) << i;
                if (!expected.isAlive())
                    continue;
                EXPECT_NEAR(actual.getAge(), expected.getAge(), 0.00001) << i;
                EXPECT_NEAR((actual.getPosition() - expected.getPosition()).length(), 0.f, 0.0001f) << i;
                EXPECT_NEAR((actual.getAngle() - expected.getAngle()).length(), 0.f, 0.0001f) << i;
                EXPECT_NEAR(actual.getCurrentSize(), expected.getCurrentSize(), 0.0001f) << i;
                EXPECT_NEAR(actual.getCurrentAlpha(), expected.getCurrentAlpha(), 0.0001f) << i;
                EXPECT_NEAR((actual.getCurrentColor() - expected.getCurrentColor()).length(), 0.f, 0.0001f) << i;
                EXPECT_FLOAT_EQ(actual.getSTexCoord(), expected.getSTexCoord()) << i;
                EXPECT_FLOAT_EQ(actual.getTTexCoord(), expected.getTTexCoord()) << i;
            }
        }
        initial = {};
        used = 0;
        spawn.mDirection.set(0.7f, 0.f, 1.1f, 0.f);
        spawn.mTransform
            = osg::Matrixf::rotate(0.3f, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrixf::translate(4.f, 5.f, 6.f);
        spawn.mCount = capacity;
        osg::ref_ptr<NifOsg::ParticleShooter> shooter
            = new NifOsg::ParticleShooter(20.f, 20.f, 0.7f, 0.f, 1.1f, 0.f, 1.f, 0.f);
        osgParticle::Particle expected;
        expected.setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        shooter->shoot(&expected);
        expected.transformPositionVelocity(spawn.mTransform);
        expected.update(steps[1].mDt, false);
        const auto directed = execute(0, 0, 2);
        for (const auto& state : directed)
        {
            const auto actual = SceneUtil::unpackParticle(state, expected);
            EXPECT_NEAR((actual.getPosition() - expected.getPosition()).length(), 0.f, 0.0001f);
            EXPECT_NEAR((actual.getVelocity() - expected.getVelocity()).length(), 0.f, 0.0001f);
        }
    }

    // Emits two particles a second from x -40.
    osg::ref_ptr<NifOsg::Emitter> makeEmitter(NifOsg::ParticleSystem& particles)
    {
        osg::ref_ptr<NifOsg::Emitter> emitter = new NifOsg::Emitter;
        emitter->setParticleSystem(&particles);
        osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
        counter->setNumberOfParticlesPerSecondToCreate(2);
        emitter->setCounter(counter);
        emitter->setShooter(
            new NifOsg::ParticleShooter(20.f, 20.f, 0.f, 0.f, static_cast<float>(osg::PI_2), 0.f, 1.f, 0.f));
        osg::ref_ptr<osgParticle::BoxPlacer> placer = new osgParticle::BoxPlacer;
        placer->setCenter(osg::Vec3f(-40.f, 0.f, 0.f));
        placer->setXRange(0.f, 0.f);
        placer->setYRange(0.f, 0.f);
        placer->setZRange(0.f, 0.f);
        emitter->setPlacer(placer);
        return emitter;
    }

    // A disabled emitter with default parts.
    osg::ref_ptr<NifOsg::Emitter> makeIdleEmitter(NifOsg::ParticleSystem& particles)
    {
        osg::ref_ptr<NifOsg::Emitter> emitter = new NifOsg::Emitter;
        emitter->setParticleSystem(&particles);
        emitter->setCounter(new osgParticle::ConstantRateCounter);
        emitter->setShooter(new NifOsg::ParticleShooter);
        emitter->setPlacer(new osgParticle::BoxPlacer);
        emitter->setEnabled(false);
        return emitter;
    }

    // Adds a node under the root and draws its frames.
    struct EffectFrames
    {
        Device& mValue;
        Scene& mScene;
        osg::Group* mRoot;
        osg::ref_ptr<osgUtil::SceneView> mView;

        EffectFrames(Device& value, Scene& scene, osg::Node& node)
            : mValue(value)
            , mScene(scene)
            , mRoot(scene.mScene->getNode())
        {
            mRoot->addChild(&node);
            mView = makeCullView(*mRoot);
            cullFrame(*mRoot, *mView, 1, 0.0);
            mScene.mScene->discardFrame(1);
        }

        RenderedScene operator()(unsigned int frame, double time) const
        {
            cullFrame(*mRoot, *mView, frame, time);
            mScene.mScene->sealFrame(frame);
            return renderScene(mValue, mScene, *mView, frame, frame % Vulkan::sFramesInFlight);
        }
    };

    TEST_F(MWRenderGpuSceneVk, simulates_particles_on_gpu)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 4.f);
        particles->setQuota(2);
        osg::ref_ptr<NifOsg::Emitter> emitter = makeEmitter(*particles);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            EXPECT_EQ(particles->numParticles(), 0);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        const RenderedScene born = render(2, 0.5);
        expectWorldAlpha(born, -30.f, 0.f, 0.25f);
        expectWorldAlpha(born, -40.f, 0.f, 0.73f);
        emitter->setEnabled(false);
        particles->setFrozen(true);
        const RenderedScene frozen = render(3, 0.75);
        expectWorldAlpha(frozen, -30.f, 0.f, 0.25f);
        particles->setFrozen(false);
        const RenderedScene moved = render(4, 1.0);
        expectWorldAlpha(moved, -25.f, 0.f, 0.25f);
        expectWorldAlpha(moved, -40.f, 0.f, 0.73f);
        const RenderedScene last = render(5, 1.5);
        expectWorldAlpha(last, -15.f, 0.f, 0.25f);
        const RenderedScene expired = render(6, 1.75);
        expectWorldAlpha(expired, -15.f, 0.f, 0.73f);
        expectWorldAlpha(expired, -40.f, 0.f, 0.73f);
    }

    TEST_F(MWRenderGpuSceneVk, particles_outlive_their_emitter)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 4.f);
        particles->setQuota(2);
        osg::ref_ptr<NifOsg::Emitter> emitter = makeEmitter(*particles);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        scene.mScene->capture(*captured, GpuProducer::Animation);
        const EffectFrames render(value, scene, *captured);
        expectWorldAlpha(render(2, 0.5), -30.f, 0.f, 0.25f);
        osg::observer_ptr<NifOsg::Emitter> removed = emitter;
        render.mRoot->removeChild(captured);
        captured = nullptr;
        emitter = nullptr;
        updater = nullptr;
        particles = nullptr;
        EXPECT_FALSE(removed.valid());
        const RenderedScene moving = render(3, 1.0);
        expectWorldAlpha(moving, -20.f, 0.f, 0.25f);
        expectWorldAlpha(moving, -40.f, 0.f, 0.73f);
        expectWorldAlpha(render(4, 1.5), -10.f, 0.f, 0.25f);
        const RenderedScene expired = render(5, 1.75);
        expectWorldAlpha(expired, -10.f, 0.f, 0.73f);
        expectWorldAlpha(expired, -40.f, 0.f, 0.73f);
    }

    struct ScopedFallback
    {
        using Ints = std::map<std::string, int, std::less<>>;
        using Floats = std::map<std::string, float, std::less<>>;
        using Strings = std::map<std::string, std::string, std::less<>>;
        Ints& mInts = const_cast<Ints&>(Fallback::Map::getIntFallbackMap());
        Floats& mFloats = const_cast<Floats&>(Fallback::Map::getFloatFallbackMap());
        Strings& mStrings = const_cast<Strings&>(Fallback::Map::getNonNumericFallbackMap());
        Ints mSavedInts;
        Floats mSavedFloats;
        Strings mSavedStrings;

        ScopedFallback()
        {
            mSavedInts.swap(mInts);
            mSavedFloats.swap(mFloats);
            mSavedStrings.swap(mStrings);
        }

        ~ScopedFallback()
        {
            mSavedInts.swap(mInts);
            mSavedFloats.swap(mFloats);
            mSavedStrings.swap(mStrings);
        }

        ScopedFallback(const ScopedFallback&) = delete;
        ScopedFallback& operator=(const ScopedFallback&) = delete;
    };

    TEST_F(MWRenderGpuSceneVk, reuses_sun_fade_states)
    {
        Device& value = shared();

        ScopedFallback fallback;
        Fallback::Map::init({
            { "Weather_Sun_Glare_Fader_Color", "128,64,32" },
            { "Weather_Sun_Glare_Fader_Max", "1" },
            { "Weather_Sun_Glare_Fader_Angle_Max", "30" },
        });
        MWBase::Environment environment;
        environment.setFrameDuration(1.f);
        std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({});
        ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(vfs.get(), 1.0, &encoder.getStatelessEncoder());
        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        sky->getOrCreateStateSet()->setAttributeAndModes(program);
        Sun sun(sky, *resources.getSceneManager());
        sun.setDirection({ 0.f, 0.f, -1.f });
        sun.setGlareTimeOfDayFade(0.5f);
        sun.setGpuScene(scene.mScene.get());
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        const std::array views{ makeCullView(*root), makeCullView(*root) };
        for (const auto& view : views)
            view->setProjectionMatrixAsOrtho(-1000., 1000., -1000., 1000., 1., 10000.);

        const auto cycle = [&](unsigned frame) {
            GpuSceneVkFixture::sunVisibility(*scene.mScene, 0.02f * (1 + frame % 4));
            for (std::size_t i = 0; i < views.size(); ++i)
            {
                sun.adjustTransparency(i == 0 ? 0.25f : 0.75f);
                cullFrame(*root, *views[i], frame);
            }
            scene.mScene->sealFrame(frame);
        };
        const auto count = [&] {
            return std::count_if(GpuSceneVkFixture::buckets(*scene.mScene).begin(),
                GpuSceneVkFixture::buckets(*scene.mScene).end(),
                [](const auto& bucket) { return bucket.mStateSet->getBinNumber() == RenderBin_SunGlare; });
        };
        for (unsigned frame = 0; frame < 8; ++frame)
            cycle(frame);
        const auto warm = count();
        ASSERT_GT(warm, 0);
        for (unsigned frame = 8; frame < 72; ++frame)
            cycle(frame);
        EXPECT_EQ(count(), warm);

        std::set<const osg::Uniform*> glare;
        for (const auto& bucket : GpuSceneVkFixture::buckets(*scene.mScene))
        {
            int pass = -1;
            const osg::Uniform* passUniform = bucket.mStateSet->getUniform("pass");
            if (passUniform == nullptr || !passUniform->get(pass) || pass != 6)
                continue;
            if (const auto* uniform = bucket.mStateSet->getUniform("diffuseColor"))
                glare.insert(uniform);
        }
        ASSERT_EQ(glare.size(), views.size());
        std::set<float> alphas;
        for (const osg::Uniform* uniform : glare)
        {
            osg::Vec4f color;
            ASSERT_TRUE(uniform->get(color));
            EXPECT_FLOAT_EQ(color.r(), 1.f);
            EXPECT_FLOAT_EQ(color.g(), 128.f / 255.f);
            EXPECT_FLOAT_EQ(color.b(), 64.f / 255.f);
            alphas.insert(color.a());
        }
        ASSERT_EQ(alphas.size(), 2u);
        EXPECT_NEAR(*alphas.begin(), 0.01f, 1e-6f);
        EXPECT_NEAR(*alphas.rbegin(), 0.03f, 1e-6f);

        sun.adjustTransparency(1.f);
        float fullScale = 0.f;
        unsigned frame = 72;
        // The flash dims in proportion to the disc seen.
        for (const float ratio : { 1.f, 0.0999f, 0.1f, 0.25f, 0.5f, 0.75f, 0.f, 1.f })
        {
            SCOPED_TRACE(ratio);
            GpuSceneVkFixture::sunVisibility(*scene.mScene, ratio);
            // The update after a cull takes its opacity.
            for (int pass = 0; pass < 2; ++pass)
            {
                cullFrame(*root, *views.front(), frame);
                scene.mScene->sealFrame(frame);
                ++frame;
            }
            std::size_t flashes = 0;
            for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, frame - 1))
            {
                const auto& bucket = GpuSceneVkFixture::buckets(*scene.mScene).at(instance.mBucket);
                if (bucket.mStateSet->getBinNumber() != RenderBin_SunGlare)
                    continue;
                int pass = -1;
                const osg::Uniform* passUniform = bucket.mStateSet->getUniform("pass");
                if (passUniform == nullptr || !passUniform->get(pass) || pass != 4)
                    continue;
                ++flashes;
                const float scale = static_cast<float>(instance.mWorld.getScale().x());
                const osg::Uniform* opacityUniform = bucket.mStateSet->getUniform("opacity");
                ASSERT_NE(opacityUniform, nullptr);
                float opacity = 0.f;
                ASSERT_TRUE(opacityUniform->get(opacity));
                EXPECT_NEAR(opacity, ratio, 1e-6f);
                if (fullScale == 0.f)
                    fullScale = scale;
                EXPECT_GT(fullScale, 0.f);
                EXPECT_FLOAT_EQ(scale, fullScale);
            }
            EXPECT_EQ(flashes, ratio == 0.f ? 0u : 1u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, tints_sun_glare_with_sunlight)
    {
        Device& value = shared();

        ScopedFallback fallback;
        Fallback::Map::init({
            { "Weather_Sun_Glare_Fader_Color", "128,64,32" },
            { "Weather_Sun_Glare_Fader_Max", "1" },
            { "Weather_Sun_Glare_Fader_Angle_Max", "30" },
        });
        MWBase::Environment environment;
        environment.setFrameDuration(1.f);
        std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({});
        ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(vfs.get(), 1.0, &encoder.getStatelessEncoder());
        Scene scene(value);
        const Shader::ShaderManager::DefineMap defines{ { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> sky = new osg::Group;
        sky->getOrCreateStateSet()->setAttributeAndModes(program);
        Sun sun(sky, *resources.getSceneManager());
        sun.setDirection({ 0.f, 0.f, -1.f });
        sun.setGpuScene(scene.mScene.get());
        scene.mScene->capture(*sky, GpuProducer::Sky);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(sky);
        const osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setProjectionMatrixAsOrtho(-1000., 1000., -1000., 1000., 1., 10000.);
        GpuSceneVkFixture::sunVisibility(*scene.mScene, 1.f);

        unsigned frame = 0;
        // The colours each part of the sun draws with.
        const auto colours = [&](const osg::Vec4f& light) {
            sun.setColor(light);
            for (int pass = 0; pass < 2; ++pass)
            {
                cullFrame(*root, *view, frame);
                scene.mScene->sealFrame(frame);
                ++frame;
            }
            std::array<osg::Vec4f, 3> found{};
            std::array<int, 3> seen{};
            const auto read = [&](const osg::StateSet& stateset, int part) {
                const osg::Uniform* uniform = stateset.getUniform("diffuseColor");
                if (uniform != nullptr && uniform->get(found[part]))
                    ++seen[part];
            };
            for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, frame - 1))
            {
                const osg::StateSet& stateset
                    = *GpuSceneVkFixture::buckets(*scene.mScene).at(instance.mBucket).mStateSet;
                int pass = -1;
                const osg::Uniform* passUniform = stateset.getUniform("pass");
                if (passUniform != nullptr && passUniform->get(pass) && pass == 4)
                    read(stateset, stateset.getBinNumber() == RenderBin_SunGlare ? 1 : 0);
            }
            for (const auto& bucket : GpuSceneVkFixture::buckets(*scene.mScene))
            {
                int pass = -1;
                const osg::Uniform* passUniform = bucket.mStateSet->getUniform("pass");
                if (passUniform != nullptr && passUniform->get(pass) && pass == 6)
                    read(*bucket.mStateSet, 2);
            }
            EXPECT_EQ(seen[0], 1);
            EXPECT_EQ(seen[1], 1);
            EXPECT_GE(seen[2], 1);
            return found;
        };
        const auto expectColour = [](const osg::Vec4f& colour, const osg::Vec3f& rgb) {
            EXPECT_NEAR(colour.r(), rgb.x(), 1e-5f);
            EXPECT_NEAR(colour.g(), rgb.y(), 1e-5f);
            EXPECT_NEAR(colour.b(), rgb.z(), 1e-5f);
        };
        // White noon light leaves the fallback glare colour.
        {
            SCOPED_TRACE("noon");
            const auto [disc, flash, glare] = colours({ 1.f, 1.f, 1.f, 1.f });
            expectColour(disc, { 1.f, 1.f, 1.f });
            expectColour(flash, { 1.f, 1.f, 1.f });
            expectColour(glare, { 1.f, 128.f / 255.f, 64.f / 255.f });
        }
        // Dusk light: flash and glare take its hue.
        {
            SCOPED_TRACE("dusk");
            const auto [disc, flash, glare] = colours({ 0.8f, 0.4f, 0.2f, 1.f });
            expectColour(disc, { 1.f, 1.f, 1.f });
            expectColour(flash, { 1.f, 0.5f, 0.25f });
            expectColour(glare, { 1.f, 64.f / 255.f, 16.f / 255.f });
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_ripple_frames)
    {
        Device& value = shared();

        ScopedFallback fallback;
        Fallback::Map::init({
            { "Water_MaxNumberRipples", "75" },
            { "Water_RippleFrameCount", "4" },
            { "Water_RippleLifetime", "3.0" },
            { "Water_RippleRotSpeed", "0.5" },
            { "Water_RippleTexture", "ripple" },
        });
        std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({});
        ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(vfs.get(), 1.0, &encoder.getStatelessEncoder());
        const std::filesystem::path shaderPath = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
        Resource::SceneManager* resourceScene = resources.getSceneManager();
        resourceScene->getShaderManager().setShaderPath(shaderPath);
        Shader::ShaderManager::DefineMap defines = TestingOpenMW::collectVulkanDefaults(shaderPath);
        resourceScene->getShaderManager().setGlobalDefines(defines);

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        const auto findRoot = [&]() {
            for (unsigned int i = 0; i < root->getNumChildren(); ++i)
                if (root->getChild(i)->getName() == "Ripple Root")
                    return dynamic_cast<osg::PositionAttitudeTransform*>(root->getChild(i));
            return static_cast<osg::PositionAttitudeTransform*>(nullptr);
        };
        const auto findParticles = [](osg::Group& node) {
            for (unsigned int i = 0; i < node.getNumChildren(); ++i)
                if (auto* particles = dynamic_cast<SceneUtil::ParticleSystem*>(node.getChild(i)))
                    return particles;
            return static_cast<SceneUtil::ParticleSystem*>(nullptr);
        };
        const auto configure = [&](SceneUtil::ParticleSystem& particles, osg::Node& node) {
            particles.setParticleAlignment(osgParticle::ParticleSystem::FIXED);
            particles.setParticleScaleReferenceFrame(osgParticle::ParticleSystem::LOCAL_COORDINATES);
            particles.setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, -1.f, 0.f));
            particles.setSortMode(osgParticle::ParticleSystem::NO_SORT);
            particles.setLevelOfDetail(1);
            particles.setUseVertexArray(false);
            particles.setUseShaders(false);
            particles.setDoublePassRendering(false);
            osgParticle::Particle& particle = particles.getDefaultParticleTemplate();
            particle.setShape(osgParticle::Particle::QUAD);
            particle.setLifeTime(100.f);
            particle.setSizeRange(osgParticle::rangef(4.f, 4.f));
            particle.setAlphaRange(osgParticle::rangef(1.f, 1.f));
            particle.setColorRange(
                osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, 0.25f), osg::Vec4f(1.f, 1.f, 1.f, 0.25f)));
            osg::StateSet* state = node.getOrCreateStateSet();
            state->setAttributeAndModes(program, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->addUniform(new osg::Uniform("alpha", 1.f));
            state->addUniform(new osg::Uniform("actorFade", 1.f));
            state->addUniform(new osg::Uniform("alphaRef", 0.f));
            state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            state->setRenderBinDetails(0, "DepthSortedBin");
        };

        auto simulation = std::make_unique<RippleSimulation>(root, &resources);
        osg::PositionAttitudeTransform* rippleRoot = findRoot();
        ASSERT_NE(rippleRoot, nullptr);
        SceneUtil::ParticleSystem* particles = findParticles(*rippleRoot);
        ASSERT_NE(particles, nullptr);
        EXPECT_EQ(dynamic_cast<NifOsg::ParticleSystem*>(particles), nullptr);
        configure(*particles, *rippleRoot);
        osg::ref_ptr<CullMatrixWitness> wrapped = new CullMatrixWitness;
        particles->setCullCallback(wrapped);
        simulation->setGpuScene(scene.mScene.get());
        ASSERT_NE(dynamic_cast<GpuParticleCallback*>(particles->getCullCallback()), nullptr);

        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setEnabled(false);
        cullFrame(*root, *view, 80, 0.0);
        EXPECT_EQ(wrapped->mMatrices.size(), 1u);
        EXPECT_TRUE(GpuSceneVkFixture::dynamics(*scene.mScene, 80).empty());
        scene.mScene->discardFrame(80);
        scene.mScene->setEnabled(true);
        simulation->setGpuScene(scene.mScene.get());

        simulation->emitRipple(osg::Vec3f(-40.f, 0.f, 0.f));
        cullFrame(*root, *view, 81, 1.0);
        scene.mScene->sealFrame(81);
        const std::vector<GpuSceneVkFixture::Dynamic> oldDynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 81);
        ASSERT_EQ(oldDynamic.size(), 1u);
        EXPECT_EQ(oldDynamic[0].mProducer, GpuProducer::Water);
        const auto oldSealed = GpuSceneVkFixture::sealed(*scene.mScene, 81);
        ASSERT_EQ(oldSealed.size(), 1u);
        ASSERT_NE(oldSealed[0], nullptr);
        ASSERT_LT(oldDynamic[0].mSnapshot, oldSealed[0]->mRanges.size());
        EXPECT_TRUE(oldSealed[0]->mParticles.empty());
        ASSERT_EQ(oldSealed[0]->mParticleViews.size(), 1u);
        EXPECT_EQ(oldSealed[0]->mParticleViews.front().mView.mNormal, osg::Vec4f(0.f, 0.f, 1.f, 0.f));
        const auto owner = particles->getSimulation();
        ASSERT_NE(owner, nullptr);
        EXPECT_EQ(particles->numParticles(), 0);

        simulation->clear();
        EXPECT_EQ(particles->getSimulation(), owner);
        EXPECT_EQ(particles->numParticles(), 0);
        cullFrame(*root, *view, 82, 2.0);
        scene.mScene->sealFrame(82);
        osg::observer_ptr<SceneUtil::ParticleSystem> retired = particles;
        osg::observer_ptr<osg::Node> removedRoot = rippleRoot;
        simulation.reset();
        particles = nullptr;
        rippleRoot = nullptr;
        EXPECT_TRUE(retired.valid());
        EXPECT_FALSE(removedRoot.valid());

        const RenderedScene oldFrame = renderScene(value, scene, *view, 81, 0);
        ASSERT_EQ(oldFrame.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(oldFrame, -40.f, 0.f, 0.25f);
        const RenderedScene cleared = renderScene(value, scene, *view, 82, 1);
        ASSERT_EQ(cleared.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(cleared, -40.f, 0.f, 0.73f);

        for (unsigned int frame = 83; frame != 83 + Vulkan::sFramesInFlight * 3; ++frame)
        {
            cullFrame(*root, *view, frame, 2.0 + (frame - 82) * 0.01);
            scene.mScene->sealFrame(frame);
            expectWorldAlpha(
                renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight), -40.f, 0.f, 0.73f);
        }
        EXPECT_FALSE(retired.valid());

        simulation = std::make_unique<RippleSimulation>(root, &resources);
        rippleRoot = findRoot();
        ASSERT_NE(rippleRoot, nullptr);
        particles = findParticles(*rippleRoot);
        ASSERT_NE(particles, nullptr);
        configure(*particles, *rippleRoot);
        simulation->setGpuScene(scene.mScene.get());
        simulation->emitRipple(osg::Vec3f(40.f, 0.f, 0.f));
        const unsigned int freshFrame = 84 + Vulkan::sFramesInFlight * 3;
        cullFrame(*root, *view, freshFrame - 1, 3.0);
        scene.mScene->discardFrame(freshFrame - 1);
        cullFrame(*root, *view, freshFrame, 4.0);
        scene.mScene->sealFrame(freshFrame);
        simulation.reset();
        const std::vector<GpuSceneVkFixture::Dynamic> freshDynamic
            = GpuSceneVkFixture::dynamics(*scene.mScene, freshFrame);
        ASSERT_EQ(freshDynamic.size(), 1u);
        EXPECT_EQ(freshDynamic[0].mProducer, GpuProducer::Water);
        const RenderedScene fresh = renderScene(value, scene, *view, freshFrame, freshFrame % Vulkan::sFramesInFlight);
        ASSERT_EQ(fresh.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(fresh, 40.f, 0.f, 0.25f);

        NifOsg::ParticleSystem nif;
        nif.setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        nif.setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
        osgParticle::Particle& nifTemplate = nif.getDefaultParticleTemplate();
        nifTemplate.setShape(osgParticle::Particle::QUAD);
        nifTemplate.setLifeTime(100.f);
        nifTemplate.setSizeRange(osgParticle::rangef(1.f, 1.f));
        osgParticle::Particle* nifParticle = nif.createParticle(nullptr);
        ASSERT_NE(nifParticle, nullptr);
        ASSERT_TRUE(nifParticle->update(0.0, false));
        osg::ref_ptr<osg::Geometry> nifGeometry = new osg::Geometry;
        ASSERT_TRUE(nif.buildGeometry(*nifGeometry, osg::Matrixf::identity(), 90));
        const auto* nifNormals = dynamic_cast<const osg::Vec3Array*>(nifGeometry->getNormalArray());
        ASSERT_NE(nifNormals, nullptr);
        ASSERT_EQ(nifNormals->size(), 1u);
        EXPECT_EQ((*nifNormals)[0], osg::Vec3f(0.3f, 0.3f, 0.3f));
    }

    TEST_F(MWRenderGpuSceneVk, resumes_particle_freeze)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 4.f);
        particles->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        particles->setParticleScaleReferenceFrame(osgParticle::ParticleSystem::LOCAL_COORDINATES);
        particles->setAlignVectors(osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f));
        particles->setFreezeOnCull(true);

        osg::ref_ptr<osg::Geode> particleRoot = particleNode(*particles);
        osg::ref_ptr<osg::Switch> branch = new osg::Switch;
        branch->addChild(particleRoot, true);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(branch);
        captured->addChild(updater);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->sealFrame(1);
        EXPECT_EQ(particles->getLastFrameNumber(), 1u);
        const RenderedScene empty = renderScene(value, scene, *view, 1, 0);
        ASSERT_EQ(empty.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(empty, -30.f, 0.f, 0.73f);

        osgParticle::Particle* particle = particles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(10.f, 0.f, 0.f));
        cullFrame(*root, *view, 2, 1.0);
        scene.mScene->sealFrame(2);
        const RenderedScene born = renderScene(value, scene, *view, 2, 1);
        expectWorldAlpha(born, -30.f, 0.f, 0.25f);
        expectWorldAlpha(born, -40.f, 0.f, 0.73f);

        branch->setAllChildrenOff();
        for (unsigned int frame = 3; frame <= 6; ++frame)
        {
            cullFrame(*root, *view, frame, static_cast<double>(frame - 1));
            scene.mScene->sealFrame(frame);
            EXPECT_TRUE(GpuSceneVkFixture::dynamics(*scene.mScene, frame).empty());
            scene.mScene->discardFrame(frame);
        }

        branch->setAllChildrenOn();
        cullFrame(*root, *view, 7, 6.0);
        scene.mScene->sealFrame(7);
        EXPECT_EQ(particles->getLastFrameNumber(), 7u);
        const RenderedScene resumed = renderScene(value, scene, *view, 7, 0);
        expectWorldAlpha(resumed, -10.f, 0.f, 0.25f);

        cullFrame(*root, *view, 8, 7.0);
        scene.mScene->sealFrame(8);
        const RenderedScene moved = renderScene(value, scene, *view, 8, 1);
        expectWorldAlpha(moved, 0.f, 0.f, 0.25f);
        expectWorldAlpha(moved, -10.f, 0.f, 0.73f);

        particle->kill();
        cullFrame(*root, *view, 9, 8.0);
        scene.mScene->sealFrame(9);
        const RenderedScene dead = renderScene(value, scene, *view, 9, 0);
        expectWorldAlpha(dead, 0.f, 0.f, 0.73f);

        for (const float y : { -64.f, -32.f, 32.f, 64.f })
        {
            osg::ref_ptr<osg::MatrixTransform> placement = new osg::MatrixTransform;
            placement->setMatrix(osg::Matrixd::translate(0.f, y, 0.f));
            placement->addChild(particleRoot);
            branch->addChild(placement, true);
        }
        cullFrame(*root, *view, 10, 9.0);
        scene.mScene->sealFrame(10);
        const RenderedScene evicted = renderScene(value, scene, *view, 10, 1);
        for (const float y : { -64.f, -32.f, 0.f, 32.f, 64.f })
            expectWorldAlpha(evicted, -40.f, y, 0.73f);

        for (unsigned int frame = 1; frame <= 10; ++frame)
            scene.mScene->discardFrame(frame);
        GpuSceneVkFixture::update(*scene.mScene, 11);
        particle = particles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f());
        cullFrame(*root, *view, 11, 10.0);
        scene.mScene->sealFrame(11);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 11).size(), 5u);
        const RenderedScene reborn = renderScene(value, scene, *view, 11, 0);
        for (const float y : { -64.f, -32.f, 0.f, 32.f, 64.f })
            expectWorldAlpha(reborn, -40.f, y, 0.25f);
        EXPECT_EQ(scene.mScene->state().mSkippedProgram, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, particles_use_depth_inputs)
    {
        Device& value = shared();

        {
            Scene scene(value);
            osg::ref_ptr<osg::Group> captured = new osg::Group;
            addParticleDepth(scene, *captured);
            osg::Group* root = scene.mScene->getNode();
            scene.mScene->capture(*captured, GpuProducer::Animation);
            root->addChild(captured);
            osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            cullFrame(*root, *view, 2, 1.0);
            scene.mScene->sealFrame(2);

            DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
            const DepthFrame rendered = renderDepth(value, scene, *view, 2, 0, targets, false);
            expectPixel(rendered, 0.07f, 0.25f, 0.845f);
            expectPixel(rendered, 0.07f, 0.75f, 0.3477f);
            expectPixel(rendered, 0.13f, 0.25f, 0.3477f);
            expectPixel(rendered, 0.13f, 0.75f, 0.845f);
            expectPixel(rendered, 0.30f, 0.5f, 0.179f);
            expectPixel(rendered, 0.50f, 0.5f, 0.845f);
            expectPixel(rendered, 0.70f, 0.5f, 0.845f);
            expectPixel(rendered, 0.90f, 0.5f, 0.845f);
            expectPixel(rendered, 0.40f, 0.16f, 0.6f);
            EXPECT_EQ(scene.mScene->state().mSkippedProgram, 0u);
            dropTargets(value, targets);
        }

        {
            Scene scene(value);
            PrecipScene fixture = makePrecipScene(scene, true);
            cullFrame(*fixture.mRoot, *fixture.mView, 1, 0.0);
            scene.mScene->discardFrame(1);
            cullFrame(*fixture.mRoot, *fixture.mView, 2, 1.0);
            const std::optional<PrecipViews> views = capturePrecipViews(*fixture.mView, *fixture.mCamera);
            ASSERT_TRUE(views.has_value());
            scene.mScene->sealFrame(2);
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
            ASSERT_FALSE(sealed.empty());
            ASSERT_NE(sealed.front(), nullptr);
            EXPECT_FALSE(sealed.front()->mVertices.empty());
            EXPECT_FALSE(sealed.front()->mIndices.empty());
            EXPECT_FALSE(sealed.front()->mParticles.empty());

            DepthTargets targets = makeTargets(value, 128, 64, VK_FORMAT_D32_SFLOAT);
            const Vulkan::ImageHandle ortho = makePrecipTarget(value);
            const DepthFrame rendered = renderPrecipFrame(value, scene, 2, 1, targets, ortho, *views, false);
            expectPrecipA(rendered);
            EXPECT_EQ(rendered.mDraws, 2u);
            EXPECT_EQ(scene.mScene->state().mSkippedProgram, 0u);
            dropTargets(value, targets);
            Vulkan::destroyTarget(*value.mDevice, ortho);
        }
    }
    TEST_F(MWRenderGpuSceneVk, matches_particle_operators)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        std::uint32_t frame = 0;
        const auto compare = [&](const std::vector<osg::ref_ptr<osgParticle::Operator>>& operators) {
            constexpr unsigned int capacity = 9;
            osg::ref_ptr<NifOsg::ParticleSystem> cpu = makeParticles(*material, 1.f, 2.f);
            osg::ref_ptr<NifOsg::ParticleSystem> gpu = makeParticles(*material, 1.f, 2.f);
            osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
            const std::array<float, 8> ages{ -0.2f, 0.f, 0.15f, 0.3f, 0.45f, 0.6f, 0.9f, 1.1f };
            const std::array<osg::Vec3f, 8> positions{ osg::Vec3f(0.f, 0.f, 0.1f), osg::Vec3f(0.f, 0.f, -0.1f),
                osg::Vec3f(0.f, 0.f, 0.1f), osg::Vec3f(6.f, 0.f, 0.1f), osg::Vec3f(0.f, 0.f, 1.1f),
                osg::Vec3f(0.f, 0.f, 0.9f), osg::Vec3f(0.f, 0.f, -1.1f), osg::Vec3f(0.f, 0.f, 0.f) };
            for (unsigned int i = 0; i < ages.size(); ++i)
            {
                osgParticle::Particle particle = NifOsg::ParticleAgeSetter(ages[i] * 10.f);
                particle.setShape(osgParticle::Particle::QUAD);
                particle.setLifeTime(10.f);
                particle.setPosition(positions[i]);
                particle.setVelocity(osg::Vec3f(0.f, 0.f, i == 7 ? 0.f : (i % 2 ? 2.f : -2.f)));
                particle.setSizeRange(osgParticle::rangef(2.f, 2.f));
                ASSERT_NE(cpu->createParticle(&particle), nullptr);
                ASSERT_NE(gpu->createParticle(&particle), nullptr);
            }
            std::array<SceneUtil::ParticleState, capacity> initial{};
            std::array<std::uint32_t, capacity> free{};
            SceneUtil::ParticleInitial input{ initial, free };
            ASSERT_TRUE(gpu->startSimulation(input));
            ASSERT_EQ(input.mSlots.mUsed, ages.size());
            ASSERT_EQ(input.mSlots.mFreeCount, 0u);
            const auto slots = particleSlots(
                capacity, input.mSlots.mUsed, std::span<const std::uint32_t>(free).first(input.mSlots.mFreeCount));
            for (const auto& operation : operators)
            {
                program->setParticleSystem(cpu);
                operation->beginOperate(program);
                operation->operateParticles(cpu, 0.25);
                operation->endOperate();
                program->setParticleSystem(gpu);
                operation->beginOperate(program);
                operation->operateParticles(gpu, 0.25);
                operation->endOperate();
            }
            const SceneUtil::ParticleBatch batch = gpu->sealSimulation();
            value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
            ASSERT_TRUE(device.grow(device.mHit, sizeof(initial) + slots.size() * sizeof(slots.front())));
            device.upload(device.mHit, 0, initial.data(), sizeof(initial));
            device.upload(device.mHit, sizeof(initial), slots.data(), slots.size() * sizeof(slots.front()));
            if (!batch.mSteps.empty())
            {
                ASSERT_NE(device.stream(device.mParticles, batch.mSteps.data(),
                              batch.mSteps.size() * sizeof(SceneUtil::ParticleStep)),
                    0u);
                const ParticleTask task{ device.mHit.mAddress, device.mParticles.mAddress, capacity, 0,
                    static_cast<std::uint32_t>(batch.mSteps.size()), sizeof(initial) / sizeof(std::uint32_t) };
                ASSERT_NE(device.stream(device.mParticleSteps, &task, sizeof(task)), 0u);
                device.barrier();
                const ParticleParams params{ device.mParticleSteps.mAddress };
                ASSERT_TRUE(device.dispatch(GpuSceneVkFixture::Device::StageSimulate, &params, sizeof(params), 1, 1));
            }
            device.barrier();
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            const auto states = mapArena<SceneUtil::ParticleState>(value, device.mHit, 0, capacity);
            ASSERT_EQ(states.size(), capacity);
            for (unsigned int i = 0; i < ages.size(); ++i)
            {
                SCOPED_TRACE(i);
                const SceneUtil::ParticleState expected = SceneUtil::packParticle(*cpu->getParticle(i));
                EXPECT_NEAR((states[i].mPositionAge - expected.mPositionAge).length(), 0.f, 0.0001f);
                EXPECT_NEAR((states[i].mVelocityLife - expected.mVelocityLife).length(), 0.f, 0.0001f);
                EXPECT_NEAR((states[i].mSizeAlpha - expected.mSizeAlpha).length(), 0.f, 0.0001f);
                EXPECT_NEAR((states[i].mColorStart - expected.mColorStart).length(), 0.f, 0.0001f);
                EXPECT_NEAR((states[i].mColorEnd - expected.mColorEnd).length(), 0.f, 0.0001f);
            }
            EXPECT_FLOAT_EQ(states.back().mAngleAlive.w(), 0.f);
        };
        for (const auto& times : { osg::Vec2f(0.f, 0.f), osg::Vec2f(3.f, 4.f), osg::Vec2f(20.f, 20.f) })
        {
            SCOPED_TRACE("grow/fade");
            compare({ new NifOsg::GrowFadeAffector(times.x(), times.y()) });
        }
        for (const auto type : { Nif::ForceType::Wind, Nif::ForceType::Point })
        {
            for (const float decay : { 0.f, 0.7f })
            {
                SCOPED_TRACE("gravity");
                Nif::NiGravity gravity;
                gravity.mForce = 4.f;
                gravity.mType = type;
                gravity.mPosition.set(0.f, 0.f, 0.f);
                gravity.mDirection.set(0.f, 2.f, 1.f);
                gravity.mDecay = decay;
                compare({ new NifOsg::GravityAffector(&gravity) });
            }
        }
        for (const auto decay : { Nif::DecayType::None, Nif::DecayType::Linear, Nif::DecayType::Exponential })
        {
            for (const auto symmetry :
                { Nif::SymmetryType::Spherical, Nif::SymmetryType::Cylindrical, Nif::SymmetryType::Planar })
            {
                SCOPED_TRACE("bomb");
                Nif::NiParticleBomb bomb;
                bomb.mRange = 2.f;
                bomb.mStrength = 4.f;
                bomb.mDecayType = decay;
                bomb.mSymmetryType = symmetry;
                bomb.mPosition.set(0.f, 0.f, 0.f);
                bomb.mDirection.set(0.f, 2.f, 1.f);
                compare({ new NifOsg::ParticleBomb(&bomb) });
            }
        }
        Nif::NiPlanarCollider plane;
        plane.mBounceFactor = 0.7f;
        plane.mExtents.set(4.f, 10.f);
        plane.mPosition.set(0.f, 0.f, 0.f);
        plane.mXVector.set(1.f, 0.f, 0.f);
        plane.mYVector.set(0.f, 1.f, 0.f);
        plane.mPlaneNormal.set(0.f, 0.f, -1.f);
        plane.mPlaneDistance = 0.f;
        compare({ new NifOsg::PlanarCollider(&plane) });
        Nif::NiSphericalCollider sphere;
        sphere.mBounceFactor = 0.8f;
        sphere.mRadius = 1.f;
        sphere.mCenter.set(0.f, 0.f, 0.f);
        compare({ new NifOsg::SphericalCollider(&sphere) });
        for (const auto interpolation : { Nif::InterpolationType_Linear, Nif::InterpolationType_Constant,
                 Nif::InterpolationType_Quadratic, Nif::InterpolationType_TCB })
        {
            SCOPED_TRACE("color");
            auto keys = std::make_shared<Nif::Vector4KeyMap>();
            keys->mInterpolationType = interpolation;
            for (unsigned int i = 0; i < 7; ++i)
            {
                Nif::KeyT<osg::Vec4f> key;
                key.mValue.set(i * 0.1f, 1.f - i * 0.05f, 0.2f, 0.3f + i * 0.05f);
                key.mInTan.set(0.2f, 0.4f, -0.3f, -0.2f);
                key.mOutTan.set(-0.1f, 0.3f, 0.2f, 0.1f);
                keys->mKeys.emplace_back(i * 0.15f, key);
            }
            Nif::NiColorData color;
            color.mKeyMap = keys;
            compare({ new NifOsg::GrowFadeAffector(3.f, 4.f), new NifOsg::ParticleColorAffector(&color),
                new NifOsg::PlanarCollider(&plane) });
        }
        compare({ new NifOsg::ParticleColorAffector });
        osg::ref_ptr<NifOsg::GrowFadeAffector> disabled = new NifOsg::GrowFadeAffector(3.f, 4.f);
        disabled->setEnabled(false);
        compare({ disabled });
    }

    TEST_F(MWRenderGpuSceneVk, reloads_fixed_compute)
    {
        Device& value = shared();
        const auto root = TestingOpenMW::currentTestDirPath();
        std::filesystem::copy(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders", root,
            std::filesystem::copy_options::recursive);
        struct SettingsGuard
        {
            float mIndirect = Settings::shaders().mIndirectLight;
            bool mWorldShadows = Settings::shadows().mLocalWorldShadows;
            bool mActorShadows = Settings::shadows().mLocalActorShadows;
            ~SettingsGuard()
            {
                Settings::shaders().mIndirectLight.set(mIndirect);
                Settings::shadows().mLocalWorldShadows.set(mWorldShadows);
                Settings::shadows().mLocalActorShadows.set(mActorShadows);
            }
        } settings;
        Settings::shaders().mIndirectLight.set(0.f);
        Settings::shadows().mLocalWorldShadows.set(false);
        // The slot pass follows the define generation too.
        Settings::shadows().mLocalActorShadows.set(false);
        Shader::ShaderManager shaders;
        shaders.setShaderPath(root);
        auto globalDefines = TestingOpenMW::collectVulkanDefaults(root);
        shaders.setGlobalDefines(globalDefines);
        osg::ref_ptr<osg::Stats> stats = new osg::Stats("test");
        GpuScene scene(shaders, *stats);
        scene.attachDevice(sceneDevice(value));
        auto& device = GpuSceneVkFixture::device(scene);
        using Stage = GpuSceneVkFixture::Device::Stage;
        device.mParticles.mHost = true;
        const auto reload = [&](const char* name, const std::string& from, const std::string& to) {
            const auto path = root / name;
            std::ifstream stream(path);
            std::string source{ std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
            const auto offset = source.find(from);
            ASSERT_NE(offset, std::string::npos);
            source.replace(offset, from.size(), to);
            std::ofstream(path) << source;
            std::filesystem::last_write_time(
                path, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));
            osgViewer::Viewer viewer;
            shaders.triggerShaderReload();
            shaders.update(viewer);
        };
        SceneUtil::ParticleState particle{};
        particle.mPositionAge = { 3.f, 4.f, -20.f, 1.f };
        particle.mAngleAlive.w() = 1.f;
        particle.mCurrent = { 1.f, 1.f, 0.f, 20.f };
        particle.mColor = { 1.f, 0.f, 0.f, 1.f };
        const auto slots = particleSlots(1, 1, {});
        SceneUtil::ParticleView view;
        view.mXAxis = { 1.f, 0.f, 0.f, 1.f };
        view.mYAxis = { 0.f, 1.f, 0.f, 1.f };
        view.mNormal = { 0.f, 0.f, 1.f, 0.f };
        view.mOptions.x() = 1.f;
        using Params = GpuSceneVkFixture::ParticleViewParams;
        for (unsigned int phase = 0; phase < 5; ++phase)
        {
            SCOPED_TRACE(phase);
            const auto generation = shaders.getDefineGeneration();
            const auto pipelines = device.mPipelines;
            const auto compiles = device.mCompiles;
            const auto count = device.mPipelineCount;
            Stage changed = Stage::StageCount;
            if (phase == 1)
            {
                auto defines = shaders.getGlobalDefines();
                defines["fixedReloadControl"] = "1";
                shaders.setGlobalDefines(defines);
            }
            else if (phase == 2)
            {
                ASSERT_NO_FATAL_FAILURE(reload("compatibility/gpuscene_particleview.comp",
                    "vec4 color = particle.color;", "vec4 color = particle.color.grba;"));
                changed = Stage::StageParticleView;
            }
            else if (phase == 3)
            {
                ASSERT_NO_FATAL_FAILURE(reload(
                    "compatibility/gpuscene_downsample.comp", "return min(left, right);", "return max(left, right);"));
                changed = Stage::StageDownsample;
            }
            else if (phase == 4)
                changed = Stage::StageDownsampleSamples;
            if (phase > 0 && phase < 4)
            {
                ASSERT_GT(shaders.getDefineGeneration(), generation);
            }
            value.mRing->begin(phase % Vulkan::sFramesInFlight);
            scene.prepareCompute(phase == 3 ? VK_SAMPLE_COUNT_1_BIT : VK_SAMPLE_COUNT_4_BIT);
            if (phase != 0)
            {
                for (std::size_t stage = 0; stage < pipelines.size(); ++stage)
                {
                    SCOPED_TRACE(stage);
                    if (stage == changed)
                        EXPECT_NE(device.mPipelines[stage], pipelines[stage]);
                    else
                        EXPECT_EQ(device.mPipelines[stage], pipelines[stage]);
                }
                EXPECT_EQ(device.mCompiles, compiles + (phase == 1 ? 0 : 1));
                EXPECT_EQ(device.mPipelineCount, count);
            }
            ASSERT_TRUE(device.grow(device.mHit, sizeof(particle) + slots.size() * sizeof(slots.front())));
            device.upload(device.mHit, 0, &particle, sizeof(particle));
            device.upload(device.mHit, sizeof(particle), slots.data(), slots.size() * sizeof(slots.front()));
            ASSERT_NE(device.stream(device.mView, &view, sizeof(view)), 0u);
            const SceneUtil::ParticleQuad blank{};
            ASSERT_NE(device.stream(device.mParticles, &blank, sizeof(blank)), 0u);
            device.barrier();
            const Params params{ device.mHit.mAddress, device.mView.mAddress, device.mHit.mAddress + sizeof(particle),
                device.mParticles.mAddress, 1, 0 };
            const auto misses = Clockwork::CompileScope::misses();
            {
                Clockwork::CompileScope gameplay(Clockwork::Compiles::Rejected);
                ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, 1));
            }
            EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
            device.barrier();
            value.mRing->submit({}, {});
            value.mRing->waitAll();
            const auto result = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, 1);
            EXPECT_EQ(result.front().mPosition, osg::Vec3f(3.f, 4.f, -20.f));
            EXPECT_EQ(
                result.front().mColor, phase < 2 ? osg::Vec4f(1.f, 0.f, 0.f, 1.f) : osg::Vec4f(0.f, 1.f, 0.f, 1.f));
        }
        scene.detachDevice();
    }

    TEST_F(MWRenderGpuSceneVk, generates_resident_particle_views)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        device.mCount.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleBounds]);
        constexpr std::uint32_t quadBase = 2;
        using ViewParams = GpuSceneVkFixture::ParticleViewParams;
        for (const std::uint32_t capacity : { 130u, 499u, 512u, 513u })
        {
            SCOPED_TRACE(capacity);
            std::vector<SceneUtil::ParticleState> initial(capacity);
            for (unsigned int frame = 0; frame < 9; ++frame)
            {
                SCOPED_TRACE(frame);
                osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
                system->setSortMode(static_cast<osgParticle::ParticleSystem::SortMode>(frame % 3));
                system->setParticleAlignment(
                    frame % 2 == 0 ? osgParticle::ParticleSystem::BILLBOARD : osgParticle::ParticleSystem::FIXED);
                system->setParticleScaleReferenceFrame(frame % 3 == 0 ? osgParticle::ParticleSystem::WORLD_COORDINATES
                                                                      : osgParticle::ParticleSystem::LOCAL_COORDINATES);
                system->setLevelOfDetail(frame < 3 ? 1 : 3);
                system->setVisibilityDistance(frame < 3 ? -1.0 : 80.0);
                system->setUserValue("nearFade", frame != 0);
                system->setAlignVectors(osg::Vec3f(0.8f, 0.2f, 0.f), osg::Vec3f(-0.1f, 1.1f, 0.f));
                for (unsigned int i = 0; i < capacity; ++i)
                {
                    osgParticle::Particle* particle = system->createParticle(nullptr);
                    *particle = NifOsg::ParticleAgeSetter(0.05f + 0.002f * i);
                    particle->setLifeTime(2.f);
                    const float size = 1.f + 0.01f * i;
                    particle->setSizeRange(osgParticle::rangef(size, size));
                    particle->setAlphaRange(osgParticle::rangef(0.7f, 0.7f));
                    const osg::Vec4f colour(0.1f, 0.2f, 0.3f + 0.001f * i, 0.4f);
                    particle->setColorRange(osgParticle::rangev4(colour, colour));
                    particle->setPosition(
                        osg::Vec3f(i * 0.1f, i * 0.03f, (frame % 3 == 1 ? 1.f : -1.f) * (0.1f + i * 0.7f)));
                    particle->setTextureTileRange(4, 2, 1, 7);
                    if (i % 2 == 0)
                        particle->setAngle(osg::Vec3f(0.1f + i * 0.002f, -0.2f, 0.3f));
                    if (frame >= 6)
                        particle->setPosition(
                            osg::Vec3f(i * 0.1f, i * 0.03f, i % 3 == 0 ? -0.f : (i % 3 == 1 ? 0.f : -20.f)));
                    if (i % 11 == 3 || frame == 7)
                        particle->kill();
                }
                const osg::Matrix modelView = osg::Matrix::scale(1.5, 0.75, 2.0)
                    * osg::Matrix::rotate(0.2, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrix::translate(2.0, 3.0, 0.0);
                osg::ref_ptr<osgUtil::CullVisitor> visitor = new osgUtil::CullVisitor;
                visitor->pushViewport(new osg::Viewport(0, 0, 128, 128));
                visitor->pushProjectionMatrix(new osg::RefMatrix(osg::Matrix::ortho(-100, 100, -100, 100, 1, 1000)));
                visitor->pushModelViewMatrix(new osg::RefMatrix(modelView), osg::Transform::ABSOLUTE_RF);
                system->update(0.0, *visitor);
                visitor->popModelViewMatrix();
                visitor->popProjectionMatrix();
                visitor->popViewport();
                unsigned int alive = 0;
                auto slots = particleSlots(capacity, capacity, {});
                const auto orderBase = 4 + ((capacity + 1u) & ~1u);
                for (unsigned int i = 0; i < capacity; ++i)
                {
                    const auto* particle = system->getParticle(i);
                    const unsigned int target
                        = system->getSortMode() == osgParticle::ParticleSystem::NO_SORT ? i : capacity - i - 1;
                    initial[target] = SceneUtil::packParticle(*particle);
                    slots[orderBase + i * 2 + 1] = target;
                    alive += particle->isAlive();
                }
                std::vector<SceneUtil::ParticleQuad> expected;
                system->appendQuads(expected, modelView, frame + 1);
                if (frame < 6)
                {
                    ASSERT_FALSE(expected.empty());
                }
                const auto snapshot = system->particleView(modelView, frame + 1);
                EXPECT_EQ(system->getLastFrameNumber(), frame + 1);
                const unsigned int count = (capacity + snapshot.mDetail - 1) / snapshot.mDetail;
                value.mRing->begin(frame % Vulkan::sFramesInFlight);
                const auto stateBytes = initial.size() * sizeof(initial.front());
                ASSERT_TRUE(device.grow(device.mHit, stateBytes + slots.size() * sizeof(slots.front())));
                device.upload(device.mHit, 0, initial.data(), stateBytes);
                device.upload(device.mHit, stateBytes, slots.data(), slots.size() * sizeof(slots.front()));
                ASSERT_NE(device.stream(device.mView, &snapshot, sizeof(snapshot)), 0);
                std::vector<SceneUtil::ParticleQuad> blank(count + quadBase + 1);
                for (SceneUtil::ParticleQuad& quad : blank)
                    quad.mXAxis.set(1.f, 1.f, 1.f);
                blank[0].mPosition.x() = 123.f;
                blank.back().mPosition.x() = 456.f;
                ASSERT_NE(device.stream(device.mParticles, blank.data(), blank.size() * sizeof(blank.front())), 0);
                ASSERT_TRUE(device.grow(device.mCount, 2 * sizeof(osg::Vec4f)));
                ASSERT_NE(device.mParticles.mMapped, nullptr);
                ASSERT_NE(device.mCount.mMapped, nullptr);
                device.barrier();
                const ViewParams viewParams{ device.mHit.mAddress, device.mView.mAddress,
                    device.mHit.mAddress + stateBytes, device.mParticles.mAddress, capacity, quadBase };
                const std::uint32_t groups = (count + 63) / 64;
                ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, viewParams, groups));
                ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleBounds(
                    device, device.mHit.mAddress, device.mCount.mAddress, capacity));
                device.barrier();
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
                const auto mapped = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, quadBase, count);
                const std::vector<SceneUtil::ParticleQuad> quads(mapped.begin(), mapped.end());
                std::size_t next = 0;
                for (const auto& actual : quads)
                {
                    if (actual.mXAxis.length2() == 0.f && actual.mYAxis.length2() == 0.f)
                    {
                        EXPECT_FLOAT_EQ(actual.mColor.a(), 0.f);
                        continue;
                    }
                    ASSERT_LT(next, expected.size());
                    const auto& wanted = expected[next++];
                    EXPECT_NEAR((actual.mPosition - wanted.mPosition).length(), 0.f, 0.0001f);
                    EXPECT_NEAR((actual.mXAxis - wanted.mXAxis).length(), 0.f, 0.0001f);
                    EXPECT_NEAR((actual.mYAxis - wanted.mYAxis).length(), 0.f, 0.0001f);
                    EXPECT_NEAR((actual.mNormal - wanted.mNormal).length(), 0.f, 0.0001f);
                    EXPECT_NEAR((actual.mColor - wanted.mColor).length(), 0.f, 0.0001f);
                    EXPECT_NEAR((actual.mTexCoords - wanted.mTexCoords).length(), 0.f, 0.0001f);
                }
                EXPECT_EQ(next, expected.size());
                value.mRing->begin((frame + 1) % Vulkan::sFramesInFlight);
                device.upload(device.mParticles, 0, blank.data(), blank.size() * sizeof(blank.front()));
                device.barrier();
                const ViewParams reference = viewParams;
                ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, reference, 1));
                device.barrier();
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
                const auto referenceQuads
                    = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, quadBase, count);
                ASSERT_EQ(quads.size(), referenceQuads.size());
                EXPECT_EQ(std::memcmp(quads.data(), referenceQuads.data(), quads.size() * sizeof(quads.front())), 0);
                const auto entire = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
                EXPECT_FLOAT_EQ(entire.front().mPosition.x(), 123.f);
                EXPECT_FLOAT_EQ(entire.back().mPosition.x(), 456.f);
                const auto bounds = mapArena<osg::Vec4f>(value, device.mCount, 0, 2);
                EXPECT_FLOAT_EQ(bounds[0].w(), static_cast<float>(alive));
                const auto& expectedBounds = system->getBoundingBox();
                if (frame != 7)
                    for (unsigned int axis = 0; axis < 3; ++axis)
                    {
                        EXPECT_NEAR(bounds[0][axis], expectedBounds._min[axis], 0.0001f);
                        EXPECT_NEAR(bounds[1][axis], expectedBounds._max[axis], 0.0001f);
                    }
            }
            std::fill(initial.begin(), initial.end(), SceneUtil::ParticleState{});
            value.mRing->begin(0);
            device.upload(device.mHit, 0, initial.data(), initial.size() * sizeof(initial.front()));
            device.barrier();
            ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleBounds(
                device, device.mHit.mAddress, device.mCount.mAddress, capacity));
            device.barrier();
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            const auto emptyBounds = mapArena<osg::Vec4f>(value, device.mCount, 0, 2);
            EXPECT_FLOAT_EQ(emptyBounds[0].w(), 0.f);
            for (unsigned int axis = 0; axis < 3; ++axis)
            {
                EXPECT_GT(emptyBounds[0][axis], std::numeric_limits<float>::max());
                EXPECT_LT(emptyBounds[1][axis], -std::numeric_limits<float>::max());
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, batches_particle_views_exactly)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        device.mCount.mHost = true;
        // Plain, level-of-detail and near-first sorted renders.
        constexpr std::array<std::uint32_t, 3> capacities{ 130, 513, 40 };
        const osg::Matrix modelView
            = osg::Matrix::rotate(0.2, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrix::translate(2.0, 3.0, -60.0);
        std::vector<SceneUtil::ParticleView> views;
        std::vector<GpuSceneVkFixture::Device::ParticleTask> tasks;
        std::vector<std::byte> inputs;
        std::uint32_t quadCount = 1;
        for (std::size_t render = 0; render < capacities.size(); ++render)
        {
            const std::uint32_t capacity = capacities[render];
            osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
            system->setLevelOfDetail(render == 1 ? 3 : 1);
            system->setVisibilityDistance(render == 0 ? 80.0 : -1.0);
            for (std::uint32_t i = 0; i < capacity; ++i)
            {
                osgParticle::Particle* particle = system->createParticle(nullptr);
                *particle = NifOsg::ParticleAgeSetter(0.05f + 0.002f * i);
                particle->setLifeTime(2.f);
                const float size = 1.f + 0.01f * i;
                particle->setSizeRange(osgParticle::rangef(size, size));
                particle->setPosition(osg::Vec3f(i * 0.1f, i * 0.03f, -0.5f * static_cast<float>(i + render)));
                if (i % 9 == 4)
                    particle->kill();
            }
            osg::ref_ptr<osgUtil::CullVisitor> visitor = new osgUtil::CullVisitor;
            visitor->pushViewport(new osg::Viewport(0, 0, 128, 128));
            visitor->pushProjectionMatrix(new osg::RefMatrix(osg::Matrix::ortho(-100, 100, -100, 100, 1, 1000)));
            visitor->pushModelViewMatrix(new osg::RefMatrix(modelView), osg::Transform::ABSOLUTE_RF);
            system->update(0.0, *visitor);
            visitor->popModelViewMatrix();
            visitor->popProjectionMatrix();
            visitor->popViewport();
            std::vector<SceneUtil::ParticleState> states(capacity);
            for (std::uint32_t i = 0; i < capacity; ++i)
                states[i] = SceneUtil::packParticle(*system->getParticle(i));
            const std::vector<std::uint32_t> slots = particleSlots(capacity, capacity, {});
            SceneUtil::ParticleView view = system->particleView(modelView, 1);
            view.mNearFirst = render == 2 ? 1 : 0;
            const std::size_t stateBytes = states.size() * sizeof(states.front());
            const std::size_t slotBytes = slots.size() * sizeof(slots.front());
            const std::size_t offset = inputs.size();
            inputs.resize(offset + stateBytes + (slotBytes + 15) / 16 * 16);
            std::memcpy(inputs.data() + offset, states.data(), stateBytes);
            std::memcpy(inputs.data() + offset + stateBytes, slots.data(), slotBytes);
            GpuSceneVkFixture::Device::ParticleTask task;
            task.mStates = offset;
            task.mSlots = offset + stateBytes;
            task.mCapacity = capacity;
            task.mQuadBase = quadCount;
            tasks.push_back(task);
            views.push_back(view);
            quadCount += (capacity + view.mDetail - 1) / view.mDetail;
        }
        std::vector<SceneUtil::ParticleQuad> blank(quadCount + 1);
        for (SceneUtil::ParticleQuad& quad : blank)
            quad.mXAxis.set(1.f, 1.f, 1.f);
        const auto expand = [&](bool batched) {
            value.mRing->begin(batched ? 0 : 1);
            if (batched)
            {
                EXPECT_TRUE(device.grow(device.mHit, inputs.size()));
                device.upload(device.mHit, 0, inputs.data(), inputs.size());
                for (GpuSceneVkFixture::Device::ParticleTask& task : tasks)
                {
                    task.mStates += device.mHit.mAddress;
                    task.mSlots += device.mHit.mAddress;
                }
            }
            EXPECT_NE(device.stream(device.mParticles, blank.data(), blank.size() * sizeof(blank.front())), 0u);
            EXPECT_NE(device.stream(device.mView, views.data(), views.size() * sizeof(views.front())), 0u);
            device.barrier();
            if (batched)
                device.expandParticleViews(views, tasks);
            else
                for (std::size_t render = 0; render < tasks.size(); ++render)
                {
                    const GpuSceneVkFixture::Device::ParticleTask& task = tasks[render];
                    const GpuSceneVkFixture::ParticleViewParams params{ task.mStates,
                        device.mView.mAddress + render * sizeof(SceneUtil::ParticleView), task.mSlots,
                        device.mParticles.mAddress, task.mCapacity, task.mQuadBase };
                    EXPECT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, task.mGroups));
                }
            device.barrier();
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            const auto quads = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
            return std::vector<SceneUtil::ParticleQuad>(quads.begin(), quads.end());
        };
        const std::vector<SceneUtil::ParticleQuad> batched = expand(true);
        const std::vector<SceneUtil::ParticleQuad> single = expand(false);
        ASSERT_EQ(batched.size(), single.size());
        EXPECT_EQ(std::memcmp(batched.data(), single.data(), batched.size() * sizeof(batched.front())), 0);
        // Every render wrote its range and nothing else.
        EXPECT_EQ(std::memcmp(&batched.front(), &blank.front(), sizeof(blank.front())), 0);
        EXPECT_EQ(std::memcmp(&batched.back(), &blank.back(), sizeof(blank.back())), 0);
        for (const GpuSceneVkFixture::Device::ParticleTask& task : tasks)
        {
            EXPECT_GT(task.mGroups, 0u);
            EXPECT_NE(std::memcmp(&batched[task.mQuadBase], &blank[task.mQuadBase], sizeof(blank.front())), 0);
        }

        // One bounds dispatch equals one per system.
        std::vector<GpuSceneVkFixture::ParticleBoundsTask> boundsTasks;
        boundsTasks.reserve(tasks.size());
        for (const GpuSceneVkFixture::Device::ParticleTask& task : tasks)
            boundsTasks.push_back({ task.mStates, task.mCapacity, 0 });
        const VkDeviceSize boundsBytes = 2 * sizeof(osg::Vec4f);
        ASSERT_TRUE(device.grow(device.mCount, 2 * boundsTasks.size() * boundsBytes));
        value.mRing->begin(0);
        ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleBounds(device, boundsTasks, device.mCount.mAddress));
        for (std::size_t system = 0; system < boundsTasks.size(); ++system)
        {
            ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleBounds(device,
                std::span<const GpuSceneVkFixture::ParticleBoundsTask>(&boundsTasks[system], 1),
                device.mCount.mAddress + (boundsTasks.size() + system) * boundsBytes));
        }
        device.barrier();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const auto bounds = mapArena<osg::Vec4f>(value, device.mCount, 0, 4 * boundsTasks.size());
        EXPECT_EQ(
            std::memcmp(bounds.data(), bounds.data() + 2 * boundsTasks.size(), boundsTasks.size() * boundsBytes), 0);
        for (std::size_t system = 0; system < boundsTasks.size(); ++system)
        {
            EXPECT_GT(bounds[2 * system].w(), 0.f) << system;
        }
    }

    TEST_F(MWRenderGpuSceneVk, orders_layered_particle_views)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        using Params = GpuSceneVkFixture::ParticleViewParams;
        constexpr std::array<float, 6> depths{ 30.f, 10.f, 20.f, 10.f, 5.f, 40.f };
        constexpr std::array<unsigned int, 6> original{ 0, 1, 2, 3, 4, 5 };
        constexpr std::array<unsigned int, 6> sorted{ 1, 3, 2, 0, 5, 4 };
        struct Case
        {
            std::uint32_t mCapacity;
            std::uint32_t mDetail;
            std::uint32_t mNearFirst;
            std::array<unsigned int, 6> mOrder;
        };
        const std::array<Case, 8> cases{ { { 7, 1, 0, original }, { 7, 1, 1, sorted }, { 511, 1, 1, sorted },
            { 512, 1, 1, sorted }, { 513, 1, 1, original }, { 1024, 2, 1, sorted }, { 1536, 3, 1, sorted },
            { 1537, 3, 1, original } } };
        for (const Case& test : cases)
        {
            SCOPED_TRACE(test.mCapacity);
            SCOPED_TRACE(test.mDetail);
            SCOPED_TRACE(test.mNearFirst);
            const std::uint32_t count = (test.mCapacity + test.mDetail - 1) / test.mDetail;
            const std::uint32_t used = static_cast<std::uint32_t>(depths.size()) * test.mDetail;
            std::vector<SceneUtil::ParticleState> states(test.mCapacity);
            auto slots = particleSlots(test.mCapacity, used, {});
            const std::size_t orderBase = 4 + ((test.mCapacity + 1u) & ~1u);
            for (std::uint32_t logical = 0; logical < used; ++logical)
            {
                const std::uint32_t source = test.mCapacity - logical - 1;
                slots[orderBase + static_cast<std::size_t>(logical) * 2 + 1] = source;
                states[source].mPositionAge.set(999.f, 0.f, -1.f, 1.f);
                states[source].mAngleAlive.w() = 1.f;
                states[source].mCurrent.set(1.f, 1.f, 0.f, 0.f);
            }
            std::array<SceneUtil::ParticleQuad, 6> records{};
            for (std::size_t rank = 0; rank < depths.size(); ++rank)
            {
                const auto source = test.mCapacity - rank * test.mDetail - 1;
                auto& state = states[source];
                state.mPositionAge.set(static_cast<float>(rank + 1), 0.f, -depths[rank], 1.f);
                state.mColor.set(0.25f, static_cast<float>(rank) * 0.125f, 0.5f, 0.75f);
                state.mTexCoords.set(0.125f, 0.25f, 0.5f, 0.75f);
                if (rank < 4)
                    records[rank]
                        = { osg::Vec3f(static_cast<float>(rank + 1), 0.f, -depths[rank]), osg::Vec3f(1.f, 0.f, 0.f),
                              osg::Vec3f(0.f, 1.f, 0.f), osg::Vec3f(0.f, 0.f, 1.f), state.mColor, state.mTexCoords };
                if (rank == 4)
                    state.mAngleAlive.w() = 0.f;
                if (rank == 5)
                    state.mCurrent.w() = 100.f;
            }
            SceneUtil::ParticleView view;
            view.mXAxis.set(1.f, 0.f, 0.f, 1.f);
            view.mYAxis.set(0.f, 1.f, 0.f, 1.f);
            view.mNormal.set(0.f, 0.f, 1.f, 0.f);
            view.mOptions.set(1.f, 50.f, 0.f, 0.f);
            view.mAlignment = 1;
            view.mDetail = test.mDetail;
            view.mSort = 1;
            view.mNearFirst = test.mNearFirst;
            std::vector<SceneUtil::ParticleQuad> wanted(count);
            for (std::size_t rank = 0; rank < test.mOrder.size(); ++rank)
                wanted[rank] = records[test.mOrder[rank]];
            std::vector<SceneUtil::ParticleQuad> blank(count + 2);
            for (auto& quad : blank)
                quad.mPosition.x() = 123.f;
            value.mRing->begin(0);
            const std::size_t stateBytes = states.size() * sizeof(states.front());
            ASSERT_TRUE(device.grow(device.mHit, stateBytes + slots.size() * sizeof(slots.front())));
            device.upload(device.mHit, 0, states.data(), stateBytes);
            device.upload(device.mHit, stateBytes, slots.data(), slots.size() * sizeof(slots.front()));
            ASSERT_NE(device.stream(device.mView, &view, sizeof(view)), 0u);
            ASSERT_NE(device.stream(device.mParticles, blank.data(), blank.size() * sizeof(blank.front())), 0u);
            device.barrier();
            const Params params{ device.mHit.mAddress, device.mView.mAddress, device.mHit.mAddress + stateBytes,
                device.mParticles.mAddress, test.mCapacity, 1 };
            ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, (count + 63) / 64));
            device.barrier();
            value.mRing->submit({}, {});
            value.mRing->waitAll();
            const auto actual = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 1, count);
            for (std::size_t rank = 0; rank < wanted.size(); ++rank)
            {
                SCOPED_TRACE(rank);
                EXPECT_EQ(std::memcmp(&actual[rank], &wanted[rank], sizeof(wanted[rank])), 0);
            }
            const auto entire = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
            EXPECT_FLOAT_EQ(entire.front().mPosition.x(), 123.f);
            EXPECT_FLOAT_EQ(entire.back().mPosition.x(), 123.f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, expands_particle_quads_exactly)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        auto& vertices = device.mMutableVertices[0];
        auto& indices = device.mMutableIndices[0];
        device.mParticles.mHost = true;
        vertices.mHost = true;
        indices.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticles]);
        using ViewParams = GpuSceneVkFixture::ParticleViewParams;
        struct ExpandParams
        {
            VkDeviceAddress mQuads;
            VkDeviceAddress mVertices;
            VkDeviceAddress mIndices;
            std::uint32_t mVertexBase;
            std::uint32_t mIndexBase;
            std::uint32_t mFirst;
            std::uint32_t mCount;
        };
        static_assert(sizeof(ExpandParams) == 40);
        struct System
        {
            std::uint32_t mCapacity;
            std::uint32_t mUsed;
            std::uint32_t mDetail;
            std::uint32_t mSort;
        };
        constexpr std::array<System, 3> systems{ { { 37, 37, 1, 0 }, { 64, 50, 2, 1 }, { 5, 3, 1, 0 } } };
        constexpr std::uint32_t cpuQuads = 3;
        constexpr std::uint32_t vertexBase = 5;
        constexpr std::uint32_t indexBase = 7;
        constexpr std::size_t vertexWords = sizeof(SceneUtil::PackedVertex) / sizeof(std::uint32_t);
        constexpr std::uint32_t poison = 0xa5a5a5a5u;

        // Zero angles keep the reference free of trigonometry.
        std::vector<std::byte> stateBytes;
        std::vector<SceneUtil::ParticleView> views;
        std::vector<ViewParams> viewParams;
        std::vector<SceneUtil::ParticleQuad> expected(cpuQuads);
        for (std::uint32_t i = 0; i < cpuQuads; ++i)
        {
            const float step = static_cast<float>(i);
            expected[i] = { osg::Vec3f(1.5f + step, -2.25f, 0.75f * step), osg::Vec3f(0.5f, 0.25f * step, -1.f),
                osg::Vec3f(-0.75f, 1.25f, 0.5f + step), osg::Vec3f(0.f, 0.f, 1.f),
                osg::Vec4f(0.25f * step, 1.25f, -0.5f, 0.625f), osg::Vec4f(0.125f, 0.375f * step, 0.25f, 0.5f) };
        }
        for (const System& system : systems)
        {
            std::vector<SceneUtil::ParticleState> states(system.mCapacity);
            for (std::uint32_t i = 0; i < system.mCapacity; ++i)
            {
                const float step = static_cast<float>(i);
                SceneUtil::ParticleState& state = states[i];
                state.mPositionAge.set(step * 0.5f - 3.25f, 1.75f - step * 0.125f, 2.f + step * 0.375f, 0.5f);
                state.mAngleAlive.set(0.f, 0.f, 0.f, i % 7 == 3 ? 0.f : 1.f);
                state.mCurrent.set(
                    0.75f + 0.0625f * static_cast<float>(i % 5), i % 2 == 0 ? 1.f : 0.5f, 0.f, i % 3 == 0 ? 12.f : 4.f);
                state.mColor.set(0.125f * static_cast<float>(i % 9), 1.5f - 0.25f * static_cast<float>(i % 7),
                    -0.25f + 0.1875f * static_cast<float>(i % 4), 0.875f);
                state.mTexCoords.set(0.25f * static_cast<float>(i % 4), 0.5f * static_cast<float>(i % 2), 0.25f, 0.5f);
            }
            auto slots = particleSlots(system.mCapacity, system.mUsed, {});
            const std::size_t orderBase = 4 + ((system.mCapacity + 1u) & ~1u);
            for (std::uint32_t rank = 0; rank < system.mUsed; ++rank)
                slots[orderBase + 2 * std::size_t{ rank } + 1] = system.mSort == 0 ? rank : system.mUsed - 1 - rank;

            SceneUtil::ParticleView view;
            view.mXAxis.set(0.75f, -0.5f, 0.25f, 1.5f);
            view.mYAxis.set(-0.25f, 0.625f, 1.125f, 0.5f);
            view.mNormal.set(0.125f, -1.f, 0.5f, 0.f);
            view.mOptions.set(2.f, system.mSort == 0 ? 0.f : 10.f, 0.f, 0.f);
            view.mDetail = system.mDetail;
            view.mAlignment = 1;
            view.mSort = system.mSort;

            const auto quadBase = static_cast<std::uint32_t>(expected.size());
            const std::uint32_t count = (system.mCapacity + system.mDetail - 1) / system.mDetail;
            for (std::uint32_t rank = 0; rank < count; ++rank)
            {
                SceneUtil::ParticleQuad quad{};
                const std::uint32_t logical = rank * system.mDetail;
                if (logical < system.mUsed)
                {
                    const SceneUtil::ParticleState& state = states[slots[orderBase + std::size_t{ logical } * 2 + 1]];
                    const bool visible = view.mSort == 0 || view.mOptions.y() <= 0.f
                        || (state.mCurrent.w() >= 0.f && state.mCurrent.w() <= view.mOptions.y());
                    if (state.mAngleAlive.w() > 0.f && visible)
                    {
                        const float scale = state.mCurrent.x() * view.mOptions.x();
                        const auto axis = [&](const osg::Vec4f& source) {
                            return osg::Vec3f(source.x() * source.w(), source.y() * source.w(), source.z() * source.w())
                                * scale;
                        };
                        quad.mPosition.set(state.mPositionAge.x(), state.mPositionAge.y(), state.mPositionAge.z());
                        quad.mXAxis = axis(view.mXAxis);
                        quad.mYAxis = axis(view.mYAxis);
                        quad.mNormal.set(view.mNormal.x(), view.mNormal.y(), view.mNormal.z());
                        quad.mColor = state.mColor;
                        quad.mColor.a() *= state.mCurrent.y();
                        quad.mTexCoords = state.mTexCoords;
                    }
                }
                expected.push_back(quad);
            }

            const std::size_t offset = (stateBytes.size() + 15) & ~std::size_t{ 15 };
            const std::size_t slotOffset = offset + states.size() * sizeof(states.front());
            stateBytes.resize(slotOffset + slots.size() * sizeof(slots.front()));
            std::memcpy(stateBytes.data() + offset, states.data(), states.size() * sizeof(states.front()));
            std::memcpy(stateBytes.data() + slotOffset, slots.data(), slots.size() * sizeof(slots.front()));
            views.push_back(view);
            viewParams.push_back({ offset, views.size() - 1, slotOffset, 0, system.mCapacity, quadBase });
        }
        const auto quadCount = static_cast<std::uint32_t>(expected.size());
        const std::uint32_t vertexCount = quadCount * 4;

        std::vector<std::uint32_t> quadWords((std::size_t{ quadCount } + 1) * 20, poison);
        std::memcpy(quadWords.data(), expected.data(), cpuQuads * sizeof(SceneUtil::ParticleQuad));
        std::vector<std::uint32_t> expectedQuads = quadWords;
        std::memcpy(expectedQuads.data(), expected.data(), expected.size() * sizeof(SceneUtil::ParticleQuad));
        std::vector<std::uint32_t> expectedVertices((vertexBase + vertexCount + 2) * vertexWords, poison);
        std::vector<std::uint32_t> expectedIndices(indexBase + quadCount * 6 + 3, poison);
        const std::vector<std::uint32_t> vertexPoison = expectedVertices;
        const std::vector<std::uint32_t> indexPoison = expectedIndices;
        for (std::uint32_t vertex = 0; vertex < vertexCount; ++vertex)
        {
            const SceneUtil::ParticleQuad& quad = expected[vertex / 4];
            const std::uint32_t corner = vertex % 4;
            osg::Vec3f position = quad.mPosition;
            position = position + (corner == 1 || corner == 2 ? quad.mXAxis : -quad.mXAxis);
            position = position + (corner >= 2 ? quad.mYAxis : -quad.mYAxis);
            std::uint32_t packed = 0;
            for (unsigned int channel = 0; channel < 4; ++channel)
                packed |= static_cast<std::uint32_t>(std::clamp(quad.mColor[channel], 0.f, 1.f) * 255.f + 0.5f)
                    << (channel * 8);
            float u = quad.mTexCoords.x();
            float v = quad.mTexCoords.y();
            if (corner == 1 || corner == 2)
                u += quad.mTexCoords.z();
            if (corner >= 2)
                v += quad.mTexCoords.w();
            std::uint32_t* words = expectedVertices.data() + (vertexBase + vertex) * vertexWords;
            std::fill(words, words + vertexWords, 0u);
            std::memcpy(words, position.ptr(), 12);
            std::memcpy(words + 3, quad.mNormal.ptr(), 12);
            words[6] = packed;
            std::memcpy(words + 7, &u, 4);
            std::memcpy(words + 8, &v, 4);
            if (corner == 0)
            {
                const std::uint32_t first = vertexBase + vertex;
                std::uint32_t* index = expectedIndices.data() + indexBase + std::size_t{ vertex / 4 } * 6;
                for (const std::uint32_t next : { 0u, 1u, 2u, 0u, 2u, 3u })
                    *index++ = first + next;
            }
        }

        value.mRing->begin(0);
        ASSERT_NE(device.stream(device.mHit, stateBytes.data(), stateBytes.size()), 0);
        ASSERT_NE(device.stream(device.mView, views.data(), views.size() * sizeof(views.front())), 0);
        ASSERT_NE(device.stream(device.mParticles, quadWords.data(), quadWords.size() * sizeof(std::uint32_t)), 0);
        ASSERT_NE(device.stream(vertices, vertexPoison.data(), vertexPoison.size() * sizeof(std::uint32_t)), 0);
        ASSERT_NE(device.stream(indices, indexPoison.data(), indexPoison.size() * sizeof(std::uint32_t)), 0);
        ASSERT_NE(device.mParticles.mMapped, nullptr);
        ASSERT_NE(vertices.mMapped, nullptr);
        ASSERT_NE(indices.mMapped, nullptr);
        device.barrier();
        for (ViewParams params : viewParams)
        {
            params.mStates += device.mHit.mAddress;
            params.mSlots += device.mHit.mAddress;
            params.mView = device.mView.mAddress + params.mView * sizeof(SceneUtil::ParticleView);
            params.mQuads = device.mParticles.mAddress;
            const std::uint32_t groups = (params.mCapacity + 63) / 64;
            ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, groups));
        }
        device.barrier();
        constexpr std::uint32_t split = 192;
        for (const std::uint32_t first : { 0u, split })
        {
            const ExpandParams params{ device.mParticles.mAddress, vertices.mAddress, indices.mAddress, vertexBase,
                indexBase, first, vertexCount };
            const std::uint32_t groups = ((first == 0 ? split : vertexCount - split) + 63) / 64;
            ASSERT_TRUE(device.dispatch(GpuSceneVkFixture::Device::StageParticles, &params, sizeof(params), groups, 1));
        }
        device.barrier();
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const auto quadsOut = mapArena<std::uint32_t>(value, device.mParticles, 0, expectedQuads.size());
        const auto verticesOut = mapArena<std::uint32_t>(value, vertices, 0, expectedVertices.size());
        const auto indicesOut = mapArena<std::uint32_t>(value, indices, 0, expectedIndices.size());
        // Each check reports the first differing word.
        const auto firstDifference
            = [](std::span<const std::uint32_t> actual, const std::vector<std::uint32_t>& wanted) {
                  return static_cast<std::size_t>(
                      std::mismatch(actual.begin(), actual.end(), wanted.begin()).first - actual.begin());
              };
        EXPECT_EQ(firstDifference(quadsOut, expectedQuads), expectedQuads.size());
        EXPECT_EQ(firstDifference(verticesOut, expectedVertices), expectedVertices.size());
        EXPECT_EQ(firstDifference(indicesOut, expectedIndices), expectedIndices.size());
    }

    class ParticleMove final : public osgParticle::Operator
    {
    public:
        ParticleMove() = default;
        ParticleMove(const ParticleMove& copy, const osg::CopyOp& copyop = osg::CopyOp::SHALLOW_COPY)
            : osgParticle::Operator(copy, copyop)
        {
        }

        META_Object(MWRenderGpuSceneVk, ParticleMove)

        void operate(osgParticle::Particle* particle, double) override
        {
            particle->setPosition(osg::Vec3f(40.f, 0.f, 0.f));
        }
    };

    TEST_F(MWRenderGpuSceneVk, rejects_masked_particle_programs)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*material, 0.25f, 4.f);
        particles->setQuota(2);
        auto* initial = particles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::ref_ptr<NifOsg::Emitter> emitter = makeIdleEmitter(*particles);
        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        program->setParticleSystem(particles);
        program->addOperator(new ParticleMove);
        ASSERT_FALSE(NifOsg::supportsSimulation(*program));
        osg::ref_ptr<osg::Group> hidden = new osg::Group;
        hidden->setNodeMask(0);
        hidden->addChild(program);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(hidden);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        const RenderedScene masked = render(2, 0.5);
        ASSERT_EQ(masked.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(masked, -30.f, 0.f, 0.25f);
        expectWorldAlpha(masked, 45.f, 0.f, 0.73f);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        EXPECT_EQ(particles->numParticles(), 1);
        hidden->setNodeMask(~0u);
        const RenderedScene waking = render(3, 0.75);
        ASSERT_EQ(waking.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(waking, -25.f, 0.f, 0.25f);
        const RenderedScene active = render(4, 1.0);
        ASSERT_EQ(active.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(active, 45.f, 0.f, 0.25f);
        expectWorldAlpha(active, -20.f, 0.f, 0.73f);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 1);
        EXPECT_NEAR(particles->getParticle(0)->getAge(), 1.0, 0.0001);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), 45.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, rechecks_particle_program_changes)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*material, 0.25f, 4.f);
        particles->setQuota(2);
        auto* initial = particles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::ref_ptr<NifOsg::Emitter> emitter = makeIdleEmitter(*particles);
        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        program->setParticleSystem(particles);
        ASSERT_TRUE(NifOsg::supportsSimulation(*program));
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(program);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        const RenderedScene admitted = render(2, 0.5);
        ASSERT_EQ(admitted.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(admitted, -30.f, 0.f, 0.25f);
        ASSERT_NE(particles->getSimulation(), nullptr);
        EXPECT_EQ(particles->numParticles(), 0);
        program->addOperator(new ParticleMove);
        ASSERT_FALSE(NifOsg::supportsSimulation(*program));
        scene.mScene->capture(*captured, GpuProducer::Animation);
        const RenderedScene changed = render(3, 0.75);
        ASSERT_EQ(changed.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(changed, 45.f, 0.f, 0.25f);
        expectWorldAlpha(changed, -25.f, 0.f, 0.73f);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 1);
        EXPECT_NEAR(particles->getParticle(0)->getAge(), 0.75, 0.0001);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), 45.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(0)->getVelocity().x(), 20.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, rejects_unknown_particle_operators)
    {
        struct CustomGrow : NifOsg::GrowFadeAffector
        {
        };
        struct CustomProgram : osgParticle::ModularProgram
        {
        };
        struct CustomShooter : NifOsg::ParticleShooter
        {
        };
        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        program->addOperator(new NifOsg::GrowFadeAffector);
        EXPECT_TRUE(NifOsg::supportsSimulation(*program));
        program->addOperator(new CustomGrow);
        EXPECT_FALSE(NifOsg::supportsSimulation(*program));
        osg::ref_ptr<CustomProgram> custom = new CustomProgram;
        EXPECT_FALSE(NifOsg::supportsSimulation(*custom));
        osg::ref_ptr<NifOsg::Emitter> emitter = new NifOsg::Emitter;
        emitter->setCounter(new osgParticle::ConstantRateCounter);
        emitter->setPlacer(new osgParticle::BoxPlacer);
        emitter->setShooter(new NifOsg::ParticleShooter);
        EXPECT_TRUE(NifOsg::supportsSimulation(*emitter));
        emitter->setShooter(new CustomShooter);
        EXPECT_FALSE(NifOsg::supportsSimulation(*emitter));
        emitter->setSpread(static_cast<float>(osg::PI), 0.35f);
        EXPECT_FALSE(NifOsg::supportsSimulation(*emitter));
        emitter->setShooter(new NifOsg::ParticleShooter);
        emitter->setFlags(Nif::NiParticleSystemController::BSPArrayController_AtVertex);
        emitter->setPlacer(nullptr);
        EXPECT_TRUE(NifOsg::supportsSimulation(*emitter));
        emitter->setShooter(new CustomShooter);
        EXPECT_FALSE(NifOsg::supportsSimulation(*emitter));
        emitter->setSpread(static_cast<float>(osg::PI), 0.35f);
        EXPECT_FALSE(NifOsg::supportsSimulation(*emitter));
    }

    TEST_F(MWRenderGpuSceneVk, preserves_bomb_clone_force)
    {
        Nif::NiParticleBomb bomb;
        bomb.mRange = 20.f;
        bomb.mStrength = 4.f;
        bomb.mDecayType = Nif::DecayType::Linear;
        bomb.mSymmetryType = Nif::SymmetryType::Planar;
        bomb.mPosition.set(2.f, 3.f, -1.f);
        bomb.mDirection.set(1.f, 2.f, 3.f);
        osg::ref_ptr<NifOsg::ParticleBomb> original = new NifOsg::ParticleBomb(&bomb);
        osg::ref_ptr<NifOsg::ParticleBomb> copy = new NifOsg::ParticleBomb(*original, osg::CopyOp::SHALLOW_COPY);
        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        osgParticle::Particle expected;
        expected.setPosition(osg::Vec3f(1.f, 2.f, 4.f));
        osgParticle::Particle actual = expected;
        original->beginOperate(program);
        original->operate(&expected, 0.25);
        copy->beginOperate(program);
        copy->operate(&actual, 0.25);
        EXPECT_GT(expected.getVelocity().length(), 0.f);
        EXPECT_NEAR((expected.getVelocity() - actual.getVelocity()).length(), 0.f, 0.00001f);
    }

    TEST_F(MWRenderGpuSceneVk, replays_discarded_particle_work)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 4.f);
        particles->setQuota(2);
        osgParticle::Particle* initial = particles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::ref_ptr<NifOsg::Emitter> emitter = makeIdleEmitter(*particles);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        std::vector<std::shared_ptr<GpuScene::ParticleReadback>> requests;
        const auto replay = [&](unsigned int frame, double time, float expectedPosition) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            ASSERT_NE(particles->getSimulation(), nullptr);
            EXPECT_EQ(particles->numParticles(), 0);
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
            ASSERT_FALSE(sealed.empty());
            ASSERT_EQ(sealed.front()->mSimulation.size(), 1u);
            ASSERT_FALSE(sealed.front()->mSimulation.front().mBatch.mSteps.empty());
            const std::uint64_t submitted = value.mRing->submitted();
            value.mRing->begin(0);
            scene.mScene->recordFrame(frame, 0);
            scene.mScene->discardParticles();
            scene.mScene->discardFrame(frame);
            EXPECT_EQ(value.mRing->submitted(), submitted);

            GpuScene::ParticleReadback request;
            request.mCommands = sealed.front()->mSimulation;
            value.mRing->begin(0);
            scene.mScene->recordParticles(request);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            const auto* states = static_cast<const SceneUtil::ParticleState*>(request.mReadback.mMapped);
            ASSERT_NE(states, nullptr);
            EXPECT_FLOAT_EQ(states[0].mAngleAlive.w(), 1.f);
            EXPECT_NEAR(states[0].mPositionAge.x(), expectedPosition, 0.0001f);
            EXPECT_NEAR(states[0].mPositionAge.w(), time, 0.0001);
            EXPECT_FLOAT_EQ(states[1].mAngleAlive.w(), 0.f);
            scene.mScene->finishParticles(request);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            EXPECT_NEAR(request.mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), expectedPosition, 0.0001f);
            auto snapshot = std::make_shared<GpuScene::ParticleReadback>();
            snapshot->mSnapshots = std::move(request.mSnapshots);
            requests.push_back(std::move(snapshot));
        };
        replay(2, 0.5, -30.f);
        replay(3, 1.0, -20.f);
        ASSERT_EQ(requests.size(), 2u);
        EXPECT_NEAR(requests[0]->mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), -30.f, 0.0001f);
        EXPECT_NEAR(requests[1]->mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), -20.f, 0.0001f);
        const auto detachedReader = particles->getSimulation()->mReadback;
        osg::ref_ptr<NifOsg::ParticleSystem> cloned = new NifOsg::ParticleSystem(*particles, osg::CopyOp::SHALLOW_COPY);
        ASSERT_EQ(cloned->numParticles(), 1);
        EXPECT_EQ(cloned->getSimulation(), nullptr);
        EXPECT_NEAR(cloned->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
        EXPECT_NEAR(cloned->getParticle(0)->getAge(), 1.0, 0.0001);
        EXPECT_NEAR(cloned->getParticle(0)->getVelocity().x(), 20.f, 0.0001f);
        EXPECT_EQ(particles->numParticles(), 0);
        ASSERT_NE(particles->getSimulation(), nullptr);
        cloned->getParticle(0)->setPosition(osg::Vec3f(100.f, 0.f, 0.f));
        scene.mScene->setEnabled(false);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 1);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(0)->getAge(), 1.0, 0.0001);
        osg::NodeVisitor visitor;
        particles->update(0.25, visitor);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), -15.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(0)->getAge(), 1.25, 0.0001);
        EXPECT_FLOAT_EQ(cloned->getParticle(0)->getPosition().x(), 100.f);
        EXPECT_THROW(detachedReader(), std::runtime_error);
        scene.mScene->setEnabled(false);
        EXPECT_THROW(detachedReader(), std::runtime_error);
        scene.mScene->setEnabled(true);
        cullFrame(*root, *view, 4, 1.25);
        scene.mScene->sealFrame(4);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto disconnectedReader = particles->getSimulation()->mReadback;
        const auto restored = disconnectedReader();
        ASSERT_FALSE(restored.mStates.empty());
        EXPECT_NEAR(restored.mStates[0].mPositionAge.x(), -10.f, 0.0001f);
        scene.mScene->disconnect();
        scene.mScene->disconnect();
        EXPECT_THROW(disconnectedReader(), std::runtime_error);
        scene.mScene->detachDevice();
        scene.mScene->detachDevice();
        EXPECT_THROW(disconnectedReader(), std::runtime_error);
        EXPECT_EQ(particles->getSimulation(), nullptr);
    }

    TEST_F(MWRenderGpuSceneVk, queues_particle_readbacks)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mValidation.mSync = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-driver-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = makeParticles(*program, 0.25f, 4.f);
        particles->setQuota(2);
        auto* particle = particles->createParticle(nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::ref_ptr<NifOsg::Emitter> emitter = makeIdleEmitter(*particles);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->addChild(emitter);
        captured->addChild(updater);
        captured->addChild(particleNode(*particles));
        scene.mScene->capture(*captured, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
        ASSERT_FALSE(sealed.empty());
        std::array<std::shared_ptr<GpuScene::ParticleReadback>, 2> requests;
        std::array<std::future<void>, 2> futures;
        auto* driver = renderer->sceneDevice().mDriver;
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            requests[i] = std::make_shared<GpuScene::ParticleReadback>();
            requests[i]->mCommands = sealed.front()->mSimulation;
            futures[i] = std::async(std::launch::async, [&, i] { driver->readParticles(*scene.mScene, requests[i]); });
        }
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            futures[i].get();
            ASSERT_EQ(requests[i]->mSnapshots.size(), 1u);
            ASSERT_EQ(requests[i]->mSnapshots[0].mParticles.mStates.size(), 1u);
            EXPECT_TRUE(requests[i]->mSnapshots[0].mParticles.mFree.empty());
            EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
            EXPECT_NEAR(requests[i]->mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), -30.f, 0.0001f);
            EXPECT_NEAR(requests[i]->mSnapshots[0].mParticles.mStates[0].mPositionAge.w(), 0.5f, 0.0001f);
        }
        const auto reader = particles->getSimulation()->mReadback;
        osg::ref_ptr<NifOsg::ParticleSystem> clone = new NifOsg::ParticleSystem(*particles, osg::CopyOp::SHALLOW_COPY);
        ASSERT_EQ(clone->numParticles(), 1);
        EXPECT_NEAR(clone->getParticle(0)->getPosition().x(), -30.f, 0.0001f);
        renderer->stop();
        EXPECT_EQ(particles->getSimulation(), nullptr);
        EXPECT_THROW(driver->readParticles(*scene.mScene, requests[0]), std::runtime_error);
        EXPECT_NEAR(requests[0]->mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), -30.f, 0.0001f);
        EXPECT_THROW(reader(), std::runtime_error);
        ASSERT_EQ(particles->numParticles(), 1);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), -30.f, 0.0001f);
    }

    struct ParticleEffect
    {
        osg::ref_ptr<NifOsg::ParticleSystem> mParticles;
        osg::ref_ptr<NifOsg::Emitter> mEmitter;
        osg::ref_ptr<osgParticle::ModularProgram> mProgram;
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> mUpdater;
        osg::ref_ptr<osg::Geode> mDrawable;
        osg::ref_ptr<osg::Group> mRoot;
    };

    ParticleEffect makeParticleEffect(osg::Program& material)
    {
        ParticleEffect result;
        result.mParticles = makeParticles(material, 0.25f, 4.f);
        result.mParticles->setQuota(2);
        result.mEmitter = makeEmitter(*result.mParticles);
        result.mProgram = new osgParticle::ModularProgram;
        result.mProgram->setParticleSystem(result.mParticles);
        result.mUpdater = new osgParticle::ParticleSystemUpdater;
        result.mUpdater->addParticleSystem(result.mParticles);
        result.mDrawable = particleNode(*result.mParticles);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(result.mEmitter);
        result.mRoot->addChild(result.mProgram);
        result.mRoot->addChild(result.mUpdater);
        result.mRoot->addChild(result.mDrawable);
        return result;
    }

    class EffectAnimation : public Animation
    {
    public:
        explicit EffectAnimation(osg::Group& insert)
            : Animation(MWWorld::Ptr{}, &insert, nullptr)
        {
            mHasMagicEffects = true;
        }

        void attach(osg::Node& node)
        {
            mInsert->addChild(&node);
            mHasMagicEffects = true;
        }
    };

    TransparencySurface makeEffectMesh(osg::Program& program, float left, float alpha, bool blended = true)
    {
        auto mesh = makeSurface(program, nullptr, left, 0.8f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(mesh);
        auto* state = mesh.mGeometry->getOrCreateStateSet();
        state->getUniform("alpha")->set(alpha);
        state->getUniform("actorFade")->set(0.75f);
        if (blended)
        {
            state->setMode(GL_BLEND, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            state->setAttributeAndModes(
                new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
            state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false));
        }
        return mesh;
    }

    std::array<int, 4> effectPixel(const RenderedScene& image, float x)
    {
        const auto column = static_cast<std::size_t>((x + 100.f) / 200.f * sTransparencyWidth);
        const auto offset = (static_cast<std::size_t>(sTransparencyHeight / 2) * sTransparencyWidth + column) * 4;
        return { std::to_integer<int>(image.mPixels[offset]), std::to_integer<int>(image.mPixels[offset + 1]),
            std::to_integer<int>(image.mPixels[offset + 2]), std::to_integer<int>(image.mPixels[offset + 3]) };
    }

    TEST_F(MWRenderGpuSceneVk, fades_looping_effect_mesh)
    {
        Device& value = shared();
        for (bool cpu : { false, true })
        {
            SCOPED_TRACE(cpu ? "CPU fallback" : "GPU simulation");
            Scene scene(value);
            auto material = makeReceiverProgram(scene, false);
            auto particleMaterial = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            ASSERT_NE(particleMaterial, nullptr);
            auto effect = makeParticleEffect(*particleMaterial);
            if (cpu)
                effect.mParticles->setQuota(20000000);
            osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
            counter->setNumberOfParticlesPerSecondToCreate(3.5);
            effect.mEmitter->setCounter(counter);
            auto mesh = makeEffectMesh(*material, 0.f, 0.5f);
            effect.mRoot->addChild(mesh.mRoot);
            osg::ref_ptr<osg::Group> insert = new osg::Group;
            auto animation = std::make_unique<EffectAnimation>(*insert);
            const auto attach = [&](osg::Node& node) {
                osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
                EffectParams params;
                params.mAnimTime = std::make_shared<EffectAnimationTime>();
                params.mMaxControllerLength = 10.f;
                params.mLoop = true;
                params.mEffectId = "shield";
                transform->addUpdateCallback(new UpdateVfxCallback(params));
                transform->addChild(&node);
                animation->attach(*transform);
                scene.mScene->capture(*transform, GpuProducer::Effect);
            };
            attach(*effect.mRoot);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(insert);
            for (const auto& [left, alpha] : { std::pair{ 30.f, 0.375f }, { 55.f, 0.25f }, { 80.f, 0.125f } })
            {
                auto reference = makeEffectMesh(*material, left, alpha);
                root->addChild(reference.mRoot);
                scene.mScene->capture(*reference.mRoot, GpuProducer::Effect);
            }
            auto view = makeCullView(*root);
            const auto render = [&](unsigned int frame, double time) {
                animation->updateEffects();
                cullFrame(*root, *view, frame, time);
                scene.mScene->sealFrame(frame);
                return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            };
            render(1, 0.1);
            const auto initial = render(2, 0.6);
            const auto full = effectPixel(initial, 12.f);
            ASSERT_GT(full[0], 60);
            expectWorldAlpha(initial, -30.f, 0.f, 0.25f);
            EXPECT_EQ(animation->getLoopingEffects(), (std::vector<std::string_view>{ "shield" }));
            animation->removeEffect("shield");
            EXPECT_TRUE(animation->getLoopingEffects().empty());
            for (unsigned int sample = 0; sample < 3; ++sample)
            {
                SCOPED_TRACE(sample);
                const auto image = render(3 + sample, 0.65 + sample * 0.05);
                const auto actual = effectPixel(image, 12.f);
                const auto reference = effectPixel(image, 42.f + sample * 25.f);
                for (std::size_t channel = 0; channel < actual.size(); ++channel)
                    EXPECT_NEAR(actual[channel], reference[channel], 1);
                expectWorldAlpha(image, -29.f + sample, 0.f, 0.25f);
                expectWorldAlpha(image, -40.f, 0.f, 0.73f);
                if (sample == 0)
                {
                    animation->removeEffect("shield");
                    auto recast = makeEffectMesh(*material, -90.f, 0.5f);
                    attach(*recast.mRoot);
                    EXPECT_EQ(animation->getLoopingEffects(), (std::vector<std::string_view>{ "shield" }));
                }
                else
                {
                    EXPECT_EQ(effectPixel(image, -78.f), full);
                }
            }
            const auto expired = render(6, 0.801);
            EXPECT_EQ(effectPixel(expired, 12.f)[0], 0);
            EXPECT_EQ(effectPixel(expired, -78.f), full);
            EXPECT_EQ(animation->getLoopingEffects(), (std::vector<std::string_view>{ "shield" }));
            animation->removeEffects();
            EXPECT_TRUE(animation->getLoopingEffects().empty());
            const auto hard = render(7, 1.1);
            EXPECT_EQ(effectPixel(hard, -78.f)[0], 0);
            expectWorldAlpha(hard, -20.f, 0.f, 0.25f);
            expectWorldAlpha(hard, -40.f, 0.f, 0.73f);
            expectWorldAlpha(render(8, 1.6), -10.f, 0.f, 0.25f);
            expectWorldAlpha(render(9, 1.85), -10.f, 0.f, 0.73f);
            EXPECT_EQ(insert->getNumChildren(), 0u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_retiring_effect_alpha)
    {
        Device& value = shared();
        Scene scene(value);
        auto material = makeReceiverProgram(scene, false);
        ASSERT_NE(material, nullptr);
        auto mesh = makeEffectMesh(*material, 0.f, 0.5f);
        mesh.mUpdater = new TestTransparencyUpdater(0.5f, 0.75f);
        mesh.mGeometry->addUpdateCallback(mesh.mUpdater);
        osg::ref_ptr<osg::Group> insert = new osg::Group;
        osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
        EffectParams params;
        params.mAnimTime = std::make_shared<EffectAnimationTime>();
        params.mMaxControllerLength = 10.f;
        params.mLoop = true;
        params.mEffectId = "shield";
        transform->addUpdateCallback(new UpdateVfxCallback(params));
        transform->addChild(mesh.mRoot);
        insert->addChild(transform);
        auto animation = std::make_unique<EffectAnimation>(*insert);
        scene.mScene->capture(*transform, GpuProducer::Effect);
        const std::array<float, 3> alphas{ 0.8f, 0.4f, 0.6f };
        const std::array<float, 3> fades{ 0.5f, 1.f, 0.25f };
        const std::array<float, 3> referenceAlphas{ 0.6f, 0.2f, 0.15f };
        for (std::size_t i = 0; i < alphas.size(); ++i)
        {
            auto reference = makeEffectMesh(*material, 30.f + i * 25.f, referenceAlphas[i]);
            reference.mGeometry->getStateSet()->getUniform("actorFade")->set(fades[i]);
            scene.mScene->getNode()->addChild(reference.mRoot);
            scene.mScene->capture(*reference.mRoot, GpuProducer::Effect);
        }
        EffectFrames frames(value, scene, *insert);
        ASSERT_GT(effectPixel(frames(2, 0.6), 12.f)[0], 60);
        animation->removeEffect("shield");
        for (unsigned int i = 0; i < alphas.size(); ++i)
        {
            SCOPED_TRACE(i);
            mesh.mUpdater->setValues(alphas[i], fades[i]);
            const auto image = frames(3 + i, 0.65 + i * 0.05);
            const auto actual = effectPixel(image, 12.f);
            const auto reference = effectPixel(image, 42.f + i * 25.f);
            for (std::size_t channel = 0; channel < actual.size(); ++channel)
                EXPECT_NEAR(actual[channel], reference[channel], 1);
        }
        EXPECT_EQ(effectPixel(frames(6, 0.801), 12.f)[0], 0);
    }

    TEST_F(MWRenderGpuSceneVk, removes_other_effect_meshes)
    {
        Device& value = shared();
        for (unsigned int kind = 0; kind < 6; ++kind)
        {
            SCOPED_TRACE(kind);
            Scene scene(value);
            auto material = makeReceiverProgram(scene, false);
            ASSERT_NE(material, nullptr);
            auto mesh = makeEffectMesh(*material, 0.f, 0.5f, kind != 0);
            if (kind >= 4)
                mesh.mGeometry->getStateSet()->setAttributeAndModes(
                    new osg::BlendFunc(GL_SRC_ALPHA, kind == 4 ? GL_ZERO : GL_SRC_ALPHA), osg::StateAttribute::ON);
            osg::ref_ptr<osg::Group> insert = new osg::Group;
            osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
            EffectParams params;
            params.mAnimTime = std::make_shared<EffectAnimationTime>();
            params.mMaxControllerLength = 10.f;
            params.mLoop = kind != 1;
            params.mEffectId = "shield";
            transform->addUpdateCallback(new UpdateVfxCallback(params));
            transform->addChild(mesh.mRoot);
            insert->addChild(transform);
            auto animation = std::make_unique<EffectAnimation>(*insert);
            scene.mScene->capture(*transform, GpuProducer::Effect);
            EffectFrames frames(value, scene, *insert);
            ASSERT_GT(effectPixel(frames(2, 0.1), 12.f)[0], 60);
            if (kind != 2)
                animation->removeEffect("shield");
            if (kind == 3)
            {
                EXPECT_GT(effectPixel(frames(3, 0.15), 12.f)[0], 0);
            }
            if (kind == 2 || kind == 3)
                animation->removeEffects();
            EXPECT_TRUE(animation->getLoopingEffects().empty());
            EXPECT_EQ(effectPixel(frames(4, 0.16), 12.f)[0], 0);
            EXPECT_EQ(insert->getNumChildren(), 0u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, survives_effect_completion)
    {
        Device& value = shared();

        for (bool cpu : { false, true })
            for (bool remove : { false, true })
            {
                SCOPED_TRACE(cpu ? "CPU fallback" : "GPU simulation");
                SCOPED_TRACE(remove ? "explicit removal" : "controller completion");
                Scene scene(value);
                auto material = makeParticleProgram(scene);
                ASSERT_NE(material, nullptr);
                auto effect = makeParticleEffect(*material);
                if (cpu)
                    effect.mParticles->setQuota(20000000);
                osg::ref_ptr<osg::Group> insert = new osg::Group;
                osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
                EffectParams params;
                params.mAnimTime = std::make_shared<EffectAnimationTime>();
                params.mMaxControllerLength = 0.6f;
                params.mLoop = remove;
                osg::ref_ptr<UpdateVfxCallback> callback = new UpdateVfxCallback(params);
                transform->addUpdateCallback(callback);
                transform->addChild(effect.mRoot);
                insert->addChild(transform);
                osg::Group* root = scene.mScene->getNode();
                root->addChild(insert);
                auto animation = std::make_unique<EffectAnimation>(*insert);
                scene.mScene->capture(*transform, GpuProducer::Effect);
                auto view = makeCullView(*root);
                const auto render = [&](unsigned int frame, double time) {
                    animation->updateEffects();
                    cullFrame(*root, *view, frame, time);
                    scene.mScene->sealFrame(frame);
                    return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                };
                render(1, 0.1);
                expectWorldAlpha(render(2, 0.6), -30.f, 0.f, 0.25f);
                if (remove)
                    animation->removeEffects();
                const auto ended = render(3, 0.85);
                expectWorldAlpha(ended, -25.f, 0.f, 0.25f);
                expectWorldAlpha(ended, -40.f, 0.f, 0.73f);
                EXPECT_EQ(callback->mFinished, !remove);
                expectWorldAlpha(render(4, 1.1), -20.f, 0.f, 0.25f);
                EXPECT_EQ(insert->getNumChildren(), 0u);
                expectWorldAlpha(render(5, 1.6), -10.f, 0.f, 0.25f);
                expectWorldAlpha(render(6, 1.85), -10.f, 0.f, 0.73f);
            }
    }

    void checkParticleRoot(Device& value, unsigned int topology)
    {
        osg::ref_ptr<SceneUtil::LightManager> root = new SceneUtil::LightManager;
        root->setLightingMask(0);
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::Group* sentinel;
        if (topology == 0)
        {
            scene.mScene->setLightManager(root);
            sentinel = scene.mScene->getNode();
        }
        else
            sentinel = scene.mScene->addRoot(root);
        root->addChild(sentinel);
        osg::Group* const effectParent = topology == 2 ? sentinel : root.get();
        const auto rootId = scene.mScene->rootOf(*sentinel);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        initial->setLifeTime(1.0);
        effectParent->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation, ~0u, rootId);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            if (frame <= 3)
            {
                EXPECT_EQ(GpuSceneVkFixture::viewDynamics(*scene.mScene, frame, view->getCamera()).size(), 1u);
            }
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        expectWorldAlpha(render(2, 0.5), -30.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        {
            const auto frames = GpuSceneVkFixture::sealed(*scene.mScene, 2);
            ASSERT_EQ(frames.size(), 1u);
            EXPECT_EQ(frames.front()->mParticleViews.size(), 1u);
            EXPECT_EQ(frames.front()->mSimulation.size(), 1u);
        }
        expectWorldAlpha(render(3, 0.75), -25.f, 0.f, 0.25f);
        osg::observer_ptr<NifOsg::Emitter> removed = effect.mEmitter;
        effectParent->removeChild(effect.mRoot);
        effect = {};
        EXPECT_FALSE(removed.valid());
        const auto moving = render(4, 1.0);
        expectWorldAlpha(moving, -20.f, 0.f, 0.25f);
        expectWorldAlpha(moving, -40.f, 0.f, 0.73f);
        expectWorldAlpha(render(5, 1.5), -10.f, 0.f, 0.25f);
        const auto expired = render(6, 1.75);
        expectWorldAlpha(expired, -10.f, 0.f, 0.73f);
        expectWorldAlpha(expired, -40.f, 0.f, 0.73f);
        if (topology != 0)
            scene.mScene->releaseRoot(*sentinel);
    }

    TEST_F(MWRenderGpuSceneVk, draws_parked_particles_like_the_traversal)
    {
        Device& value = shared();
        for (const double angle : { 0.0, 0.7, 2.4 })
        {
            SCOPED_TRACE(angle);
            SceneUtil::LightSettings settings;
            settings.mClusteredLighting = true;
            settings.mSupportsClustered = true;
            osg::ref_ptr<SceneUtil::LightManager> root = new SceneUtil::LightManager(settings, nullptr);
            root->setLightingMask(0);
            ASSERT_TRUE(root->getClusteredLighting());
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            scene.mScene->setLightManager(root);
            root->addChild(scene.mScene->getNode());
            osg::ref_ptr<osg::Group> cell = new osg::Group;
            osg::ref_ptr<osg::Group> park = new osg::Group;
            park->setNodeMask(Mask_GpuProxy);
            cell->addChild(park);
            root->addChild(cell);
            osg::ref_ptr<osg::MatrixTransform> insert = new osg::MatrixTransform(
                osg::Matrixd::rotate(angle, osg::Vec3d(0, 1, 0)) * osg::Matrixd::translate(5, 2, -50));
            auto effect = makeParticleEffect(*material);
            effect.mEmitter->setEnabled(false);
            osgParticle::Particle* initial = effect.mParticles->createParticle(nullptr);
            ASSERT_NE(initial, nullptr);
            initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
            initial->setLifeTime(100.0);
            insert->addChild(effect.mRoot);
            cell->addChild(insert);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            auto view = makeCullView(*root);
            // Views never draw the parking group.
            view->setCullMask(~(Mask_GpuProxy | Mask_UpdateVisitor));
            scene.mScene->setPrepassCamera(view->getCamera());
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            using Records
                = std::pair<std::vector<GpuSceneVkFixture::Dynamic>, std::vector<GpuSceneVkFixture::ParticleCapture>>;
            const auto cull = [&](unsigned int frame) {
                cullFrame(*root, *view, frame, frame * 0.25);
                Records result{ GpuSceneVkFixture::viewDynamics(*scene.mScene, frame, view->getCamera()),
                    GpuSceneVkFixture::viewParticles(*scene.mScene, frame, view->getCamera()) };
                scene.mScene->sealFrame(frame);
                renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                return result;
            };
            for (unsigned int frame = 2; frame < 6; ++frame)
                cull(frame);
            const Records traversed = cull(6);
            const osg::Vec2d planes(
                view->getCullVisitor()->getCalculatedNearPlane(), view->getCullVisitor()->getCalculatedFarPlane());
            ASSERT_LT(planes.x(), planes.y());
            ASSERT_LT(planes.y(), 100.0);
            EXPECT_EQ(effect.mParticles->getLastFrameNumber(), 6u);
            cell->removeChild(insert);
            park->addChild(insert);
            ASSERT_TRUE(scene.mScene->addParkedParticles(*insert));
            const Records parked = cull(7);
            EXPECT_NEAR(view->getCullVisitor()->getCalculatedNearPlane(), planes.x(), 1e-5);
            EXPECT_NEAR(view->getCullVisitor()->getCalculatedFarPlane(), planes.y(), 1e-5);
            // The registry runs the updater and records the same draw.
            EXPECT_EQ(effect.mParticles->getLastFrameNumber(), 7u);
            ASSERT_EQ(traversed.first.size(), 1u);
            ASSERT_EQ(parked.first.size(), 1u);
            ASSERT_EQ(traversed.second.size(), 1u);
            ASSERT_EQ(parked.second.size(), 1u);
            const GpuSceneVkFixture::Dynamic& before = traversed.first.front();
            const GpuSceneVkFixture::Dynamic& after = parked.first.front();
            EXPECT_EQ(after.mWorld, before.mWorld);
            EXPECT_EQ(after.mCenter, before.mCenter);
            EXPECT_EQ(after.mRadius, before.mRadius);
            EXPECT_EQ(after.mOrder, before.mOrder);
            EXPECT_EQ(after.mMesh, before.mMesh);
            EXPECT_EQ(after.mBucket, before.mBucket);
            EXPECT_EQ(after.mMaterial, before.mMaterial);
            EXPECT_EQ(after.mKind, before.mKind);
            EXPECT_EQ(after.mProducer, before.mProducer);
            EXPECT_EQ(after.mEffect, before.mEffect);
            EXPECT_EQ(after.mFade, before.mFade);
            EXPECT_EQ(parked.second.front().mModelView, traversed.second.front().mModelView);
            EXPECT_EQ(parked.second.front().mSystem, traversed.second.front().mSystem);
            EXPECT_EQ(parked.second.front().mStorage, traversed.second.front().mStorage);
            // Masked paths record nothing and stop the simulation.
            effect.mRoot->setNodeMask(0);
            EXPECT_TRUE(cull(8).second.empty());
            EXPECT_EQ(effect.mParticles->getLastFrameNumber(), 7u);
            effect.mRoot->setNodeMask(~0u);
            scene.mScene->removeParkedParticles(*insert);
            EXPECT_TRUE(cull(9).second.empty());
            EXPECT_EQ(effect.mParticles->getLastFrameNumber(), 7u);
        }
    }

    // The registry walks other visitor types node by node.
    class WalkingCullVisitor final : public osgUtil::CullVisitor
    {
    };

    TEST_F(MWRenderGpuSceneVk, parked_processors_match_visitor)
    {
        Device& value = shared();
        struct Run
        {
            explicit Run(Device& device)
                : mScene(device)
            {
            }
            Scene mScene;
            osg::ref_ptr<SceneUtil::LightManager> mRoot;
            osg::ref_ptr<osgUtil::SceneView> mView;
            ParticleEffect mEffect;
            std::vector<SceneUtil::ParticleBatch> mBatches;
            std::vector<GpuSceneVkFixture::Dynamic> mDynamics;
        };
        for (const bool lod : { false, true })
        {
            SCOPED_TRACE(lod ? "under an LOD" : "plain path");
            const auto setup = [&](Run& run, bool walk) {
                SceneUtil::LightSettings settings;
                settings.mClusteredLighting = true;
                settings.mSupportsClustered = true;
                run.mRoot = new SceneUtil::LightManager(settings, nullptr);
                run.mRoot->setLightingMask(0);
                osg::ref_ptr<osg::Program> material = makeParticleProgram(run.mScene);
                ASSERT_NE(material, nullptr);
                run.mScene.mScene->setLightManager(run.mRoot);
                run.mRoot->addChild(run.mScene.mScene->getNode());
                osg::ref_ptr<osg::Group> cell = new osg::Group;
                osg::ref_ptr<osg::Group> park = new osg::Group;
                park->setNodeMask(Mask_GpuProxy);
                cell->addChild(park);
                run.mRoot->addChild(cell);
                osg::ref_ptr<osg::MatrixTransform> insert = new osg::MatrixTransform(
                    osg::Matrixd::rotate(0.7, osg::Vec3d(0, 1, 0)) * osg::Matrixd::translate(5, 2, -50));
                run.mEffect = makeParticleEffect(*material);
                run.mEffect.mProgram->addOperator(new NifOsg::GrowFadeAffector(0.5f, 0.5f));
                osg::ref_ptr<osg::Group> top = run.mEffect.mRoot;
                if (lod)
                {
                    osg::ref_ptr<osg::LOD> range = new osg::LOD;
                    range->addChild(run.mEffect.mRoot, 0.f, 1e6f);
                    top = range;
                }
                insert->addChild(top);
                park->addChild(insert);
                run.mScene.mScene->capture(*run.mEffect.mRoot, GpuProducer::Animation);
                ASSERT_TRUE(run.mScene.mScene->addParkedParticles(*insert));
                run.mView = makeCullView(*run.mRoot);
                if (walk)
                    run.mView->setCullVisitor(new WalkingCullVisitor);
                run.mView->setCullMask(~(Mask_GpuProxy | Mask_UpdateVisitor));
                run.mScene.mScene->setPrepassCamera(run.mView->getCamera());
            };
            Run walked(value);
            Run direct(value);
            setup(walked, true);
            setup(direct, false);
            if (HasFatalFailure())
                return;
            const auto step = [&](Run& run, unsigned int frame) {
                Misc::Rng::init(frame);
                cullFrame(*run.mRoot, *run.mView, frame, frame * 0.25);
                run.mDynamics = GpuSceneVkFixture::viewDynamics(*run.mScene.mScene, frame, run.mView->getCamera());
                run.mScene.mScene->sealFrame(frame);
                run.mBatches.clear();
                for (const auto& sealed : GpuSceneVkFixture::sealed(*run.mScene.mScene, frame))
                    for (const auto& commands : sealed->mSimulation)
                        run.mBatches.push_back(commands.mBatch);
                renderScene(value, run.mScene, *run.mView, frame, frame % Vulkan::sFramesInFlight);
            };
            for (Run* run : { &walked, &direct })
            {
                cullFrame(*run->mRoot, *run->mView, 1, 0.0);
                run->mScene.mScene->discardFrame(1);
            }
            std::size_t spawns = 0;
            for (unsigned int frame = 2; frame < 9; ++frame)
            {
                SCOPED_TRACE(frame);
                step(walked, frame);
                step(direct, frame);
                ASSERT_EQ(walked.mBatches.size(), direct.mBatches.size());
                for (std::size_t i = 0; i < walked.mBatches.size(); ++i)
                {
                    const SceneUtil::ParticleBatch& before = walked.mBatches[i];
                    const SceneUtil::ParticleBatch& after = direct.mBatches[i];
                    ASSERT_EQ(before.mFirst + before.mSteps.size(), after.mFirst + after.mSteps.size());
                    EXPECT_EQ(before.mBirths, after.mBirths);
                    const std::uint64_t first = std::max(before.mFirst, after.mFirst);
                    for (std::uint64_t index = first; index < before.mFirst + before.mSteps.size(); ++index)
                    {
                        const SceneUtil::ParticleStep& left = before.mSteps[index - before.mFirst];
                        const SceneUtil::ParticleStep& right = after.mSteps[index - after.mFirst];
                        EXPECT_EQ(std::memcmp(&left, &right, sizeof(left)), 0) << index;
                        spawns += left.mAction == SceneUtil::ParticleAction::Spawn ? 1 : 0;
                    }
                }
                ASSERT_EQ(walked.mDynamics.size(), direct.mDynamics.size());
                for (std::size_t i = 0; i < walked.mDynamics.size(); ++i)
                {
                    EXPECT_EQ(walked.mDynamics[i].mWorld, direct.mDynamics[i].mWorld);
                    EXPECT_EQ(walked.mDynamics[i].mCenter, direct.mDynamics[i].mCenter);
                    EXPECT_EQ(walked.mDynamics[i].mRadius, direct.mDynamics[i].mRadius);
                    EXPECT_EQ(walked.mDynamics[i].mOrder, direct.mDynamics[i].mOrder);
                }
            }
            EXPECT_GT(spawns, 0u);
            EXPECT_EQ(walked.mEffect.mParticles->getLastFrameNumber(), direct.mEffect.mParticles->getLastFrameNumber());
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_undrawn_particle_state)
    {
        Device& value = shared();
        for (bool cpu : { false, true })
        {
            SCOPED_TRACE(cpu ? "CPU quota fallback" : "GPU tail");
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeParticleEffect(*material);
            if (cpu)
                effect.mParticles->setQuota(20000000);
            osg::ref_ptr<osg::MatrixTransform> position = new osg::MatrixTransform;
            position->setMatrix(osg::Matrixd::translate(0.f, 20.f, 0.f));
            position->getOrCreateStateSet()->setAttribute(
                new osg::Depth(osg::Depth::NEVER), osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            effect.mRoot->removeChild(effect.mDrawable);
            position->addChild(effect.mDrawable);
            effect.mRoot->addChild(position);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            effect.mDrawable->setNodeMask(0);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            auto view = makeCullView(*root);
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            position->setMatrix(osg::Matrixd::translate(0.f, 40.f, 0.f));
            osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
            state->setAttribute(
                new osg::Depth(osg::Depth::ALWAYS), osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            position->setStateSet(state);
            cullFrame(*root, *view, 2, 0.5);
            scene.mScene->sealFrame(2);
            renderScene(value, scene, *view, 2, 0);
            ASSERT_EQ(effect.mParticles->numParticles(), 1);
            ASSERT_NEAR(effect.mParticles->getParticle(0)->getPosition().y(), -40.f, 0.0001f);
            ASSERT_EQ(effect.mParticles->getSimulation(), nullptr);
            effect.mDrawable->setNodeMask(~0u);
            osg::observer_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
            osg::observer_ptr<osgParticle::ModularProgram> program = effect.mProgram;
            osg::observer_ptr<osgParticle::ParticleSystemUpdater> updater = effect.mUpdater;
            osg::observer_ptr<NifOsg::Emitter> emitter = effect.mEmitter;
            osg::observer_ptr<osg::Node> ancestor = position.get();
            root->removeChild(effect.mRoot);
            effect = {};
            position = nullptr;
            state = nullptr;
            EXPECT_FALSE(emitter.valid());
            EXPECT_FALSE(ancestor.valid());
            const auto render = [&](unsigned int frame, double time) {
                cullFrame(*root, *view, frame, time);
                scene.mScene->sealFrame(frame);
                return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            };
            expectWorldAlpha(render(3, 1.0), -20.f, 0.f, 0.25f);
            ASSERT_TRUE(particles.valid());
            EXPECT_EQ(particles->getSimulation() == nullptr, cpu);
            expectWorldAlpha(render(4, 1.5), -10.f, 0.f, 0.25f);
            expectWorldAlpha(render(5, 1.75), -10.f, 0.f, 0.73f);
            for (unsigned int frame = 6; frame != 6 + Vulkan::sFramesInFlight * 3; ++frame)
                render(frame, 2.0 + (frame - 6) * 0.25);
            EXPECT_FALSE(particles.valid());
            EXPECT_FALSE(program.valid());
            EXPECT_FALSE(updater.valid());
        }
    }

    enum class ParticleTail
    {
        Unresolved,
        Undrawn,
        Exhausted,
    };

    // Removes one particle effect and retires its tail.
    void checkParticleTail(Device& value, ParticleTail tail)
    {
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        if (tail == ParticleTail::Unresolved)
            effect.mParticles->getOrCreateStateSet()->removeAttribute(osg::StateAttribute::PROGRAM);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        if (tail != ParticleTail::Exhausted)
            effect.mDrawable->setNodeMask(0);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            const auto submitted = value.mRing->submitted();
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            if (tail == ParticleTail::Exhausted)
            {
                EXPECT_EQ(value.mRing->submitted(), submitted);
            }
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        const RenderedScene first = render(2, 0.5);
        switch (tail)
        {
            case ParticleTail::Unresolved:
                ASSERT_EQ(effect.mParticles->numParticles(), 1);
                break;
            case ParticleTail::Undrawn:
                EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
                ASSERT_EQ(effect.mParticles->numParticles(), 1);
                EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -30.f, 0.0001f);
                effect.mDrawable->setNodeMask(~0u);
                break;
            case ParticleTail::Exhausted:
                expectWorldAlpha(first, -30.f, 0.f, 0.25f);
                ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
                EXPECT_EQ(effect.mParticles->numParticles(), 0);
                break;
        }
        osg::observer_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
        osg::observer_ptr<osgParticle::ModularProgram> program = effect.mProgram;
        osg::observer_ptr<osgParticle::ParticleSystemUpdater> updater = effect.mUpdater;
        osg::observer_ptr<NifOsg::Emitter> emitter = effect.mEmitter;
        root->removeChild(effect.mRoot);
        effect = {};
        EXPECT_FALSE(emitter.valid());
        if (tail == ParticleTail::Unresolved)
        {
            expectWorldAlpha(render(3, 1.0), -20.f, 0.f, 0.73f);
            ASSERT_TRUE(particles.valid());
            EXPECT_EQ(particles->getSimulation(), nullptr);
            ASSERT_EQ(particles->numParticles(), 1);
            EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
            EXPECT_NEAR(particles->getParticle(0)->getAge(), 1.0, 0.0001);
        }
        else
        {
            expectWorldAlpha(render(3, 1.0), -20.f, 0.f, 0.25f);
            if (tail == ParticleTail::Exhausted)
            {
                EXPECT_TRUE(particles.valid());
                EXPECT_TRUE(program.valid());
                EXPECT_TRUE(updater.valid());
            }
            expectWorldAlpha(render(4, 1.5), -10.f, 0.f, 0.25f);
            expectWorldAlpha(render(5, 1.75), -10.f, 0.f, 0.73f);
        }
        const unsigned int next = tail == ParticleTail::Unresolved ? 4u : 6u;
        const double start = tail == ParticleTail::Unresolved ? 1.5 : 2.0;
        for (unsigned int frame = next; frame != next + Vulkan::sFramesInFlight * 3; ++frame)
            render(frame, start + (frame - next) * 0.25);
        EXPECT_FALSE(particles.valid());
        EXPECT_FALSE(program.valid());
        EXPECT_FALSE(updater.valid());
    }

    TEST_F(MWRenderGpuSceneVk, retires_unresolved_particle_tail)
    {
        checkParticleTail(shared(), ParticleTail::Unresolved);
    }

    void checkMixedParticles(Device& value, bool forceCpu)
    {
        Scene scene(value);
        scene.mScene->setTextureBudget(8);
        GpuSceneVkFixture::resolveTextures(*scene.mScene, 0);
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        if (forceCpu)
            backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        std::array<ParticleEffect, 2> effects{ makeParticleEffect(*material), makeParticleEffect(*material) };
        constexpr unsigned int quota = 1000;
        constexpr std::size_t limit = std::size_t{ 1024 } * 1024;
        osg::Group* root = scene.mScene->getNode();
        for (std::size_t i = 0; i < effects.size(); ++i)
        {
            auto& effect = effects[i];
            effect.mEmitter->setEnabled(false);
            effect.mParticles->setQuota(i == 0 ? quota : 2);
            auto* particle = effect.mParticles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(i == 0 ? -20.f : 20.f, 0.f, 0.f));
            particle->setVelocity(osg::Vec3f());
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.0, visitor);
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        }
        auto mesh = makeSurface(*material, nullptr, 0.f, 0.5f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
        setUnitAlpha(mesh);
        mesh.mGeometry->setDataVariance(osg::Object::DYNAMIC);
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        for (unsigned int i = 0; i < 512; ++i)
        {
            vertices->push_back({ 56.f, 16.f, 0.f });
            vertices->push_back({ 64.f, 16.f, 0.f });
            vertices->push_back({ 64.f, 24.f, 0.f });
            vertices->push_back({ 56.f, 24.f, 0.f });
        }
        mesh.mGeometry->setVertexArray(vertices);
        mesh.mGeometry->setColorArray(nullptr);
        mesh.mGeometry->setTexCoordArray(0, nullptr);
        mesh.mGeometry->removePrimitiveSet(0, mesh.mGeometry->getNumPrimitiveSets());
        mesh.mGeometry->addPrimitiveSet(new osg::DrawArrays(GL_QUADS, 0, static_cast<GLsizei>(vertices->size())));
        mesh.mGeometry->dirtyBound();
        root->addChild(mesh.mRoot);
        scene.mScene->capture(*mesh.mRoot, GpuProducer::Animation);
        const std::size_t meshBytes = vertices->size() * sizeof(SceneUtil::PackedVertex);
        const std::size_t budgetBytes = vertices->size() * SceneUtil::sBudgetVertexBytes;
        const std::size_t particleBytes = 2 * (static_cast<std::size_t>(quota) + 2) * 4 * SceneUtil::sBudgetVertexBytes;
        EXPECT_LT(particleBytes, limit);
        EXPECT_GT(budgetBytes + particleBytes, limit);
        EXPECT_LT(budgetBytes + SceneUtil::sBudgetVertexBytes * 4 * 4, limit);
        std::array<osg::ref_ptr<osgUtil::SceneView>, 2> views{ makeCullView(*root), makeCullView(*root) };
        views[1]->setViewMatrix(osg::Matrixd::translate(-40.f, 0.f, 0.f));
        cullFrame(*root, *views[0], 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *views[0], 2, 0.0);
        scene.mScene->sealFrame(2);
        const auto kept = effects[1].mParticles->getSimulation();
        if (!forceCpu)
        {
            ASSERT_NE(effects[0].mParticles->getSimulation(), nullptr);
            ASSERT_NE(kept, nullptr);
        }
        const auto warm = renderScene(value, scene, *views[0], 2, 0);
        expectWorldAlpha(warm, -20.f, 0.f, 0.25f);
        expectWorldAlpha(warm, 20.f, 0.f, 0.25f);
        expectWorldAlpha(warm, 60.f, 20.f, 0.5f);

        for (unsigned int frame = 3; frame <= 7; ++frame)
        {
            SCOPED_TRACE(frame);
            const auto submitted = value.mRing->submitted();
            cullFrame(*root, *views[0], frame, 0.0);
            if (frame != 7)
                cullFrame(*root, *views[1], frame, 0.0);
            scene.mScene->sealFrame(frame);
            EXPECT_EQ(value.mRing->submitted(), submitted + (!forceCpu && frame == 3 ? 1u : 0u));
            EXPECT_EQ(effects[0].mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effects[0].mParticles->numParticles(), 1);
            if (effects[0].mParticles->numParticles() == 1)
            {
                EXPECT_NEAR(effects[0].mParticles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
            }
            if (!forceCpu)
            {
                EXPECT_EQ(effects[1].mParticles->getSimulation(), kept);
            }
            {
                const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
                ASSERT_FALSE(sealed.empty());
                ASSERT_NE(sealed.front(), nullptr);
                EXPECT_EQ(sealed.front()->mVertices.size(), meshBytes);
                EXPECT_LT(budgetBytes
                        + static_cast<std::size_t>(sealed.front()->mParticleCount) * 4 * SceneUtil::sBudgetVertexBytes,
                    limit);
                if (!forceCpu)
                {
                    EXPECT_EQ(sealed.front()->mSimulation.size(), 1u);
                    EXPECT_EQ(sealed.front()->mParticleViews.size(), frame == 7 ? 1u : 2u);
                }
            }
            if (!forceCpu && frame == 3)
            {
                SceneUtil::ParticleSnapshot unchanged;
                EXPECT_NO_THROW(unchanged = kept->mReadback());
                EXPECT_EQ(unchanged.mStates.size(), 1u);
                EXPECT_TRUE(unchanged.mFree.empty());
                EXPECT_EQ(kept->getCapacity(), 2u);
                if (unchanged.mStates.size() == 1)
                {
                    EXPECT_NEAR(unchanged.mStates[0].mPositionAge.x(), 20.f, 0.0001f);
                }
            }
            const std::size_t selected = frame == 7 ? 0 : (frame - 3) % 2;
            const float shift = selected == 0 ? 0.f : -40.f;
            const auto rendered = renderScene(value, scene, *views[selected], frame, frame % Vulkan::sFramesInFlight);
            expectWorldAlpha(rendered, -20.f + shift, 0.f, 0.25f);
            expectWorldAlpha(rendered, 20.f + shift, 0.f, 0.25f);
            expectWorldAlpha(rendered, 60.f + shift, 20.f, 0.5f);
        }

        scene.mScene->capture(*effects[0].mRoot, GpuProducer::Animation);
        const auto submitted = value.mRing->submitted();
        cullFrame(*root, *views[0], 8, 0.0);
        scene.mScene->sealFrame(8);
        EXPECT_EQ(value.mRing->submitted(), submitted);
        if (!forceCpu)
        {
            EXPECT_NE(effects[0].mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effects[0].mParticles->numParticles(), 0);
            EXPECT_EQ(effects[1].mParticles->getSimulation(), kept);
        }
        const auto recaptured = renderScene(value, scene, *views[0], 8, 0);
        expectWorldAlpha(recaptured, -20.f, 0.f, 0.25f);
        expectWorldAlpha(recaptured, 20.f, 0.f, 0.25f);
        expectWorldAlpha(recaptured, 60.f, 20.f, 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, cpu_mixed_particles_fit)
    {
        Device& value = shared();
        checkMixedParticles(value, true);
    }

    TEST_F(MWRenderGpuSceneVk, hands_off_particle_output)
    {
        Device& value = shared();
        checkMixedParticles(value, false);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_world_particle_root)
    {
        Device& value = shared();
        checkParticleRoot(value, 0);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_sibling_particle_root)
    {
        Device& value = shared();
        checkParticleRoot(value, 1);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_preview_particle_root)
    {
        Device& value = shared();
        checkParticleRoot(value, 2);
    }

    TEST_F(MWRenderGpuSceneVk, discards_terminal_particle_state)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        for (bool failedStop : { false, true })
        {
            SCOPED_TRACE(failedStop ? "failed handoff" : "direct disposal");
            Clockwork::RendererOptions options;
            options.mWidth = 64;
            options.mHeight = 64;
            options.mEntry = Settings::RendererEntry::Vulkan13;
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            options.mCachePath = std::filesystem::temp_directory_path() / "particle-terminal-cache";
            auto renderer = Clockwork::Renderer::create(options);
            ASSERT_NE(renderer, nullptr);
            Scene scene(value);
            scene.mScene->detachDevice();
            scene.mScene->attachDevice(renderer->sceneDevice());
            renderer->setScene(scene.mScene.get(), &scene.mShaders);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeParticleEffect(*material);
            effect.mEmitter->setEnabled(false);
            auto* initial = effect.mParticles->createParticle(nullptr);
            ASSERT_NE(initial, nullptr);
            initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
            initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            auto view = makeCullView(*root);
            scene.mScene->setPrepassCamera(view->getCamera());
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            cullFrame(*root, *view, 2, 0.5);
            scene.mScene->sealFrame(2);
            const auto simulation = effect.mParticles->getSimulation();
            ASSERT_NE(simulation, nullptr);
            ASSERT_EQ(effect.mParticles->numParticles(), 0);
            const auto reader = simulation->mReadback;
            const auto beforeSnapshot = reader();
            const auto& before = beforeSnapshot.mStates;
            ASSERT_EQ(before.size(), 1u);
            EXPECT_TRUE(beforeSnapshot.mFree.empty());
            EXPECT_EQ(simulation->getCapacity(), 2u);
            EXPECT_GT(before[0].mAngleAlive.w(), 0.f);
            EXPECT_NEAR(before[0].mPositionAge.x(), -30.f, 0.0001f);
            EXPECT_NEAR(before[0].mPositionAge.w(), 0.5f, 0.0001f);
            auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
            ASSERT_EQ(sealed.size(), 1u);
            ASSERT_EQ(sealed.front()->mSimulation.size(), 1u);
            const std::weak_ptr storage(sealed.front()->mSimulation.front().mStorage);
            sealed.clear();
            auto* driver = renderer->sceneDevice().mDriver;
            driver->quiesce();
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.25, visitor);
            ASSERT_FALSE(effect.mParticles->sealSimulation().mSteps.empty());
            auto& backend = GpuSceneVkFixture::device(*scene.mScene);
            const auto reserved = backend.mParticleBudget;
            ASSERT_GT(reserved->mBytes.load(std::memory_order_relaxed), 0u);
            EXPECT_EQ(reserved->mCapacity.load(std::memory_order_relaxed), 2u);
            ASSERT_TRUE(backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
            ASSERT_NE(scene.mScene->pipelines(), nullptr);
            const auto failure = [](auto&& operation) {
                try
                {
                    operation();
                }
                catch (const std::exception& error)
                {
                    return std::string(error.what());
                }
                return std::string();
            };
            backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
            if (failedStop)
            {
                EXPECT_EQ(failure([&] { renderer->stop(); }), "Particle simulation dispatch failed");
            }
            const auto submitted = renderer->ring().submitted();
            const bool recording = renderer->ring().recording();
            const auto hazards = syncHazards(renderer->device().instance());
            EXPECT_NO_THROW(renderer->stop(false));
            EXPECT_THROW(reader(), std::runtime_error);
            EXPECT_NO_THROW(renderer->detachScene(false));
            EXPECT_NO_THROW(scene.mScene->detachDevice(false));
            EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effect.mParticles->numParticles(), 0);
            EXPECT_TRUE(storage.expired());
            EXPECT_EQ(reserved->mBytes.load(std::memory_order_relaxed), 0u);
            EXPECT_EQ(reserved->mCapacity.load(std::memory_order_relaxed), 0u);
            EXPECT_EQ(scene.mScene->pipelines(), nullptr);
            EXPECT_EQ(renderer->ring().submitted(), submitted);
            EXPECT_EQ(renderer->ring().recording(), recording);
            EXPECT_EQ(syncHazards(renderer->device().instance()), hazards);
            EXPECT_EQ(
                failure([&] { driver->readParticles(*scene.mScene, std::make_shared<GpuScene::ParticleReadback>()); }),
                "Particle readback driver stopped");
            if (scene.mScene->pipelines() != nullptr)
            {
                GpuSceneVkFixture::device(*scene.mScene).mRunnable[GpuSceneVkFixture::Device::StageSimulate] = true;
                scene.mScene->releaseParticleDriver(*driver);
                scene.mScene->detachDevice();
            }
            EXPECT_NO_THROW(renderer->detachScene(false));
            EXPECT_NO_THROW(scene.mScene->detachDevice(false));
            EXPECT_NO_THROW(renderer->stop(false));
            scene.mScene->sealFrame(3);
            EXPECT_NO_THROW(renderer.reset());
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_failed_particle_detach)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mValidation.mSync = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-detach-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 0);
        const auto reader = simulation->mReadback;
        const auto beforeSnapshot = reader();
        const auto& before = beforeSnapshot.mStates;
        ASSERT_EQ(before.size(), 1u);
        EXPECT_TRUE(beforeSnapshot.mFree.empty());
        EXPECT_EQ(simulation->getCapacity(), 2u);
        EXPECT_NEAR(before[0].mPositionAge.x(), -30.f, 0.0001f);
        EXPECT_NEAR(before[0].mPositionAge.w(), 0.5f, 0.0001f);
        auto* driver = renderer->sceneDevice().mDriver;
        driver->quiesce();
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.25, visitor);
        ASSERT_FALSE(effect.mParticles->sealSimulation().mSteps.empty());
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        struct RestoreStage
        {
            bool& mFlag;
            bool mActive = true;
            void restore()
            {
                if (mActive)
                {
                    mFlag = true;
                    mActive = false;
                }
            }
            ~RestoreStage() { restore(); }
        } restoreStage{ backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] };
        const auto failure = [](auto&& operation) {
            try
            {
                operation();
            }
            catch (const std::exception& error)
            {
                return std::string(error.what());
            }
            return std::string();
        };
        const auto hazards = syncHazards(renderer->device().instance());
        const auto vuids = vuidMessages(renderer->device().instance());
        backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        EXPECT_EQ(failure([&] { scene.mScene->setEnabled(false); }), "Particle simulation dispatch failed");
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        EXPECT_FALSE(backend.mParticleDriverStopped);
        EXPECT_TRUE(scene.mScene->isEnabled());
        EXPECT_THROW(reader(), std::runtime_error);
        EXPECT_NO_THROW(scene.mScene->setEnabled(true));
        backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = true;
        SceneUtil::ParticleSnapshot resumedSnapshot;
        EXPECT_NO_THROW(resumedSnapshot = reader());
        const auto& resumed = resumedSnapshot.mStates;
        EXPECT_EQ(resumed.size(), 1u);
        EXPECT_TRUE(resumedSnapshot.mFree.empty());
        EXPECT_EQ(simulation->getCapacity(), 2u);
        if (resumed.size() == 1)
        {
            EXPECT_GT(resumed[0].mAngleAlive.w(), 0.f);
            EXPECT_NEAR(resumed[0].mPositionAge.x(), -25.f, 0.0001f);
            EXPECT_NEAR(resumed[0].mPositionAge.w(), 0.75f, 0.0001f);
        }
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        driver->quiesce();
        effect.mParticles->update(0.25, visitor);
        EXPECT_FALSE(effect.mParticles->sealSimulation().mSteps.empty());
        backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        EXPECT_EQ(failure([&] { renderer->detachScene(); }), "Particle simulation dispatch failed");
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        EXPECT_FALSE(backend.mParticleDriverStopped);
        EXPECT_EQ(failure([&] { renderer->stop(); }), "Particle simulation dispatch failed");
        EXPECT_TRUE(backend.mParticleDriverStopped);
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        restoreStage.restore();
        EXPECT_NO_THROW(scene.mScene->setEnabled(false));
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 1);
        if (effect.mParticles->numParticles() == 1)
        {
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getAge(), 1.0, 0.0001);
        }
        EXPECT_THROW(reader(), std::runtime_error);
        scene.mScene->releaseParticleDriver(*driver);
        scene.mScene->setEnabled(false);
        EXPECT_NO_THROW(renderer->detachScene());
        EXPECT_NO_THROW(scene.mScene->detachDevice());
        EXPECT_NO_THROW(renderer->stop());
        EXPECT_EQ(syncHazards(renderer->device().instance()), hazards);
        EXPECT_EQ(vuidMessages(renderer->device().instance()), vuids);
        EXPECT_NO_THROW(renderer.reset());
    }

    TEST_F(MWRenderGpuSceneVk, stops_after_particle_failure)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mValidation.mSync = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-stop-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* particle = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 0);
        auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
        ASSERT_FALSE(sealed.empty());
        ASSERT_EQ(sealed.front()->mSimulation.size(), 1u);
        const auto reader = simulation->mReadback;
        auto* driver = renderer->sceneDevice().mDriver;
        const auto hazards = syncHazards(renderer->device().instance());
        const auto vuids = vuidMessages(renderer->device().instance());
        for (std::size_t i = 0; i < Vulkan::sFramesInFlight; ++i)
        {
            const auto statesSnapshot = reader();
            const auto& states = statesSnapshot.mStates;
            ASSERT_EQ(states.size(), 1u);
            EXPECT_TRUE(statesSnapshot.mFree.empty());
            EXPECT_EQ(simulation->getCapacity(), 2u);
            EXPECT_NEAR(states[0].mPositionAge.x(), -30.f, 0.0001f);
            EXPECT_NEAR(states[0].mPositionAge.w(), 0.5f, 0.0001f);
        }
        driver->quiesce();
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.25, visitor);
        auto request = std::make_shared<GpuScene::ParticleReadback>();
        request->mCommands = sealed.front()->mSimulation;
        request->mCommands.front().mBatch = effect.mParticles->sealSimulation();
        ASSERT_FALSE(request->mCommands.front().mBatch.mSteps.empty());
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        struct RestoreStage
        {
            bool& mFlag;
            bool mActive = true;
            void restore()
            {
                if (mActive)
                {
                    mFlag = true;
                    mActive = false;
                }
            }
            ~RestoreStage() { restore(); }
        } restoreStage{ backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] };
        backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        const auto released = release.get_future().share();
        renderer->ring().retire(
            [&] {
                entered.set_value();
                released.wait();
            },
            renderer->ring().submitted());
        const auto failure = [](auto&& operation) {
            try
            {
                operation();
            }
            catch (const std::exception& error)
            {
                return std::string(error.what());
            }
            return std::string();
        };
        auto pending = std::async(
            std::launch::async, [&] { return failure([&] { driver->readParticles(*scene.mScene, request); }); });
        const bool enteredReady = enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        EXPECT_TRUE(enteredReady);
        EXPECT_EQ(pending.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        auto stopped = std::async(std::launch::async, [&] { return failure([&] { renderer->stop(); }); });
        EXPECT_EQ(pending.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        EXPECT_EQ(stopped.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        release.set_value();
        EXPECT_EQ(pending.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_EQ(stopped.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_EQ(pending.get(), "Particle simulation dispatch failed");
        EXPECT_EQ(stopped.get(), "Particle simulation dispatch failed");
        EXPECT_TRUE(GpuSceneVkFixture::particleReaderClosed(*scene.mScene));
        driver->quiesce();
        EXPECT_NE(request->mReadback.mBuffer, VK_NULL_HANDLE);
        EXPECT_TRUE(request->mSnapshots.empty());
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        EXPECT_TRUE(backend.mParticleDriverStopped);
        EXPECT_EQ(failure([&] { driver->readParticles(*scene.mScene, request); }), "Particle readback driver stopped");
        restoreStage.restore();
        EXPECT_NO_THROW(scene.mScene->setEnabled(false));
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 1);
        if (effect.mParticles->numParticles() == 1)
        {
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -25.f, 0.0001f);
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getAge(), 0.75, 0.0001);
        }
        EXPECT_THROW(reader(), std::runtime_error);
        request.reset();
        sealed.clear();
        EXPECT_NO_THROW(renderer->detachScene());
        EXPECT_NO_THROW(scene.mScene->detachDevice());
        EXPECT_NO_THROW(scene.mScene->detachDevice());
        EXPECT_NO_THROW(renderer->stop());
        EXPECT_EQ(syncHazards(renderer->device().instance()), hazards);
        EXPECT_EQ(vuidMessages(renderer->device().instance()), vuids);
        EXPECT_NO_THROW(renderer.reset());
    }

    TEST_F(MWRenderGpuSceneVk, hung_readback_loses_device)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-hang-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* particle = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        const auto reader = simulation->mReadback;
        ASSERT_EQ(reader().mStates.size(), 1u);
        auto* driver = renderer->sceneDevice().mDriver;
        ASSERT_NE(driver, nullptr);
        Vulkan::Device& device = renderer->device();
        int lost = 0;
        device.setLostCallback([&] { ++lost; });
        driver->quiesce();
        // A host-released wait holds every later submission.
        VkSemaphoreTypeCreateInfo type{};
        type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        info.pNext = &type;
        VkSemaphore gate = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateSemaphore(device.handle(), &info, nullptr, &gate), VK_SUCCESS);
        VkSemaphoreSubmitInfo wait{};
        wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait.semaphore = gate;
        wait.value = 1;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &wait;
        ASSERT_EQ(device.commands().submit(device.queue(), submit, VK_NULL_HANDLE), VK_SUCCESS);
        const auto failure = [](auto&& operation) {
            try
            {
                operation();
            }
            catch (const std::exception& error)
            {
                return std::string(error.what());
            }
            return std::string();
        };
        auto pending = std::async(std::launch::async, [&] { return failure([&] { reader(); }); });
        const bool returned = pending.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        VkSemaphoreSignalInfo release{};
        release.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        release.semaphore = gate;
        release.value = 1;
        EXPECT_EQ(vkSignalSemaphore(device.handle(), &release), VK_SUCCESS);
        EXPECT_TRUE(returned);
        EXPECT_EQ(pending.get(), "Vulkan device lost");
        EXPECT_EQ(lost, 1);
        driver->quiesce();
        device.waitIdle();
        device.setLostCallback({});
        vkDestroySemaphore(device.handle(), gate, nullptr);
        EXPECT_NO_THROW(scene.mScene->setEnabled(false));
        EXPECT_NO_THROW(renderer->detachScene());
        EXPECT_NO_THROW(scene.mScene->detachDevice());
        EXPECT_NO_THROW(renderer->stop());
        EXPECT_NO_THROW(renderer.reset());
    }

    ParticleEffect makeGravityEffect(osg::Program& material)
    {
        auto effect = makeParticleEffect(material);
        effect.mEmitter->setEnabled(false);
        auto* particle = effect.mParticles->createParticle(nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f());
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        Nif::NiGravity gravity;
        gravity.mForce = 25.f;
        gravity.mType = Nif::ForceType::Wind;
        gravity.mPosition = osg::Vec3f();
        gravity.mDirection = osg::Vec3f(0.f, 1.f, 0.f);
        gravity.mDecay = 0.f;
        effect.mProgram->addOperator(new NifOsg::GravityAffector(&gravity));
        return effect;
    }

    struct SkipParticleProgram final : osg::NodeCallback
    {
        void operator()(osg::Node*, osg::NodeVisitor*) override {}
    };

    TEST_F(MWRenderGpuSceneVk, rejects_particle_leaf_callbacks)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        osg::ref_ptr<SkipParticleProgram> callback = new SkipParticleProgram;
        effect.mProgram->setCullCallback(callback);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_EQ(effect.mProgram->getCullCallback(), callback);
        EXPECT_FLOAT_EQ(effect.mParticles->getParticle(0)->getVelocity().y(), 0.f);
        expectWorldAlpha(renderScene(value, scene, *view, 2, 0), -40.f, 0.f, 0.25f);
    }

    TEST_F(MWRenderGpuSceneVk, clears_inactive_particle_schedule)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        osg::ref_ptr<osg::Switch> branch = new osg::Switch;
        branch->addChild(effect.mRoot, true);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const EffectFrames render(value, scene, *branch);
        expectWorldAlpha(render(2, 0.5), -40.f, 10.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        branch->setValue(0, false);
        render(3, 1.0);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
        render.mRoot->removeChild(branch);
        effect = {};
        branch = nullptr;
        // The tail replays the last traversed schedule.
        const RenderedScene removed = render(4, 1.5);
        expectWorldAlpha(removed, -40.f, 10.f, 0.73f);
        expectWorldAlpha(removed, -40.f, 70.f, 0.25f);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto statesSnapshot = particles->getSimulation()->mReadback();
        const auto& states = statesSnapshot.mStates;
        ASSERT_EQ(states.size(), 1u);
        EXPECT_TRUE(statesSnapshot.mFree.empty());
        EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
        EXPECT_NEAR(states[0].mPositionAge.y(), 70.f, 0.0001f);
        EXPECT_NEAR(states[0].mPositionAge.w(), 1.5f, 0.0001f);
        EXPECT_NEAR(states[0].mVelocityLife.y(), 60.f, 0.0001f);
        osg::observer_ptr<NifOsg::ParticleSystem> retired = particles;
        particles = nullptr;
        for (unsigned int frame = 5; frame != 5 + Vulkan::sFramesInFlight * 3; ++frame)
            render(frame, 200.0 + frame);
        EXPECT_FALSE(retired.valid());
    }

    TEST_F(MWRenderGpuSceneVk, keeps_particle_clone_schedule)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const EffectFrames render(value, scene, *effect.mRoot);
        expectWorldAlpha(render(2, 0.5), -40.f, 10.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        SceneUtil::CopyOp copy;
        osg::ref_ptr<osg::Group> clone = dynamic_cast<osg::Group*>(effect.mRoot->clone(copy));
        ASSERT_NE(clone, nullptr);
        auto* updater = dynamic_cast<osgParticle::ParticleSystemUpdater*>(clone->getChild(2));
        ASSERT_NE(updater, nullptr);
        ASSERT_EQ(updater->getNumParticleSystems(), 1u);
        EXPECT_NE(updater->getParticleSystem(0), effect.mParticles.get());
        ASSERT_EQ(updater->getParticleSystem(0)->numParticles(), 1);
        effect.mRoot->setNodeMask(0);
        render.mRoot->addChild(clone);
        render(3, 1.0);
        EXPECT_NEAR(updater->getParticleSystem(0)->getParticle(0)->getPosition().y(), 30.f, 0.0001f);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
        render.mRoot->removeChild(effect.mRoot);
        render.mRoot->removeChild(clone);
        effect = {};
        clone = nullptr;
        // Only the original's own schedule moves it.
        expectWorldAlpha(render(4, 1.5), -40.f, 10.f, 0.73f);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto statesSnapshot = particles->getSimulation()->mReadback();
        const auto& states = statesSnapshot.mStates;
        ASSERT_EQ(states.size(), 1u);
        EXPECT_TRUE(statesSnapshot.mFree.empty());
        EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
        EXPECT_NEAR(states[0].mPositionAge.y(), 70.f, 0.0001f);
        EXPECT_NEAR(states[0].mPositionAge.w(), 1.5f, 0.0001f);
        EXPECT_NEAR(states[0].mVelocityLife.y(), 60.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_appended_particle_callbacks)
    {
        Device& value = shared();
        for (bool blockUpdater : { false, true })
        {
            SCOPED_TRACE(blockUpdater ? "updater callback" : "program callback");
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeGravityEffect(*material);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            auto view = makeCullView(*root);
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            cullFrame(*root, *view, 2, 0.5);
            scene.mScene->sealFrame(2);
            expectWorldAlpha(renderScene(value, scene, *view, 2, 0), -40.f, 10.f, 0.25f);
            ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
            osg::Node* leaf = blockUpdater ? static_cast<osg::Node*>(effect.mUpdater.get()) : effect.mProgram.get();
            osg::ref_ptr<osg::Node> clone = dynamic_cast<osg::Node*>(leaf->clone(osg::CopyOp::SHALLOW_COPY));
            ASSERT_NE(clone, nullptr);
            osg::ref_ptr<SkipParticleProgram> callback = new SkipParticleProgram;
            leaf->addCullCallback(callback);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
            ASSERT_EQ(effect.mParticles->numParticles(), 1);
            EXPECT_EQ(leaf->getCullCallback(), callback.get());
            ASSERT_NE(clone->getCullCallback(), nullptr);
            EXPECT_EQ(clone->getCullCallback()->getNestedCallback(), callback.get());
            cullFrame(*root, *view, 3, 1.0);
            scene.mScene->sealFrame(3);
            const float y = blockUpdater ? 10.f : 20.f;
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().y(), y, 0.0001f);
            EXPECT_NEAR(effect.mParticles->getParticle(0)->getVelocity().y(), blockUpdater ? 40.f : 20.f, 0.0001f);
            expectWorldAlpha(renderScene(value, scene, *view, 3, 1), -40.f, y, 0.25f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_undrawn_particle_tail)
    {
        checkParticleTail(shared(), ParticleTail::Undrawn);
    }

    TEST_F(MWRenderGpuSceneVk, retries_particle_root_handoff)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* particle = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::ref_ptr<SceneUtil::LightManager> original = new SceneUtil::LightManager;
        original->setLightingMask(0);
        osg::Group* sentinel = scene.mScene->addRoot(original);
        original->addChild(sentinel);
        original->addChild(effect.mRoot);
        const auto rootId = scene.mScene->rootOf(*sentinel);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation, ~0u, rootId);
        auto view = makeCullView(*original);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*original, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*original, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        expectWorldAlpha(renderScene(value, scene, *view, 2, 0), -30.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 0);
        effect.mParticles->update(0.25, visitor);
        ASSERT_FALSE(effect.mParticles->sealSimulation().mSteps.empty());
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        auto& runnable = backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate];
        ASSERT_TRUE(runnable);
        struct RestoreStage
        {
            bool& mFlag;
            ~RestoreStage() { mFlag = true; }
        } restoreStage{ runnable };
        runnable = false;
        const auto submitted = value.mRing->submitted();
        EXPECT_THROW(scene.mScene->releaseRoot(*sentinel), std::runtime_error);
        EXPECT_EQ(value.mRing->submitted(), submitted);
        EXPECT_EQ(scene.mScene->rootOf(*sentinel), rootId);
        EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        osg::ref_ptr<SceneUtil::LightManager> probe = new SceneUtil::LightManager;
        osg::ref_ptr<osg::Group> probeNode = scene.mScene->addRoot(probe);
        EXPECT_NE(scene.mScene->rootOf(*probeNode), rootId);
        scene.mScene->releaseRoot(*probeNode);
        runnable = true;
        // Reset the standalone owner's discarded command buffer.
        value.mRing->begin(0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->releaseRoot(*sentinel);
        EXPECT_EQ(scene.mScene->rootOf(*sentinel), 0u);
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -25.f, 0.0001f);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getVelocity().x(), 20.f, 0.0001f);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getAge(), 0.75, 0.0001);
        EXPECT_EQ(effect.mProgram->getCullCallback(), nullptr);
        EXPECT_EQ(effect.mUpdater->getCullCallback(), nullptr);
        scene.mScene->releaseRoot(*sentinel);
        osg::ref_ptr<osg::Group> replacement = scene.mScene->addRoot(probe);
        EXPECT_EQ(scene.mScene->rootOf(*replacement), rootId);
        scene.mScene->releaseRoot(*replacement);
        effect.mParticles->update(0.25, visitor);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
    }

    /// @param reuse The replacement root culls into discarded frame 2.
    void checkReleasedParticleRoot(Device& value, bool reuse)
    {
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* particle = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::ref_ptr<SceneUtil::LightManager> original = new SceneUtil::LightManager;
        original->setLightingMask(0);
        osg::Group* sentinel = scene.mScene->addRoot(original);
        original->addChild(sentinel);
        original->addChild(effect.mRoot);
        const auto rootId = scene.mScene->rootOf(*sentinel);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation, ~0u, rootId);
        auto view = makeCullView(*original);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*original, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*original, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        expectWorldAlpha(renderScene(value, scene, *view, 2, 0), -30.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        scene.mScene->releaseRoot(*sentinel);
        if (reuse)
            scene.mScene->discardFrame(2);
        original->removeChildren(0, original->getNumChildren());
        effect = {};
        original = nullptr;
        osg::ref_ptr<SceneUtil::LightManager> replacement = new SceneUtil::LightManager;
        replacement->setLightingMask(0);
        sentinel = scene.mScene->addRoot(replacement);
        replacement->addChild(sentinel);
        ASSERT_EQ(scene.mScene->rootOf(*sentinel), rootId);
        view = makeCullView(*replacement);
        scene.mScene->setPrepassCamera(view->getCamera());
        const unsigned int frame = reuse ? 2u : 3u;
        cullFrame(*replacement, *view, frame, reuse ? 0.5 : 1.0);
        scene.mScene->sealFrame(frame);
        const auto frames = GpuSceneVkFixture::sealed(*scene.mScene, frame);
        ASSERT_FALSE(frames.empty());
        EXPECT_TRUE(frames.front()->mParticleViews.empty());
        EXPECT_TRUE(frames.front()->mSimulation.empty());
        expectWorldAlpha(renderScene(value, scene, *view, frame, 1), -20.f, 0.f, 0.73f);
        scene.mScene->releaseRoot(*sentinel);
    }

    TEST_F(MWRenderGpuSceneVk, releases_particle_root)
    {
        checkReleasedParticleRoot(shared(), false);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_inactive_particle_programs)
    {
        Device& value = shared();
        for (bool masked : { false, true })
        {
            SCOPED_TRACE(masked ? "masked ancestor" : "inactive Switch");
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeGravityEffect(*material);
            effect.mRoot->removeChild(effect.mProgram);
            osg::ref_ptr<osg::Switch> branch = new osg::Switch;
            branch->addChild(effect.mProgram, true);
            effect.mRoot->insertChild(1, branch);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            if (masked)
                branch->setNodeMask(0);
            else
                branch->setValue(0, false);
            const EffectFrames render(value, scene, *effect.mRoot);
            expectWorldAlpha(render(2, 0.5), -40.f, 0.f, 0.25f);
            ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effect.mParticles->numParticles(), 0);
            osg::ref_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
            osg::observer_ptr<NifOsg::Emitter> emitter = effect.mEmitter;
            osg::observer_ptr<osg::Switch> ancestor = branch;
            render.mRoot->removeChild(effect.mRoot);
            effect = {};
            branch = nullptr;
            EXPECT_FALSE(emitter.valid());
            EXPECT_FALSE(ancestor.valid());
            expectWorldAlpha(render(3, 1.0), -40.f, 0.f, 0.25f);
            expectWorldAlpha(render(4, 1.5), -40.f, 0.f, 0.25f);
            ASSERT_NE(particles->getSimulation(), nullptr);
            const auto statesSnapshot = particles->getSimulation()->mReadback();
            const auto& states = statesSnapshot.mStates;
            ASSERT_EQ(states.size(), 1u);
            EXPECT_TRUE(statesSnapshot.mFree.empty());
            EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
            EXPECT_NEAR(states[0].mPositionAge.y(), 0.f, 0.0001f);
            EXPECT_NEAR(states[0].mVelocityLife.y(), 0.f, 0.0001f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_particle_program_order)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        effect.mRoot->removeChild(effect.mProgram);
        effect.mRoot->insertChild(2, effect.mProgram);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const EffectFrames render(value, scene, *effect.mRoot);
        expectWorldAlpha(render(2, 0.5), -40.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
        osg::observer_ptr<NifOsg::Emitter> emitter = effect.mEmitter;
        render.mRoot->removeChild(effect.mRoot);
        effect = {};
        EXPECT_FALSE(emitter.valid());
        expectWorldAlpha(render(3, 1.0), -40.f, 10.f, 0.25f);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto statesSnapshot = particles->getSimulation()->mReadback();
        const auto& states = statesSnapshot.mStates;
        ASSERT_EQ(states.size(), 1u);
        EXPECT_TRUE(statesSnapshot.mFree.empty());
        EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
        EXPECT_NEAR(states[0].mPositionAge.y(), 10.f, 0.0001f);
        EXPECT_NEAR(states[0].mVelocityLife.y(), 40.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_timed_particle_transform)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        effect.mProgram->setReferenceFrame(osgParticle::ParticleProcessor::ABSOLUTE_RF);
        effect.mProgram->setStartTime(0.5);
        effect.mProgram->setLifeTime(0.5);
        effect.mProgram->setEndless(false);
        effect.mRoot->removeChild(effect.mProgram);
        osg::ref_ptr<osg::MatrixTransform> transform
            = new osg::MatrixTransform(osg::Matrixd::rotate(-osg::PI_2, osg::Vec3d(0.0, 0.0, 1.0)));
        transform->addChild(effect.mProgram);
        effect.mRoot->insertChild(1, transform);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const EffectFrames render(value, scene, *effect.mRoot);
        expectWorldAlpha(render(2, 0.5), -40.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_DOUBLE_EQ(effect.mProgram->getCurrentTime(), 0.5);
        osg::ref_ptr<NifOsg::ParticleSystem> particles = effect.mParticles;
        osg::ref_ptr<osgParticle::ModularProgram> program = effect.mProgram;
        osg::observer_ptr<osg::MatrixTransform> ancestor = transform;
        render.mRoot->removeChild(effect.mRoot);
        effect = {};
        transform = nullptr;
        EXPECT_FALSE(ancestor.valid());
        expectWorldAlpha(render(3, 1.0), -30.f, 0.f, 0.25f);
        EXPECT_DOUBLE_EQ(program->getCurrentTime(), 1.0);
        expectWorldAlpha(render(4, 1.5), -20.f, 0.f, 0.25f);
        EXPECT_DOUBLE_EQ(program->getCurrentTime(), 1.5);
        ASSERT_NE(particles->getSimulation(), nullptr);
        const auto statesSnapshot = particles->getSimulation()->mReadback();
        const auto& states = statesSnapshot.mStates;
        ASSERT_EQ(states.size(), 1u);
        EXPECT_TRUE(statesSnapshot.mFree.empty());
        EXPECT_EQ(particles->getSimulation()->getCapacity(), 2u);
        EXPECT_NEAR(states[0].mPositionAge.x(), -20.f, 0.0001f);
        EXPECT_NEAR(states[0].mVelocityLife.x(), 20.f, 0.0001f);
        EXPECT_NEAR(states[0].mVelocityLife.y(), 0.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, retires_exhausted_particle_tail)
    {
        checkParticleTail(shared(), ParticleTail::Exhausted);
    }

    enum class Detach
    {
        MaskedThenRemoved,
        RepeatedCasts,
        RemovedBeforeFirstCull,
        WeatherWithSkyOff,
        WorldChange,
    };

    std::string detachName(const ::testing::TestParamInfo<Detach>& info)
    {
        switch (info.param)
        {
            case Detach::MaskedThenRemoved:
                return "masked_then_removed";
            case Detach::RepeatedCasts:
                return "repeated_casts";
            case Detach::RemovedBeforeFirstCull:
                return "removed_before_first_cull";
            case Detach::WeatherWithSkyOff:
                return "weather_with_sky_off";
            case Detach::WorldChange:
                return "world_change";
        }
        return "unknown";
    }

    /// One particle leaves x -40 at 20 units a second.
    ParticleEffect makeCastEffect(osg::Program& material)
    {
        auto effect = makeParticleEffect(material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->getDefaultParticleTemplate().setLifeTime(1.6);
        auto* particle = effect.mParticles->createParticle(nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        return effect;
    }

    std::size_t particleViews(GpuScene& scene, unsigned int frame)
    {
        std::size_t count = 0;
        for (const auto& sealed : GpuSceneVkFixture::sealed(scene, frame))
            count += sealed != nullptr ? sealed->mParticleViews.size() : 0;
        return count;
    }

    struct MWRenderGpuSceneVkTails : ::testing::TestWithParam<Detach>
    {
    };

    TEST_P(MWRenderGpuSceneVkTails, retires_detached_systems)
    {
        Device& value = shared();
        if (value.mDevice == nullptr)
            GTEST_SKIP() << value.mError;
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::Group* root = scene.mScene->getNode();
        auto view = makeCullView(*root);
        unsigned int frame = 1;
        double time = 0.0;
        const auto render = [&](double step) {
            ++frame;
            time += step;
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        std::vector<osg::observer_ptr<NifOsg::ParticleSystem>> systems;
        const auto add = [&](GpuProducer producer) {
            auto effect = makeCastEffect(*material);
            scene.mScene->capture(*effect.mRoot, producer);
            root->addChild(effect.mRoot);
            systems.emplace_back(effect.mParticles);
            return effect;
        };
        const auto remove = [&](ParticleEffect& effect) {
            root->removeChild(effect.mRoot);
            effect = {};
        };
        const auto hazards = syncHazards(*value.mInstance);
        switch (GetParam())
        {
            case Detach::MaskedThenRemoved:
            {
                // Finished actor effects: masked one frame, then removed.
                auto effect = add(GpuProducer::Animation);
                cullFrame(*root, *view, frame, time);
                scene.mScene->discardFrame(frame);
                expectWorldAlpha(render(0.5), -30.f, 0.f, 0.25f);
                effect.mRoot->setNodeMask(0);
                render(0.5);
                remove(effect);
                const RenderedScene moving = render(0.5);
                expectWorldAlpha(moving, -10.f, 0.f, 0.25f);
                expectWorldAlpha(moving, -30.f, 0.f, 0.73f);
                expectWorldAlpha(render(0.5), -10.f, 0.f, 0.73f);
                break;
            }
            case Detach::RepeatedCasts:
            {
                cullFrame(*root, *view, frame, time);
                scene.mScene->discardFrame(frame);
                for (int cast = 0; cast < 5; ++cast)
                {
                    auto effect = add(GpuProducer::Animation);
                    render(0.25);
                    effect.mRoot->setNodeMask(0);
                    render(0.25);
                    remove(effect);
                }
                break;
            }
            case Detach::RemovedBeforeFirstCull:
            {
                // A script disables the reference before any cull.
                auto effect = add(GpuProducer::Object);
                remove(effect);
                cullFrame(*root, *view, frame, time);
                scene.mScene->discardFrame(frame);
                for (int i = 0; i < 3; ++i)
                {
                    expectWorldAlpha(render(0.25), -40.f, 0.f, 0.73f);
                    EXPECT_EQ(particleViews(*scene.mScene, frame), 0u);
                }
                break;
            }
            case Detach::WeatherWithSkyOff:
            {
                auto effect = makeCastEffect(*material);
                osg::ref_ptr<osg::Camera> camera = new osg::Camera;
                camera->setViewMatrix(osg::Matrixd::identity());
                effect.mProgram->addOperator(new WrapAroundOperator(camera, osg::Vec3f(200.f, 200.f, 200.f)));
                effect.mProgram->addOperator(new WeatherAlphaOperator(std::make_shared<float>(1.f), false));
                scene.mScene->capture(*effect.mRoot, GpuProducer::Sky);
                root->addChild(effect.mRoot);
                systems.emplace_back(effect.mParticles);
                cullFrame(*root, *view, frame, time);
                scene.mScene->discardFrame(frame);
                render(0.25);
                EXPECT_EQ(particleViews(*scene.mScene, frame), 1u);
                remove(effect);
                render(0.25);
                EXPECT_EQ(particleViews(*scene.mScene, frame), 1u);
                // Interiors mask the sky.
                scene.mScene->setSkyEnabled(false);
                render(0.25);
                EXPECT_EQ(particleViews(*scene.mScene, frame), 0u);
                break;
            }
            case Detach::WorldChange:
            {
                auto tail = add(GpuProducer::Effect);
                auto later = add(GpuProducer::Object);
                cullFrame(*root, *view, frame, time);
                scene.mScene->discardFrame(frame);
                render(0.25);
                remove(tail);
                render(0.25);
                EXPECT_EQ(particleViews(*scene.mScene, frame), 2u);
                // A door or teleport; walking never calls this.
                scene.mScene->clearParticleTails();
                remove(later);
                render(0.25);
                EXPECT_EQ(particleViews(*scene.mScene, frame), 0u);
                break;
            }
        }
        for (int i = 0; i < 8 + static_cast<int>(Vulkan::sFramesInFlight) * 3; ++i)
            render(0.25);
        EXPECT_EQ(particleViews(*scene.mScene, frame), 0u);
        for (const auto& system : systems)
            EXPECT_FALSE(system.valid());
        EXPECT_EQ(syncHazards(*value.mInstance), hazards);
    }

    INSTANTIATE_TEST_SUITE_P(Detached, MWRenderGpuSceneVkTails,
        ::testing::Values(Detach::MaskedThenRemoved, Detach::RepeatedCasts, Detach::RemovedBeforeFirstCull,
            Detach::WeatherWithSkyOff, Detach::WorldChange),
        detachName);

    TEST_F(MWRenderGpuSceneVk, counts_main_view_particles)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::Group* root = scene.mScene->getNode();
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        unsigned int frame = 1;
        double time = 0.0;
        const auto render = [&] {
            ++frame;
            time += 0.25;
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            return scene.mScene->state().mMainParticles;
        };
        // Weather keeps emitting; the cast emits nothing.
        auto weather = makeParticleEffect(*material);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setViewMatrix(osg::Matrixd::identity());
        weather.mProgram->addOperator(new WrapAroundOperator(camera, osg::Vec3f(200.f, 200.f, 200.f)));
        weather.mProgram->addOperator(new WeatherAlphaOperator(std::make_shared<float>(1.f), false));
        scene.mScene->capture(*weather.mRoot, GpuProducer::Sky);
        root->addChild(weather.mRoot);
        auto cast = makeCastEffect(*material);
        scene.mScene->capture(*cast.mRoot, GpuProducer::Animation);
        root->addChild(cast.mRoot);
        cullFrame(*root, *view, frame, time);
        scene.mScene->discardFrame(frame);

        GpuState::Particles counted = render();
        EXPECT_EQ(counted.mDrawn, 2u);
        EXPECT_EQ(counted.mWeather, 1u);
        EXPECT_EQ(counted.mTails, 0u);
        root->removeChild(cast.mRoot);
        cast = {};
        counted = render();
        EXPECT_EQ(counted.mDrawn, 2u);
        EXPECT_EQ(counted.mWeather, 1u);
        EXPECT_EQ(counted.mTails, 1u);
        // The cast's one particle lives 1.6 seconds.
        for (int i = 0; i < 8 + static_cast<int>(Vulkan::sFramesInFlight) * 3; ++i)
            counted = render();
        EXPECT_EQ(counted.mDrawn, 1u);
        EXPECT_EQ(counted.mWeather, 1u);
        EXPECT_EQ(counted.mTails, 0u);

        // Another camera's view leaves the count alone.
        auto other = makeCullView(*root);
        ++frame;
        cullFrame(*root, *view, frame, time);
        cullFrame(*root, *other, frame, time);
        scene.mScene->sealFrame(frame);
        counted = scene.mScene->state().mMainParticles;
        EXPECT_EQ(counted.mDrawn, 1u);
        EXPECT_EQ(counted.mWeather, 1u);
    }

    TEST(NifParticleLod, hides_nested_births)
    {
        osg::ref_ptr<osg::Program> material = new osg::Program;
        auto effect = makeParticleEffect(*material);
        osg::ref_ptr<osg::Group> held = new osg::Group;
        held->addChild(effect.mProgram);
        held->addChild(effect.mUpdater);
        held->addChild(effect.mDrawable);
        osg::ref_ptr<osg::LOD> inner = new osg::LOD;
        inner->addChild(held, 0.f, 0.f);
        osg::ref_ptr<osg::LOD> outer = new osg::LOD;
        outer->addChild(inner, 0.f, 1000.f);
        effect.mRoot->removeChildren(0, effect.mRoot->getNumChildren());
        effect.mRoot->addChild(outer);
        effect.mRoot->addChild(effect.mEmitter);
        auto view = makeCullView(*effect.mRoot);
        for (unsigned int frame = 1; frame <= 5; ++frame)
            cullFrame(*effect.mRoot, *view, frame, (frame - 1) * 0.25);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        inner->setRange(0, 0.f, 1000.f);
        for (unsigned int frame = 6; frame <= 9; ++frame)
            cullFrame(*effect.mRoot, *view, frame, (frame - 1) * 0.25);
        EXPECT_GT(effect.mParticles->numParticles(), 0);
    }

    TEST(NifParticleLod, hides_replaced_system)
    {
        osg::ref_ptr<osg::Program> material = new osg::Program;
        auto effect = makeParticleEffect(*material);
        osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->addChild(effect.mRoot, 0.f, 0.f);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(lod);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        auto replacement = makeParticleEffect(*material);
        replacement.mRoot->removeChild(replacement.mEmitter);
        root->addChild(replacement.mEmitter);
        lod->setChild(0, replacement.mRoot);
        for (unsigned int frame = 2; frame <= 6; ++frame)
            cullFrame(*root, *view, frame, (frame - 1) * 0.25);
        EXPECT_EQ(replacement.mParticles->numParticles(), 0);
        lod->setRange(0, 0.f, 1000.f);
        for (unsigned int frame = 7; frame <= 10; ++frame)
            cullFrame(*root, *view, frame, (frame - 1) * 0.25);
        EXPECT_GT(replacement.mParticles->numParticles(), 0);
    }

    TEST(NifParticleLod, preserves_frozen_lod)
    {
        osg::ref_ptr<osg::Program> material = new osg::Program;
        auto effect = makeParticleEffect(*material);
        effect.mParticles->setFrozen(true);
        osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->addChild(effect.mRoot, 0.f, 1000.f);
        auto view = makeCullView(*lod);
        cullFrame(*lod, *view, 1, 0.0);
        cullFrame(*lod, *view, 2, 0.5);
        lod->setRange(0, 0.f, 0.f);
        cullFrame(*lod, *view, 3, 1.0);
        lod->setRange(0, 0.f, 1000.f);
        cullFrame(*lod, *view, 4, 1.5);
        EXPECT_TRUE(effect.mParticles->isFrozen());
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        effect.mParticles->setFrozen(false);
        cullFrame(*lod, *view, 5, 2.0);
        EXPECT_GT(effect.mParticles->numParticles(), 0);
    }

    TEST(NifParticleLod, resumes_particle_program)
    {
        osg::ref_ptr<osg::Program> material = new osg::Program;
        auto effect = makeGravityEffect(*material);
        effect.mRoot->removeChild(effect.mProgram);
        osg::ref_ptr<NifOsg::ParticleProgram> program = new NifOsg::ParticleProgram;
        program->setParticleSystem(effect.mParticles);
        program->addOperator(effect.mProgram->getOperator(0));
        osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->addChild(program, 0.f, 1000.f);
        effect.mRoot->insertChild(1, lod);
        auto view = makeCullView(*effect.mRoot);
        cullFrame(*effect.mRoot, *view, 1, 0.0);
        cullFrame(*effect.mRoot, *view, 2, 0.1);
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getVelocity().y(), 4.f, 0.0001f);
        lod->setRange(0, 0.f, 0.f);
        cullFrame(*effect.mRoot, *view, 3, 0.2);
        cullFrame(*effect.mRoot, *view, 4, 0.3);
        lod->setRange(0, 0.f, 1000.f);
        cullFrame(*effect.mRoot, *view, 5, 0.4);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getVelocity().y(), 4.f, 0.0001f);
        cullFrame(*effect.mRoot, *view, 6, 0.5);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getVelocity().y(), 8.f, 0.0001f);
    }

    struct LodCase
    {
        // Candles hold the emitter outside the LOD, bubbles inside.
        bool mEmitterInside;
        bool mGpu;
        bool mSystemInside = true;
    };

    std::string lodName(const ::testing::TestParamInfo<LodCase>& info)
    {
        return std::string(info.param.mEmitterInside ? "inner_emitter" : "outer_emitter")
            + (info.param.mGpu ? "_gpu" : "_cpu") + (info.param.mSystemInside ? "" : "_emitter_only");
    }

    struct MWRenderGpuSceneVkLod : ::testing::TestWithParam<LodCase>
    {
    };

    std::vector<float> aliveX(NifOsg::ParticleSystem& particles)
    {
        std::vector<float> result;
        if (const auto& simulation = particles.getSimulation(); simulation != nullptr)
        {
            const SceneUtil::ParticleSnapshot snapshot = simulation->mReadback();
            std::vector<bool> free(snapshot.mStates.size());
            for (const std::uint32_t slot : snapshot.mFree)
                free[slot] = true;
            for (std::size_t i = 0; i < snapshot.mStates.size(); ++i)
                if (!free[i] && snapshot.mStates[i].mAngleAlive.w() > 0.f)
                    result.push_back(snapshot.mStates[i].mPositionAge.x());
            return result;
        }
        for (int i = 0; i < particles.numParticles(); ++i)
            if (particles.getParticle(i)->isAlive())
                result.push_back(particles.getParticle(i)->getPosition().x());
        return result;
    }

    TEST_P(MWRenderGpuSceneVkLod, resumes_lod_particles)
    {
        Device& value = shared();
        if (value.mDevice == nullptr)
            GTEST_SKIP() << value.mError;
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        // Four births a second, each living one second.
        auto effect = makeParticleEffect(*material);
        effect.mProgram = new NifOsg::ParticleProgram;
        effect.mProgram->setParticleSystem(effect.mParticles);
        effect.mParticles->setQuota(8);
        osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
        counter->setNumberOfParticlesPerSecondToCreate(4);
        effect.mEmitter->setCounter(counter);
        osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->setCenterMode(osg::LOD::USER_DEFINED_CENTER);
        lod->setCenter(osg::Vec3f());
        osg::ref_ptr<osg::Group> held = new osg::Group;
        lod->addChild(held, 0.f, 1000.f);
        effect.mRoot->removeChildren(0, effect.mRoot->getNumChildren());
        if (GetParam().mEmitterInside)
            held->addChild(effect.mEmitter);
        osg::Group* systemRoot = GetParam().mSystemInside ? held.get() : effect.mRoot.get();
        systemRoot->addChild(effect.mProgram);
        systemRoot->addChild(effect.mUpdater);
        systemRoot->addChild(effect.mDrawable);
        effect.mRoot->addChild(lod);
        if (!GetParam().mEmitterInside)
            effect.mRoot->addChild(effect.mEmitter);
        if (GetParam().mGpu)
            scene.mScene->capture(*effect.mRoot, GpuProducer::Object);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        unsigned int frame = 1;
        double time = 0.0;
        cullFrame(*root, *view, frame, time);
        scene.mScene->discardFrame(frame);
        const auto step = [&](double seconds) {
            ++frame;
            time += seconds;
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        for (int i = 0; i < 20; ++i)
            step(0.1);
        EXPECT_EQ(effect.mParticles->getSimulation() != nullptr, GetParam().mGpu);
        const std::size_t steady = aliveX(*effect.mParticles).size();
        EXPECT_GE(steady, 3u);
        EXPECT_LE(steady, 5u);
        // Out of range for three seconds.
        lod->setRange(0, 0.f, 0.f);
        for (int i = 0; i < 6; ++i)
            step(0.5);
        lod->setRange(0, 0.f, 1000.f);
        for (int i = 0; i < 15; ++i)
        {
            step(0.1);
            SCOPED_TRACE("frame " + std::to_string(i) + " after re-entry");
            const std::vector<float> xs = aliveX(*effect.mParticles);
            // No backlog bursts; nothing travels past one life and step.
            EXPECT_LE(xs.size(), 5u);
            for (const float x : xs)
            {
                EXPECT_GE(x, -40.5f);
                EXPECT_LE(x, -17.5f);
            }
        }
        // Births resume at their own rate.
        EXPECT_GE(aliveX(*effect.mParticles).size(), 3u);
    }

    INSTANTIATE_TEST_SUITE_P(Hidden, MWRenderGpuSceneVkLod,
        ::testing::Values(LodCase{ false, true }, LodCase{ true, true }, LodCase{ false, false },
            LodCase{ true, false }, LodCase{ true, true, false }, LodCase{ true, false, false }),
        lodName);

    TEST_F(MWRenderGpuSceneVk, preserves_particle_parent_traversal)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->setCullingActive(true);
        auto* particle = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        particle->setVelocity(osg::Vec3f(200.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        EXPECT_TRUE(effect.mDrawable->isCullingActive());
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_FALSE(effect.mParticles->getCullingActive());
        EXPECT_FALSE(effect.mDrawable->isCullingActive());
        expectWorldAlpha(renderScene(value, scene, *view, 2, 0), 60.f, 0.f, 0.25f);
        view->setProjectionMatrixAsOrtho(-20.f, 20.f, -20.f, 20.f, -100.f, 100.f);
        view->setViewMatrix(osg::Matrixd::translate(-160.f, 0.f, 0.f));
        cullFrame(*root, *view, 3, 1.0);
        scene.mScene->sealFrame(3);
        expectWorldAlpha(renderScene(value, scene, *view, 3, 1), 0.f, 0.f, 0.25f);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        osg::ref_ptr<NifOsg::ParticleSystem> cloned
            = new NifOsg::ParticleSystem(*effect.mParticles, osg::CopyOp::SHALLOW_COPY);
        EXPECT_TRUE(cloned->getCullingActive());
        ASSERT_EQ(cloned->numParticles(), 1);
        EXPECT_NEAR(cloned->getParticle(0)->getPosition().x(), 160.f, 0.0001f);
        scene.mScene->setEnabled(false);
        EXPECT_TRUE(effect.mParticles->getCullingActive());
        EXPECT_TRUE(effect.mDrawable->isCullingActive());
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), 160.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, reattaches_particle_tail_once)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const EffectFrames render(value, scene, *effect.mRoot);
        expectWorldAlpha(render(2, 0.5), -30.f, 0.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        render.mRoot->removeChild(effect.mRoot);
        expectWorldAlpha(render(3, 1.0), -20.f, 0.f, 0.25f);
        render.mRoot->addChild(effect.mRoot);
        cullFrame(*render.mRoot, *render.mView, 4, 1.5);
        scene.mScene->sealFrame(4);
        const auto frames = GpuSceneVkFixture::sealed(*scene.mScene, 4);
        ASSERT_FALSE(frames.empty());
        ASSERT_NE(frames.front(), nullptr);
        EXPECT_EQ(frames.front()->mParticleViews.size(), 1u);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 4).size(), 1u);
        const auto restored = renderScene(value, scene, *render.mView, 4, 0);
        expectWorldAlpha(restored, -10.f, 0.f, 0.25f);
        expectWorldAlpha(restored, -30.f, 0.f, 0.25f);
        EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
    }

    TEST_F(MWRenderGpuSceneVk, draws_particles_in_every_view)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        const std::array views{ makeCullView(*root), makeCullView(*root) };
        views[1]->setViewMatrix(osg::Matrixd::translate(-40.f, 0.f, 0.f));
        cullFrame(*root, *views[0], 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time, std::size_t shown) {
            for (const auto& view : views)
                cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *views[shown], frame, frame % Vulkan::sFramesInFlight);
        };
        {
            SCOPED_TRACE("attached, first view");
            expectWorldAlpha(render(2, 0.5, 0), -30.f, 0.f, 0.25f);
        }
        {
            SCOPED_TRACE("attached, second view");
            expectWorldAlpha(render(3, 1.0, 1), -60.f, 0.f, 0.25f);
        }
        // A detached tail draws in both views too.
        root->removeChild(effect.mRoot);
        {
            SCOPED_TRACE("detached, second view");
            expectWorldAlpha(render(4, 1.5, 1), -50.f, 0.f, 0.25f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_birth_after_feedback)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        renderScene(value, scene, *view, 2, 0);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        effect.mEmitter->setEnabled(true);
        cullFrame(*root, *view, 3, 1.0);
        scene.mScene->sealFrame(3);
        root->removeChild(effect.mRoot);
        expectWorldAlpha(renderScene(value, scene, *view, 3, 0), -30.f, 0.f, 0.25f);
        cullFrame(*root, *view, 4, 1.5);
        scene.mScene->sealFrame(4);
        EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
        expectWorldAlpha(renderScene(value, scene, *view, 4, 1), -20.f, 0.f, 0.25f);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
    }

    TEST_F(MWRenderGpuSceneVk, discards_unsubmitted_particle_bounds)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        expectWorldAlpha(renderScene(value, scene, *view, 2, 0), -30.f, 0.f, 0.25f);
        root->removeChild(effect.mRoot);
        cullFrame(*root, *view, 3, 1.5);
        scene.mScene->discardFrame(3);
        cullFrame(*root, *view, 4, 1.75);
        scene.mScene->sealFrame(4);
        const auto submitted = value.mRing->submitted();
        value.mRing->begin(0);
        scene.mScene->recordFrame(4, 0);
        scene.mScene->discardParticles();
        scene.mScene->discardFrame(4);
        EXPECT_EQ(value.mRing->submitted(), submitted);
        value.mRing->begin(0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        cullFrame(*root, *view, 5, 2.0);
        scene.mScene->sealFrame(5);
        value.mRing->begin(0);
        scene.mScene->recordFrame(5, 0);
        scene.mScene->discardParticles();
        scene.mScene->discardFrame(5);
        cullFrame(*root, *view, 6, 2.25);
        scene.mScene->discardFrame(6);
        EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        value.mRing->begin(0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
    }

    void checkParticleViews(Device& value, bool forceCpu)
    {
        Scene scene(value);
        scene.mScene->setTextureBudget(8);
        GpuSceneVkFixture::resolveTextures(*scene.mScene, 0);
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        if (forceCpu)
            backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        constexpr unsigned int quota = 2000;
        constexpr std::size_t limit = std::size_t{ 1024 } * 1024;
        effect.mParticles->setQuota(quota);
        effect.mEmitter->setEnabled(false);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-20.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f());
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        std::array<osg::ref_ptr<osgUtil::SceneView>, 2> views{ makeCullView(*root), makeCullView(*root) };
        views[1]->setViewMatrix(osg::Matrixd::translate(-40.f, 0.f, 0.f));
        cullFrame(*root, *views[0], 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *views[0], 2, 0.0);
        scene.mScene->sealFrame(2);
        if (forceCpu)
        {
            EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effect.mParticles->numParticles(), 1);
        }
        else
        {
            EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effect.mParticles->numParticles(), 0);
        }
        expectWorldAlpha(renderScene(value, scene, *views[0], 2, 0), -20.f, 0.f, 0.25f);

        for (unsigned int frame : { 3u, 4u })
        {
            SCOPED_TRACE(frame);
            for (const auto& view : views)
                cullFrame(*root, *view, frame, 0.0);
            scene.mScene->sealFrame(frame);
            {
                const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, frame);
                ASSERT_EQ(sealed.size(), 2u);
                ASSERT_NE(sealed.front(), nullptr);
                EXPECT_EQ(sealed[0], sealed[1]);
                EXPECT_EQ(sealed.front()->mRanges.size(), 2u);
                if (forceCpu)
                {
                    EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
                    EXPECT_EQ(effect.mParticles->numParticles(), 1);
                    EXPECT_TRUE(sealed.front()->mParticleViews.empty());
                    EXPECT_EQ(sealed.front()->mParticleCount, 2u);
                    const std::size_t vertexBytes = sealed.front()->mVertices.size()
                        + static_cast<std::size_t>(sealed.front()->mParticleCount) * 4
                            * sizeof(SceneUtil::PackedVertex);
                    const std::size_t indexBytes = (sealed.front()->mIndices.size()
                                                       + static_cast<std::size_t>(sealed.front()->mParticleCount) * 6)
                        * sizeof(std::uint32_t);
                    EXPECT_LT(vertexBytes, limit);
                    EXPECT_LT(indexBytes, limit);
                }
            }
            const std::size_t selected = frame - 3;
            const auto rendered = renderScene(value, scene, *views[selected], frame, frame % Vulkan::sFramesInFlight);
            expectWorldAlpha(rendered, selected == 0 ? -20.f : -60.f, 0.f, 0.25f);
            expectWorldAlpha(rendered, 60.f, 0.f, 0.73f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, cpu_particles_fit_views)
    {
        Device& value = shared();
        checkParticleViews(value, true);
    }

    TEST_F(MWRenderGpuSceneVk, particles_fit_two_views)
    {
        Device& value = shared();
        checkParticleViews(value, false);
    }

    TEST_F(MWRenderGpuSceneVk, limits_particle_view_order)
    {
        Device& value = shared();
        const auto& caps = value.mDevice->caps();
        if (!caps.mLayerAtomics || !caps.mPixelInterlock || (!caps.mPostDepthCoverage && !caps.mSampleRateShading))
            GTEST_SKIP() << "Particle layers need sample coverage";
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        device.mParticleViews.mHost = true;
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        osg::Group* root = scene.mScene->getNode();
        constexpr std::array<float, 3> depths{ 30.f, 10.f, 20.f };
        constexpr std::array<unsigned int, 3> original{ 0, 1, 2 };
        std::array<ParticleEffect, 5> effects;
        for (std::size_t index = 0; index < effects.size(); ++index)
        {
            auto& effect = effects[index];
            effect = makeParticleEffect(*material);
            effect.mEmitter->setEnabled(false);
            effect.mParticles->setQuota(3);
            for (const float depth : depths)
            {
                auto* particle = effect.mParticles->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(osg::Vec3f(static_cast<float>(index * 10), 0.f, -depth));
                particle->setVelocity(osg::Vec3f());
            }
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.0, visitor);
            osg::StateSet* state = effect.mParticles->getOrCreateStateSet();
            state->setAttributeAndModes(new osg::BlendFunc(index == 3 ? GL_ONE : GL_SRC_ALPHA,
                                            index == 2 || index == 3 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA),
                osg::StateAttribute::ON);
            state->setMode(GL_BLEND,
                (index == 1 ? osg::StateAttribute::OFF : osg::StateAttribute::ON) | osg::StateAttribute::OVERRIDE);
            state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB,
                (index == 4 ? osg::StateAttribute::ON : osg::StateAttribute::OFF) | osg::StateAttribute::OVERRIDE);
            state->setRenderBinDetails(MWRender::RenderBin_DepthSorted, "DepthSortedBin");
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        }
        const std::array<osg::ref_ptr<osgUtil::SceneView>, 4> views{ makeCullView(*root), makeCullView(*root),
            makeCullView(*root), makeCullView(*root) };
        views[1]->getCamera()->setName("ReflectionCamera");
        views[1]->setViewMatrix(osg::Matrixd::scale(1.0, 1.0, -1.0) * osg::Matrixd::translate(0.0, 0.0, -50.0));
        views[2]->getCamera()->setName("ShadowCamera");
        views[2]->getCamera()->setUserValue("clockworkShadowMap", 0);
        views[2]->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -5.0));
        views[3]->setViewMatrix(osg::Matrixd::translate(0.0, 0.0, -10.0));
        cullFrame(*root, *views[0], 1, 0.0);
        scene.mScene->discardFrame(1);
        struct Case
        {
            bool mLayers;
            std::size_t mMain;
            VkSampleCountFlagBits mSamples;
        };
        const std::array<Case, 8> cases{ { { true, 0, VK_SAMPLE_COUNT_1_BIT }, { true, 0, VK_SAMPLE_COUNT_1_BIT },
            { false, 0, VK_SAMPLE_COUNT_1_BIT }, { true, 0, VK_SAMPLE_COUNT_2_BIT }, { true, 0, VK_SAMPLE_COUNT_4_BIT },
            { true, 0, VK_SAMPLE_COUNT_8_BIT }, { true, 3, VK_SAMPLE_COUNT_1_BIT },
            { false, 3, VK_SAMPLE_COUNT_1_BIT } } };
        for (std::size_t step = 0; step < cases.size(); ++step)
        {
            SCOPED_TRACE(step);
            const Case& test = cases[step];
            if ((caps.mSampleCounts & test.mSamples) == 0)
                continue;
            const unsigned int frame = static_cast<unsigned int>(step + 2);
            scene.mScene->setPrepassCamera(views[test.mMain]->getCamera());
            for (const auto& view : views)
                cullFrame(*root, *view, frame, 0.0);
            scene.mScene->sealFrame(frame);
            const auto frames = GpuSceneVkFixture::sealed(*scene.mScene, frame);
            ASSERT_EQ(frames.size(), views.size());
            ASSERT_NE(frames.front(), nullptr);
            const auto& sealed = *frames.front();
            ASSERT_EQ(sealed.mParticleViews.size(), views.size() * effects.size());
            for (const auto& captured : frames)
                EXPECT_EQ(captured, frames.front());
            for (const auto& effect : effects)
                ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
            const std::size_t slot = frame % Vulkan::sFramesInFlight;
            value.mRing->begin(slot);
            scene.mScene->setLayers(test.mLayers, 16, 16, test.mSamples);
            scene.mScene->recordFrame(frame, slot);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            const auto uploaded
                = mapArena<SceneUtil::ParticleView>(value, device.mParticleViews, 0, sealed.mParticleViews.size());
            const auto quads = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, sealed.mParticleCount);
            std::array<std::array<bool, 5>, 4> seen{};
            std::uint32_t end = 0;
            for (std::size_t index = 0; index < sealed.mParticleViews.size(); ++index)
            {
                SCOPED_TRACE(index);
                const auto& render = sealed.mParticleViews[index];
                const auto effect = std::find_if(effects.begin(), effects.end(), [&](const ParticleEffect& entry) {
                    return entry.mParticles->getSimulation() == render.mStorage->mSimulation;
                });
                ASSERT_NE(effect, effects.end());
                const auto view = std::find_if(views.begin(), views.end(),
                    [&](const auto& entry) { return osg::Matrixf(entry->getViewMatrix()) == render.mView.mModelView; });
                ASSERT_NE(view, views.end());
                const std::size_t effectIndex = effect - effects.begin();
                const std::size_t viewIndex = view - views.begin();
                EXPECT_FALSE(seen[viewIndex][effectIndex]);
                seen[viewIndex][effectIndex] = true;
                // Front particles blend in the simulation's order.
                EXPECT_EQ(uploaded[index].mNearFirst, 0u);
                EXPECT_EQ(render.mView.mNearFirst, 0u);
                ASSERT_EQ(render.mFirst, end);
                const auto capacity = render.mStorage->mSimulation->getCapacity();
                ASSERT_GE(capacity, depths.size());
                end += (capacity + render.mView.mDetail - 1) / render.mView.mDetail;
                ASSERT_LE(end, quads.size());
                for (std::size_t rank = 0; rank < original.size(); ++rank)
                    EXPECT_EQ(quads[render.mFirst + rank].mPosition,
                        osg::Vec3f(static_cast<float>(effectIndex * 10), 0.f, -depths[original[rank]]));
            }
            EXPECT_EQ(end, sealed.mParticleCount);
            for (const auto& captured : seen)
                EXPECT_TRUE(std::all_of(captured.begin(), captured.end(), [](bool present) { return present; }));
        }
    }

    TEST_F(MWRenderGpuSceneVk, resets_built_particle_sources)
    {
        Device& value = shared();
        const auto placeholder = [](const osg::Geometry& geometry) {
            const auto& vertices = static_cast<const osg::Vec3Array&>(*geometry.getVertexArray());
            return vertices.size() == 4 && vertices[0] == osg::Vec3f(-0.5f, -0.5f, 0.f)
                && vertices[2] == osg::Vec3f(0.5f, 0.5f, 0.f);
        };
        for (bool cpu : { false, true })
        {
            SCOPED_TRACE(cpu ? "CPU-built quads" : "GPU quads");
            Scene scene(value);
            if (cpu)
                GpuSceneVkFixture::setParticleSupported(*scene.mScene, false);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeParticleEffect(*material);
            effect.mEmitter->setEnabled(false);
            auto* initial = effect.mParticles->createParticle(nullptr);
            ASSERT_NE(initial, nullptr);
            initial->setPosition(osg::Vec3f(-20.f, 0.f, 0.f));
            initial->setVelocity(osg::Vec3f());
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.0, visitor);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            auto view = makeCullView(*root);
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            cullFrame(*root, *view, 2, 0.0);
            scene.mScene->sealFrame(2);
            EXPECT_EQ(effect.mParticles->getSimulation() == nullptr, cpu);
            renderScene(value, scene, *view, 2, 0);
            const osg::ref_ptr<const osg::Geometry> source
                = GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles).mDraw.mGeometry;
            ASSERT_NE(source, nullptr);
            EXPECT_NE(placeholder(*source), cpu);
            const unsigned int written = source->getVertexArray()->getModifiedCount();
            cullFrame(*root, *view, 3, 0.0);
            EXPECT_TRUE(placeholder(*source));
            if (cpu)
                EXPECT_GT(source->getVertexArray()->getModifiedCount(), written);
            else
                EXPECT_EQ(source->getVertexArray()->getModifiedCount(), written);
            scene.mScene->sealFrame(3);
            renderScene(value, scene, *view, 3, 1);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_cpu_particle_normals)
    {
        Device& value = shared();
        Scene scene(value);
        GpuSceneVkFixture::setParticleSupported(*scene.mScene, false);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        // NIF normals match the placeholder's, hiding the overwrite.
        const osg::ref_ptr<NifOsg::ParticleSystem> nif = makeParticles(*material, 0.25f, 4.f);
        osg::ref_ptr<SceneUtil::ParticleSystem> particles = new SceneUtil::ParticleSystem(4);
        particles->setCullingActive(false);
        particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        particles->setUseVertexArray(false);
        particles->setUseShaders(false);
        particles->setDoublePassRendering(false);
        particles->setDefaultParticleTemplate(nif->getDefaultParticleTemplate());
        particles->setStateSet(nif->getStateSet());
        osgParticle::Particle* particle = particles->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(-20.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        particles->update(0.0, visitor);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Geode> drawable = new osg::Geode;
        drawable->addDrawable(particles);
        osg::ref_ptr<osg::Group> node = new osg::Group;
        node->addChild(updater);
        node->addChild(drawable);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(node);
        scene.mScene->capture(*node, GpuProducer::Animation);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        for (unsigned int frame = 2; frame <= 3; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame, 0.0);
            scene.mScene->sealFrame(frame);
            EXPECT_EQ(particles->getSimulation(), nullptr);
            const osg::ref_ptr<const osg::Geometry> source
                = GpuSceneVkFixture::particleEntry(*scene.mScene, *particles).mDraw.mGeometry;
            ASSERT_NE(source, nullptr);
            const auto& normals = static_cast<const osg::Vec3Array&>(*source->getNormalArray());
            ASSERT_EQ(normals.size(), 1u);
            EXPECT_EQ(normals[0].x(), 0.f);
            EXPECT_EQ(normals[0].y(), 0.f);
            EXPECT_EQ(normals[0].z(), 1.f);
            renderScene(value, scene, *view, frame, frame - 2);
        }
    }

    TEST_F(MWRenderGpuSceneVk, limits_resident_particle_storage)
    {
        Device& value = shared();
        Scene scene(value);
        scene.mScene->setTextureBudget(8);
        GpuSceneVkFixture::resolveTextures(*scene.mScene, 0);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        std::array<ParticleEffect, 2> effects{ makeParticleEffect(*material), makeParticleEffect(*material) };
        constexpr unsigned int quota = 2000;
        osg::Group* root = scene.mScene->getNode();
        for (std::size_t i = 0; i < effects.size(); ++i)
        {
            auto& effect = effects[i];
            effect.mParticles->setQuota(quota);
            effect.mEmitter->setEnabled(false);
            effect.mParticles->createParticle(nullptr)->setPosition(osg::Vec3f(i == 0 ? -20.f : 20.f, 0.f, 0.f));
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.0, visitor);
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        }
        const auto before = GpuSceneVkFixture::device(*scene.mScene).reservedBytes();
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        const unsigned int admitted
            = (effects[0].mParticles->getSimulation() != nullptr) + (effects[1].mParticles->getSimulation() != nullptr);
        EXPECT_EQ(admitted, 1u);
        EXPECT_GE(GpuSceneVkFixture::device(*scene.mScene).reservedBytes(),
            before + quota * sizeof(SceneUtil::ParticleState));
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.0);
        scene.mScene->sealFrame(2);
        const auto rendered = renderScene(value, scene, *view, 2, 0);
        expectWorldAlpha(rendered, -20.f, 0.f, 0.25f);
        expectWorldAlpha(rendered, 20.f, 0.f, 0.25f);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_nif_cull_freeze)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->setFreezeOnCull(true);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(10.f, 0.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::ref_ptr<osg::Switch> branch = new osg::Switch;
        effect.mRoot->removeChild(effect.mDrawable);
        branch->addChild(effect.mDrawable, true);
        effect.mRoot->addChild(branch);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
            EXPECT_EQ(effect.mParticles->numParticles(), 1);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        expectWorldAlpha(render(2, 1.0), -30.f, 0.f, 0.25f);
        branch->setAllChildrenOff();
        for (unsigned int frame = 3; frame != 7; ++frame)
            render(frame, frame - 1.0);
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -10.f, 0.0001f);
        branch->setAllChildrenOn();
        expectWorldAlpha(render(7, 6.0), -10.f, 0.f, 0.25f);
        expectWorldAlpha(render(8, 7.0), 0.f, 0.f, 0.25f);
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_particle_cull_clocks)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeGravityEffect(*material);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        const std::array<osg::ref_ptr<osgUtil::SceneView>, 3> views{ makeCullView(*root), makeCullView(*root),
            makeCullView(*root) };
        views[0]->getCamera()->setName("ShadowCamera");
        scene.mScene->setPrepassCamera(views[2]->getCamera());
        cullFrame(*root, *views[1], 1, 0.0);
        scene.mScene->discardFrame(1);
        for (const auto& view : views)
            cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        expectWorldAlpha(renderScene(value, scene, *views[2], 2, 0), -40.f, 10.f, 0.25f);
        ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
        const auto check = [&](float position, float velocity, float age) {
            const auto statesSnapshot = effect.mParticles->getSimulation()->mReadback();
            const auto& states = statesSnapshot.mStates;
            ASSERT_EQ(states.size(), 1u);
            EXPECT_TRUE(statesSnapshot.mFree.empty());
            EXPECT_EQ(effect.mParticles->getSimulation()->getCapacity(), 2u);
            EXPECT_NEAR(states[0].mPositionAge.y(), position, 0.0001f);
            EXPECT_NEAR(states[0].mVelocityLife.y(), velocity, 0.0001f);
            EXPECT_NEAR(states[0].mPositionAge.w(), age, 0.0001f);
        };
        check(10.f, 20.f, 0.5f);

        cullFrame(*root, *views[1], 3, 1.0);
        scene.mScene->discardFrame(3);
        root->removeChild(effect.mRoot);
        cullFrame(*root, *views[0], 3, 1.0);
        cullFrame(*root, *views[2], 3, 1.0);
        scene.mScene->sealFrame(3);
        expectWorldAlpha(renderScene(value, scene, *views[2], 3, 1), -40.f, 30.f, 0.25f);
        check(30.f, 40.f, 1.f);

        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        scene.mScene->discardFrame(3);
        cullFrame(*root, *views[2], 3, 1.0);
        scene.mScene->sealFrame(3);
        const auto frames = GpuSceneVkFixture::sealed(*scene.mScene, 3);
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_EQ(frames.front()->mParticleViews.size(), 1u);
        EXPECT_EQ(GpuSceneVkFixture::viewDynamics(*scene.mScene, 3, views[2]->getCamera()).size(), 1u);
        expectWorldAlpha(renderScene(value, scene, *views[2], 3, 0), -40.f, 30.f, 0.25f);
        check(30.f, 40.f, 1.f);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_particle_cull_pose)
    {
        Device& value = shared();

        class ScaledView : public osg::NodeCallback
        {
        public:
            void operator()(osg::Node* node, osg::NodeVisitor* visitor) override
            {
                auto& cull = *visitor->asCullVisitor();
                osg::ref_ptr<osg::RefMatrix> matrix = new osg::RefMatrix(*cull.getModelViewMatrix());
                matrix->postMult(osg::Matrixd::scale(2.0, 1.0, 1.0));
                cull.pushModelViewMatrix(matrix, osg::Transform::ABSOLUTE_RF);
                traverse(node, visitor);
                cull.popModelViewMatrix();
            }
        };

        for (bool scaled : { false, true })
            for (bool first : { false, true })
            {
                SCOPED_TRACE(scaled ? "first-person projection" : "world projection");
                SCOPED_TRACE(first ? "sentinel first" : "sentinel last");
                Scene scene(value);
                auto material = makeParticleProgram(scene);
                ASSERT_NE(material, nullptr);
                auto effect = makeParticleEffect(*material);
                if (scaled)
                    effect.mRoot->setCullCallback(new ScaledView);
                osg::ref_ptr<SceneUtil::LightManager> root = new SceneUtil::LightManager;
                root->setLightingMask(0);
                scene.mScene->setLightManager(root);
                osg::Group* sentinel = scene.mScene->getNode();
                root->addChild(effect.mRoot);
                root->insertChild(first ? 0 : 1, sentinel);
                auto part = std::make_unique<PartHolder>(effect.mRoot, VFS::Path::NormalizedView{});
                scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
                auto view = makeCullView(*root);
                scene.mScene->setPrepassCamera(view->getCamera());
                const auto render = [&](unsigned int frame, double time) {
                    cullFrame(*root, *view, frame, time);
                    scene.mScene->sealFrame(frame);
                    return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
                };
                render(1, 0.0);
                const float scale = scaled ? 2.f : 1.f;
                expectWorldAlpha(render(2, 0.5), -30.f * scale, 0.f, 0.25f);
                part.reset();
                expectWorldAlpha(render(3, 0.75), -25.f * scale, 0.f, 0.25f);
                expectWorldAlpha(render(4, 1.0), -20.f * scale, 0.f, 0.25f);
                expectWorldAlpha(render(5, 1.75), -20.f * scale, 0.f, 0.73f);
            }
    }

    TEST_F(MWRenderGpuSceneVk, retains_particle_root_transforms)
    {
        Device& value = shared();
        for (bool absolute : { false, true })
        {
            SCOPED_TRACE(absolute ? "absolute drawable" : "relative drawable");
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeParticleEffect(*material);
            effect.mParticles->setNodeMask(Mask_ParticleSystem);
            effect.mEmitter->setEnabled(false);
            auto* particle = effect.mParticles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
            particle->setVelocity(osg::Vec3f());
            osg::NodeVisitor visitor;
            effect.mParticles->update(0.0, visitor);
            osg::ref_ptr<osg::MatrixTransform> local = new osg::MatrixTransform;
            local->setMatrix(osg::Matrixd::translate(20.f, absolute ? -15.f : 0.f, 0.f));
            if (absolute)
                local->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
            effect.mRoot->removeChild(effect.mDrawable);
            local->addChild(effect.mDrawable);
            effect.mRoot->addChild(local);
            osg::ref_ptr<SceneUtil::LightManager> root = new SceneUtil::LightManager;
            root->setLightingMask(0);
            osg::Group* sentinel = scene.mScene->addRoot(root);
            root->addChild(sentinel);
            osg::ref_ptr<osg::Group> unrelated = new osg::Group;
            unrelated->addChild(effect.mRoot);
            root->addChild(effect.mRoot);
            osg::ref_ptr<osg::MatrixTransform> first = new osg::MatrixTransform;
            first->setMatrix(osg::Matrixd::translate(0.f, 10.f, 0.f));
            first->addChild(root);
            osg::ref_ptr<osg::MatrixTransform> second = new osg::MatrixTransform;
            second->addChild(root);
            const auto rootId = scene.mScene->rootOf(*sentinel);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation, ~0u, rootId);
            effect.mDrawable->setNodeMask(0);
            auto view = makeCullView(*second);
            scene.mScene->setPrepassCamera(view->getCamera());
            cullFrame(*second, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            const osg::Matrixd previous = GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles).mWorld;
            first->setMatrix(osg::Matrixd::translate(0.f, 30.f, 0.f));
            view->setCullMask(~Mask_ParticleSystem);
            cullFrame(*second, *view, 1, 0.0);
            EXPECT_EQ(GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles).mWorld, previous);
            scene.mScene->discardFrame(1);
            view->setCullMask(~0u);
            cullFrame(*second, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            ASSERT_EQ(effect.mParticles->getSimulation(), nullptr);
            effect.mDrawable->setNodeMask(~0u);
            root->removeChild(effect.mRoot);
            cullFrame(*second, *view, 1, 0.0);
            scene.mScene->sealFrame(1);
            const auto image = renderScene(value, scene, *view, 1, 0);
            expectWorldAlpha(image, -20.f, absolute ? -15.f : 30.f, 0.25f);
            expectWorldAlpha(image, -20.f, absolute ? 30.f : 10.f, 0.73f);
            ASSERT_NE(effect.mParticles->getSimulation(), nullptr);
            const auto statesSnapshot = effect.mParticles->getSimulation()->mReadback();
            const auto& states = statesSnapshot.mStates;
            ASSERT_EQ(states.size(), 1u);
            EXPECT_TRUE(statesSnapshot.mFree.empty());
            EXPECT_EQ(effect.mParticles->getSimulation()->getCapacity(), 2u);
            EXPECT_NEAR(states[0].mPositionAge.x(), -40.f, 0.0001f);
            EXPECT_NEAR(states[0].mPositionAge.w(), 0.f, 0.0001f);
            scene.mScene->releaseRoot(*sentinel);
        }
    }

    TEST_F(MWRenderGpuSceneVk, reuses_particle_root_frame)
    {
        checkReleasedParticleRoot(shared(), true);
    }

    TEST_F(MWRenderGpuSceneVk, grows_recorded_particle_tasks)
    {
        Device& value = shared();
        using States = std::vector<SceneUtil::ParticleState>;
        const auto run = [&](bool together, std::array<States, 2>& result) {
            SCOPED_TRACE(together);
            Scene scene(value);
            auto& device = GpuSceneVkFixture::device(*scene.mScene);
            ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
            const auto material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto particles = makeParticles(*material, 0.25f, 1.f);
            particles->setQuota(1);
            auto* particle = particles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(5.f, 0.f, 0.f));
            particle->setVelocity(osg::Vec3f(2.f, 0.f, 0.f));
            const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *particles);
            ASSERT_NE(storage, nullptr);
            osg::NodeVisitor visitor;
            particles->update(0.25, visitor);
            GpuScene::ParticleReadback first;
            first.mCommands.push_back({ storage, particles->sealSimulation() });
            value.mRing->begin(0);
            scene.mScene->recordParticles(first);
            const auto before = value.mRing->submitted();
            const VkBuffer oldBuffer = device.mParticleSteps.mBuffer;
            const VkDeviceAddress oldAddress = device.mParticleSteps.mAddress;
            const VkDeviceSize oldCapacity = device.mParticleSteps.mCapacity;
            ASSERT_NE(oldBuffer, VK_NULL_HANDLE);
            ASSERT_NE(oldAddress, 0u);
            ASSERT_GT(oldCapacity, 0u);
            if (!together)
            {
                scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
                value.mRing->waitAll();
                value.mRing->begin(0);
            }
            particles->update(0.5, visitor);
            const std::size_t extra = oldCapacity / sizeof(SceneUtil::ParticleStep) + 1;
            for (std::size_t i = 0; i < extra; ++i)
                particles->update(0.0, visitor);
            GpuScene::ParticleReadback second;
            second.mCommands.push_back({ storage, particles->sealSimulation() });
            ASSERT_GT((extra + 1) * sizeof(SceneUtil::ParticleStep), oldCapacity);
            scene.mScene->recordParticles(second);
            EXPECT_NE(device.mParticleSteps.mBuffer, oldBuffer);
            EXPECT_NE(device.mParticleSteps.mAddress, oldAddress);
            EXPECT_GT(device.mParticleSteps.mCapacity, oldCapacity);
            EXPECT_EQ(value.mRing->submitted(), before + (together ? 0 : 1));
            EXPECT_EQ(storage->mExecuted, together ? 0u : 1u);
            EXPECT_EQ(storage->mRecorded, extra + 2);
            EXPECT_EQ(device.mParticlePending.size(), 1u);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(first);
            scene.mScene->finishParticles(second);
            ASSERT_EQ(first.mSnapshots.size(), 1u);
            ASSERT_EQ(second.mSnapshots.size(), 1u);
            result[0] = first.mSnapshots[0].mParticles.mStates;
            result[1] = second.mSnapshots[0].mParticles.mStates;
            particles->discardSimulation();
        };
        std::array<States, 2> reference;
        std::array<States, 2> combined;
        run(false, reference);
        ASSERT_EQ(reference[0].size(), 1u);
        ASSERT_EQ(reference[1].size(), 1u);
        EXPECT_FLOAT_EQ(reference[0][0].mPositionAge.x(), 5.5f);
        EXPECT_FLOAT_EQ(reference[0][0].mPositionAge.w(), 0.25f);
        EXPECT_FLOAT_EQ(reference[1][0].mPositionAge.x(), 6.5f);
        EXPECT_FLOAT_EQ(reference[1][0].mPositionAge.w(), 0.75f);
        run(true, combined);
        for (std::size_t i = 0; i < reference.size(); ++i)
        {
            ASSERT_EQ(combined[i].size(), reference[i].size());
            EXPECT_EQ(std::memcmp(combined[i].data(), reference[i].data(),
                          reference[i].size() * sizeof(SceneUtil::ParticleState)),
                0);
        }
    }
    TEST_F(MWRenderGpuSceneVk, batches_particle_simulation)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        unsigned int frame = 0;
        const std::array<std::vector<std::uint32_t>, 2> cases{ std::vector<std::uint32_t>{ 1, 63, 64, 65, 130, 513 },
            std::vector<std::uint32_t>(672, 1) };
        for (const auto& capacities : cases)
        {
            SCOPED_TRACE(capacities.size());
            SceneUtil::ParticleState guard{};
            guard.mPositionAge.set(-777.f, 91.f, 23.f, -13.f);
            guard.mAngleAlive.set(7.f, 8.f, 9.f, 1.f);
            std::vector<SceneUtil::ParticleState> initial;
            std::vector<SceneUtil::ParticleStep> steps;
            std::vector<ParticleTask> tasks;
            std::vector<std::size_t> guards;
            for (std::size_t i = 0; i < capacities.size(); ++i)
            {
                guards.push_back(initial.size());
                initial.push_back(guard);
                const std::size_t base = initial.size();
                initial.resize(base + capacities[i]);
                const auto slots = particleSlots(capacities[i], 0, {});
                const std::size_t wordsBytes = slots.size() * sizeof(slots.front());
                const std::size_t padded = (wordsBytes + sizeof(initial.front()) - 1) / sizeof(initial.front());
                initial.resize(initial.size() + padded);
                std::memcpy(std::as_writable_bytes(std::span(initial)).data()
                        + (base + capacities[i]) * sizeof(initial.front()),
                    slots.data(), wordsBytes);
                guards.push_back(initial.size());
                initial.push_back(guard);
                tasks.push_back({ base * sizeof(SceneUtil::ParticleState), 0, capacities[i],
                    static_cast<std::uint32_t>(steps.size()), static_cast<std::uint32_t>(5 + i % 2),
                    static_cast<std::uint32_t>(
                        capacities[i] * sizeof(SceneUtil::ParticleState) / sizeof(std::uint32_t)) });
                SceneUtil::ParticleStep spawn{};
                spawn.mAction = SceneUtil::ParticleAction::Spawn;
                spawn.mCount = capacities[i] + 7;
                spawn.mSeed = static_cast<std::uint32_t>(42 + i);
                spawn.mBoxMin.set(static_cast<float>(i), -2.f, 4.f, 0.f);
                spawn.mBoxMax.set(static_cast<float>(i) + 3.f, 2.f, 9.f, 0.f);
                spawn.mDirection.set(0.5f, 0.1f, 1.f, 0.2f);
                spawn.mSpeedLife.set(2.f, 5.f, 10.f, 2.f);
                spawn.mTemplate.mSizeAlpha.set(1.f, 2.f, 0.75f, 0.25f);
                spawn.mTemplate.mColorStart.set(0.25f, 0.5f, 1.f, 1.f);
                spawn.mTemplate.mColorEnd.set(1.f, 0.25f, 0.5f, 1.f);
                spawn.mTemplate.mTiles.set(0.5f, 0.5f, 0.f, 3.f);
                steps.push_back(spawn);
                SceneUtil::ParticleStep update{};
                update.mDt = 0.125f;
                steps.push_back(update);
                SceneUtil::ParticleStep color{};
                color.mAction = SceneUtil::ParticleAction::Color;
                color.mCount = 1;
                steps.push_back(color);
                SceneUtil::ParticleStep key{};
                key.mTemplate.mPositionAge.set(0.4f, 0.6f, 0.8f, 0.5f);
                key.mTemplate.mTexCoords.x() = 0.f;
                steps.push_back(key);
                SceneUtil::ParticleStep gravity{};
                gravity.mAction = SceneUtil::ParticleAction::Gravity;
                gravity.mDirection.set(0.f, 0.f, -1.f, 2.f);
                gravity.mDt = 0.25f;
                steps.push_back(gravity);
                if (i % 2 != 0)
                    steps.push_back(update);
            }
            const auto execute = [&](bool batch, std::vector<SceneUtil::ParticleState>& result) {
                value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
                device.uploadBarrier();
                ASSERT_TRUE(device.grow(device.mHit, initial.size() * sizeof(initial.front())));
                device.upload(device.mHit, 0, initial.data(), initial.size() * sizeof(initial.front()));
                ASSERT_NE(device.stream(device.mParticles, steps.data(), steps.size() * sizeof(steps.front())), 0u);
                auto addressed = tasks;
                for (auto& task : addressed)
                {
                    task.mStates += device.mHit.mAddress;
                    task.mSteps = device.mParticles.mAddress;
                }
                ASSERT_NE(device.stream(
                              device.mParticleSteps, addressed.data(), addressed.size() * sizeof(addressed.front())),
                    0u);
                device.barrier();
                if (batch)
                {
                    const ParticleParams params{ device.mParticleSteps.mAddress };
                    ASSERT_TRUE(device.dispatch(GpuSceneVkFixture::Device::StageSimulate, &params, sizeof(params),
                        static_cast<std::uint32_t>(tasks.size()), 1));
                }
                else
                {
                    for (std::size_t i = 0; i < tasks.size(); ++i)
                    {
                        const ParticleParams params{ device.mParticleSteps.mAddress + i * sizeof(ParticleTask) };
                        ASSERT_TRUE(
                            device.dispatch(GpuSceneVkFixture::Device::StageSimulate, &params, sizeof(params), 1, 1));
                        device.barrier();
                    }
                }
                device.barrier();
                value.mRing->submit({}, {});
                value.mRing->waitAll();
                const auto mapped = mapArena<SceneUtil::ParticleState>(value, device.mHit, 0, initial.size());
                result.assign(mapped.begin(), mapped.end());
            };
            std::vector<SceneUtil::ParticleState> serial;
            std::vector<SceneUtil::ParticleState> batched;
            execute(false, serial);
            ASSERT_EQ(serial.size(), initial.size());
            execute(true, batched);
            ASSERT_EQ(batched.size(), initial.size());
            EXPECT_EQ(std::memcmp(serial.data(), batched.data(), serial.size() * sizeof(serial.front())), 0);
            for (const auto index : guards)
                EXPECT_EQ(std::memcmp(&batched[index], &guard, sizeof(guard)), 0);
            for (const auto& task : tasks)
            {
                const auto expected = particleSlots(task.mCapacity, task.mCapacity, {});
                const std::size_t offset = task.mStates + task.mSlots * sizeof(std::uint32_t);
                const std::size_t bytes = expected.size() * sizeof(expected.front());
                const std::size_t padded = ((bytes + sizeof(guard) - 1) / sizeof(guard)) * sizeof(guard);
                const auto* actual = reinterpret_cast<const std::byte*>(batched.data()) + offset;
                const auto* original = reinterpret_cast<const std::byte*>(initial.data()) + offset;
                EXPECT_EQ(std::memcmp(actual, expected.data(), bytes), 0);
                EXPECT_EQ(std::memcmp(actual + bytes, original + bytes, padded - bytes), 0);
            }
            EXPECT_FLOAT_EQ(batched[1].mAngleAlive.w(), 1.f);
            EXPECT_FLOAT_EQ(batched[1].mPositionAge.w(), 0.125f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retries_particle_task_batch)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto a = makeParticles(*material, 0.25f, 1.f);
        auto b = makeParticles(*material, 0.5f, 2.f);
        auto c = makeParticles(*material, 0.75f, 3.f);
        a->setQuota(2);
        b->setQuota(3);
        c->setQuota(4);
        auto* pa = a->createParticle(nullptr);
        auto* pb = b->createParticle(nullptr);
        auto* pc = c->createParticle(nullptr);
        ASSERT_NE(pa, nullptr);
        ASSERT_NE(pb, nullptr);
        ASSERT_NE(pc, nullptr);
        pa->setPosition(osg::Vec3f(5.f, 0.f, 0.f));
        pa->setVelocity(osg::Vec3f(2.f, 0.f, 0.f));
        pb->setPosition(osg::Vec3f(10.f, 0.f, 0.f));
        pb->setVelocity(osg::Vec3f(3.f, 0.f, 0.f));
        pc->setPosition(osg::Vec3f(-3.f, 0.f, 0.f));
        const auto storageA = GpuSceneVkFixture::reserveParticles(*scene.mScene, *a);
        const auto storageB = GpuSceneVkFixture::reserveParticles(*scene.mScene, *b);
        const auto storageC = GpuSceneVkFixture::reserveParticles(*scene.mScene, *c);
        ASSERT_NE(storageA, nullptr);
        ASSERT_NE(storageB, nullptr);
        ASSERT_NE(storageC, nullptr);
        osg::NodeVisitor visitor;
        a->update(0.25, visitor);
        const auto firstBatch = a->sealSimulation();
        ASSERT_EQ(firstBatch.mFirst, 0u);
        ASSERT_EQ(firstBatch.mSteps.size(), 1u);
        GpuScene::ParticleReadback first;
        first.mCommands.push_back({ storageA, firstBatch });
        value.mRing->begin(0);
        scene.mScene->recordParticles(first);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(first);
        ASSERT_EQ(first.mSnapshots.size(), 1u);
        EXPECT_FLOAT_EQ(first.mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), 5.5f);
        EXPECT_EQ(storageA->mExecuted, 1u);
        EXPECT_TRUE(storageA->mInitialized);
        EXPECT_TRUE(storageA->mInitial.empty());
        EXPECT_TRUE(storageA->mInitialSlots.empty());
        EXPECT_FALSE(storageB->mInitialized);
        EXPECT_EQ(device.mParticleBudget->mCapacity.load(std::memory_order_relaxed), 9u);
        EXPECT_EQ(device.mParticleBudget->mBytes.load(std::memory_order_relaxed),
            storageA->mBytes + storageB->mBytes + storageC->mBytes);
        a->update(0.5, visitor);
        b->update(0.75, visitor);
        auto overlap = firstBatch;
        const auto next = a->sealSimulation();
        ASSERT_EQ(next.mFirst, 1u);
        overlap.mSteps.insert(overlap.mSteps.end(), next.mSteps.begin(), next.mSteps.end());
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storageA, overlap });
        request.mCommands.push_back({ storageB, b->sealSimulation() });
        request.mCommands.push_back({ storageC, c->sealSimulation() });
        const auto failure = [](auto&& operation) {
            try
            {
                operation();
            }
            catch (const std::exception& error)
            {
                return std::string(error.what());
            }
            return std::string();
        };
        const auto submitted = value.mRing->submitted();
        const auto limit = device.mStorageLimit;
        device.mStorageLimit = 2 * sizeof(SceneUtil::ParticleStep);
        value.mRing->begin(0);
        EXPECT_EQ(failure([&] { scene.mScene->recordParticles(request); }), "Particle command allocation failed");
        device.mStorageLimit = limit;
        EXPECT_EQ(value.mRing->submitted(), submitted);
        EXPECT_EQ(storageA->mRecorded, 1u);
        EXPECT_EQ(storageB->mRecorded, 0u);
        EXPECT_FALSE(storageB->mUploaded);
        EXPECT_FALSE(storageC->mUploaded);
        EXPECT_EQ(storageB->mInitialSlots[0], 1u);
        EXPECT_EQ(storageB->mInitialSlots[1], 0u);
        EXPECT_EQ(storageC->mInitialSlots[0], 1u);
        EXPECT_EQ(storageC->mInitialSlots[1], 0u);
        scene.mScene->discardParticles();
        EXPECT_FALSE(storageA->mRecording);
        EXPECT_FALSE(storageB->mRecording);
        EXPECT_FALSE(storageC->mRecording);
        EXPECT_TRUE(device.mParticlePending.empty());
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        value.mRing->begin(0);
        EXPECT_EQ(failure([&] { scene.mScene->recordParticles(request); }), "Particle simulation dispatch failed");
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = true;
        EXPECT_EQ(value.mRing->submitted(), submitted);
        EXPECT_EQ(storageA->mRecorded, 1u);
        EXPECT_EQ(storageB->mRecorded, 0u);
        EXPECT_FALSE(storageB->mInitialized);
        EXPECT_FALSE(storageC->mInitialized);
        scene.mScene->discardParticles();
        EXPECT_TRUE(device.mParticlePending.empty());
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        scene.mScene->recordParticles(request);
        EXPECT_EQ(storageA->mRecorded, 2u);
        EXPECT_EQ(storageB->mRecorded, 1u);
        EXPECT_EQ(storageC->mRecorded, 0u);
        EXPECT_EQ(storageA->mExecuted, 1u);
        EXPECT_EQ(storageB->mExecuted, 0u);
        EXPECT_EQ(device.mParticlePending.size(), 3u);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        ASSERT_EQ(request.mSnapshots.size(), 3u);
        EXPECT_FLOAT_EQ(request.mSnapshots[0].mParticles.mStates[0].mPositionAge.x(), 6.5f);
        EXPECT_FLOAT_EQ(request.mSnapshots[0].mParticles.mStates[0].mPositionAge.w(), 0.75f);
        EXPECT_FLOAT_EQ(request.mSnapshots[1].mParticles.mStates[0].mPositionAge.x(), 12.25f);
        EXPECT_FLOAT_EQ(request.mSnapshots[1].mParticles.mStates[0].mPositionAge.w(), 0.75f);
        EXPECT_FLOAT_EQ(request.mSnapshots[2].mParticles.mStates[0].mPositionAge.x(), -3.f);
        EXPECT_FLOAT_EQ(request.mSnapshots[2].mParticles.mStates[0].mPositionAge.w(), 0.f);
        EXPECT_TRUE(storageB->mInitialized);
        EXPECT_TRUE(storageC->mInitialized);
        EXPECT_TRUE(storageB->mInitial.empty());
        EXPECT_TRUE(storageC->mInitial.empty());
        EXPECT_TRUE(storageB->mInitialSlots.empty());
        EXPECT_TRUE(storageC->mInitialSlots.empty());
        const auto reference = request.mSnapshots;
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        value.mRing->begin(0);
        EXPECT_NO_THROW(scene.mScene->recordParticles(request));
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = true;
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        ASSERT_EQ(request.mSnapshots.size(), reference.size());
        for (std::size_t i = 0; i < reference.size(); ++i)
        {
            ASSERT_EQ(request.mSnapshots[i].mParticles.mStates.size(), reference[i].mParticles.mStates.size());
            EXPECT_EQ(request.mSnapshots[i].mParticles.mFree, reference[i].mParticles.mFree);
            EXPECT_EQ(
                std::memcmp(request.mSnapshots[i].mParticles.mStates.data(), reference[i].mParticles.mStates.data(),
                    reference[i].mParticles.mStates.size() * sizeof(SceneUtil::ParticleState)),
                0);
        }
        a->discardSimulation();
        b->discardSimulation();
        c->discardSimulation();
    }

    TEST_F(MWRenderGpuSceneVk, retains_particle_slot_order)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto particles = makeParticles(*material, 0.25f, 1.f);
        particles->setQuota(4097);
        for (const float x : { 10.f, 20.f, 30.f })
        {
            auto* particle = particles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(x, 0.f, 0.f));
            particle->setVelocity(osg::Vec3f());
        }
        osg::NodeVisitor visitor;
        particles->destroyParticle(2);
        particles->update(0.0, visitor);
        particles->destroyParticle(0);
        particles->update(0.0, visitor);
        ASSERT_EQ(particles->numParticles(), 3);
        ASSERT_EQ(particles->numDeadParticles(), 2);
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *particles);
        ASSERT_NE(storage, nullptr);
        const auto simulation = particles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        ASSERT_EQ(simulation->getCapacity(), 4097u);
        std::size_t frame = 0;
        const auto read = [&](SceneUtil::ParticleSnapshot& result) {
            GpuScene::ParticleReadback request;
            request.mCommands.push_back({ storage, particles->sealSimulation() });
            value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
            scene.mScene->recordParticles(request);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(request);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            result = std::move(request.mSnapshots[0].mParticles);
            EXPECT_EQ(particles->getSimulation(), simulation);
            EXPECT_EQ(particles->numParticles(), 0);
        };
        SceneUtil::ParticleSnapshot initial;
        read(initial);
        ASSERT_EQ(initial.mStates.size(), 3u);
        EXPECT_EQ(initial.mFree, (std::vector<std::uint32_t>{ 2, 0 }));
        EXPECT_FLOAT_EQ(initial.mStates[0].mPositionAge.x(), 10.f);
        EXPECT_FLOAT_EQ(initial.mStates[1].mPositionAge.x(), 20.f);
        EXPECT_FLOAT_EQ(initial.mStates[2].mPositionAge.x(), 30.f);
        EXPECT_FALSE(initial.mStates[0].mAngleAlive.w() > 0.f);
        EXPECT_TRUE(initial.mStates[1].mAngleAlive.w() > 0.f);
        EXPECT_FALSE(initial.mStates[2].mAngleAlive.w() > 0.f);
        const auto spawn = [&](float x, float lifetime, std::uint32_t count = 1) {
            SceneUtil::ParticleStep step;
            step.mAction = SceneUtil::ParticleAction::Spawn;
            step.mCount = count;
            step.mSeed = 42;
            step.mBoxMin.set(x, 0.f, 0.f, 0.f);
            step.mBoxMax = step.mBoxMin;
            step.mSpeedLife.set(0.f, 0.f, lifetime, 0.f);
            step.mTemplate = SceneUtil::packParticle(particles->getDefaultParticleTemplate());
            simulation->addStep(step);
        };
        spawn(40.f, 0.1f);
        spawn(50.f, 0.1f);
        spawn(60.f, 10.f);
        SceneUtil::ParticleSnapshot born;
        read(born);
        ASSERT_EQ(born.mStates.size(), 4u);
        EXPECT_TRUE(born.mFree.empty());
        const std::array<float, 4> first{ 40.f, 20.f, 50.f, 60.f };
        for (std::size_t i = 0; i < first.size(); ++i)
        {
            EXPECT_FLOAT_EQ(born.mStates[i].mPositionAge.x(), first[i]);
            EXPECT_FLOAT_EQ(born.mStates[i].mAngleAlive.w(), 1.f);
        }
        particles->update(0.2, visitor);
        particles->update(0.0, visitor);
        SceneUtil::ParticleSnapshot dead;
        read(dead);
        ASSERT_EQ(dead.mStates.size(), 4u);
        EXPECT_EQ(dead.mFree, (std::vector<std::uint32_t>{ 0, 2 }));
        EXPECT_FALSE(dead.mStates[0].mAngleAlive.w() > 0.f);
        EXPECT_FALSE(dead.mStates[2].mAngleAlive.w() > 0.f);
        particles->update(0.0, visitor);
        SceneUtil::ParticleSnapshot unchanged;
        read(unchanged);
        EXPECT_EQ(unchanged.mFree, dead.mFree);
        spawn(70.f, 10.f);
        spawn(80.f, 10.f);
        SceneUtil::ParticleSnapshot reused;
        read(reused);
        ASSERT_EQ(reused.mStates.size(), 4u);
        EXPECT_TRUE(reused.mFree.empty());
        const std::array<float, 4> final{ 80.f, 20.f, 70.f, 60.f };
        for (std::size_t i = 0; i < final.size(); ++i)
            EXPECT_FLOAT_EQ(reused.mStates[i].mPositionAge.x(), final[i]);
        EXPECT_EQ(initial.mFree, (std::vector<std::uint32_t>{ 2, 0 }));
        EXPECT_FLOAT_EQ(initial.mStates[0].mPositionAge.x(), 10.f);
        EXPECT_EQ(dead.mFree, (std::vector<std::uint32_t>{ 0, 2 }));

        spawn(1004.f, 10.f);
        spawn(1005.f, 0.5f, 2);
        spawn(1007.f, 0.1f);
        spawn(1008.f, 10.f, 57);
        spawn(1065.f, 0.5f, 2);
        spawn(1067.f, 10.f, 34);
        spawn(1101.f, 0.1f);
        spawn(1102.f, 10.f, 26);
        spawn(1128.f, 0.5f, 2);
        SceneUtil::ParticleSnapshot wide;
        read(wide);
        ASSERT_EQ(wide.mStates.size(), 130u);
        EXPECT_TRUE(wide.mFree.empty());
        particles->update(0.2, visitor);
        particles->update(0.0, visitor);
        SceneUtil::ParticleSnapshot firstDeaths;
        read(firstDeaths);
        EXPECT_EQ(firstDeaths.mFree, (std::vector<std::uint32_t>{ 7, 101 }));
        spawn(2000.f, 10.f);
        SceneUtil::ParticleSnapshot preexisting;
        read(preexisting);
        ASSERT_EQ(preexisting.mStates.size(), 130u);
        EXPECT_EQ(preexisting.mFree, (std::vector<std::uint32_t>{ 7 }));
        EXPECT_FLOAT_EQ(preexisting.mStates[101].mPositionAge.x(), 2000.f);
        particles->update(0.4, visitor);
        particles->update(0.0, visitor);
        SceneUtil::ParticleSnapshot mixed;
        read(mixed);
        const std::vector<std::uint32_t> mixedFree{ 7, 5, 6, 65, 66, 128, 129 };
        EXPECT_EQ(mixed.mFree, mixedFree);
        particles->update(0.0, visitor);
        SceneUtil::ParticleSnapshot repeated;
        read(repeated);
        EXPECT_EQ(repeated.mFree, mixedFree);
        const std::array<std::uint32_t, 7> reusedSlots{ 129, 128, 66, 65, 6, 5, 7 };
        for (std::size_t i = 0; i < reusedSlots.size(); ++i)
            spawn(3000.f + static_cast<float>(i), 10.f);
        SceneUtil::ParticleSnapshot wideReused;
        read(wideReused);
        ASSERT_EQ(wideReused.mStates.size(), 130u);
        EXPECT_TRUE(wideReused.mFree.empty());
        for (std::size_t i = 0; i < reusedSlots.size(); ++i)
            EXPECT_FLOAT_EQ(wideReused.mStates[reusedSlots[i]].mPositionAge.x(), 3000.f + static_cast<float>(i));
        particles->stopSimulation(wideReused);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 130);
        EXPECT_EQ(particles->numDeadParticles(), 0);
        for (std::size_t i = 0; i < final.size(); ++i)
            EXPECT_FLOAT_EQ(particles->getParticle(static_cast<int>(i))->getPosition().x(), final[i]);
    }

    TEST_F(MWRenderGpuSceneVk, retries_particle_slot_readback)
    {
        Device& value = shared();
        Scene scene(value);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto particles = makeParticles(*material, 0.25f, 1.f);
        particles->setQuota(5);
        for (const float x : { 10.f, 20.f, 30.f })
            particles->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        osg::NodeVisitor visitor;
        particles->destroyParticle(2);
        particles->update(0.0, visitor);
        particles->destroyParticle(0);
        particles->update(0.0, visitor);
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *particles);
        ASSERT_NE(storage, nullptr);
        const auto simulation = particles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storage, particles->sealSimulation() });
        request.mSnapshots.push_back({ particles, {} });
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        ASSERT_EQ(request.mSnapshots.size(), 1u);
        const auto reference = request.mSnapshots[0].mParticles;
        ASSERT_EQ(reference.mStates.size(), 3u);
        ASSERT_EQ(reference.mFree, (std::vector<std::uint32_t>{ 2, 0 }));
        const auto capacity = simulation->getCapacity();
        const std::size_t stateBytes = capacity * sizeof(SceneUtil::ParticleState);
        auto* slots = reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(request.mReadback.mMapped) + stateBytes);
        const std::size_t slotCount = (storage->mBytes - stateBytes) / sizeof(std::uint32_t);
        const std::vector<std::uint32_t> original(slots, slots + slotCount);
        const std::size_t orderBase = 4 + ((static_cast<std::size_t>(capacity) + 1) & ~std::size_t{ 1 });
        struct RestoreReader
        {
            std::shared_ptr<SceneUtil::ParticleSimulation> mSimulation;
            std::function<SceneUtil::ParticleSnapshot()> mReader;
            ~RestoreReader() { mSimulation->mReadback = std::move(mReader); }
        } restore{ simulation, simulation->mReadback };
        std::size_t reads = 0;
        simulation->mReadback = [&] {
            ++reads;
            scene.mScene->finishParticles(request);
            return request.mSnapshots[0].mParticles;
        };
        const std::array<std::pair<std::size_t, std::uint32_t>, 8> invalid{ std::pair<std::size_t, std::uint32_t>{
                                                                                0, capacity + 1 },
            { 1, 4 }, { 2, 0 }, { orderBase + 3, 0 }, { orderBase + 1, 3 }, { 5, 2 }, { 4, 1 }, { 4, 3 } };
        for (const auto& [offset, data] : invalid)
        {
            SCOPED_TRACE(offset);
            SCOPED_TRACE(data);
            std::copy(original.begin(), original.end(), slots);
            slots[offset] = data;
            EXPECT_THROW(scene.mScene->finishParticles(request), std::runtime_error);
            const auto previous = reads;
            EXPECT_THROW((void)osg::ref_ptr<NifOsg::ParticleSystem>(
                             new NifOsg::ParticleSystem(*particles, osg::CopyOp::SHALLOW_COPY)),
                std::runtime_error);
            EXPECT_EQ(reads, previous + 1);
            EXPECT_EQ(particles->getSimulation(), simulation);
            EXPECT_EQ(particles->numParticles(), 0);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            EXPECT_EQ(request.mSnapshots[0].mSystem.get(), particles.get());
            const auto& saved = request.mSnapshots[0].mParticles;
            ASSERT_EQ(saved.mStates.size(), reference.mStates.size());
            EXPECT_EQ(saved.mFree, reference.mFree);
            EXPECT_EQ(std::memcmp(saved.mStates.data(), reference.mStates.data(),
                          reference.mStates.size() * sizeof(SceneUtil::ParticleState)),
                0);
        }
        std::copy(original.begin(), original.end(), slots);
        ASSERT_NO_THROW(scene.mScene->finishParticles(request));
        osg::ref_ptr<NifOsg::ParticleSystem> clone;
        ASSERT_NO_THROW(clone = new NifOsg::ParticleSystem(*particles, osg::CopyOp::SHALLOW_COPY));
        ASSERT_NE(clone, nullptr);
        ASSERT_EQ(clone->numParticles(), 3);
        EXPECT_EQ(clone->numDeadParticles(), 2);
        clone->createParticle(nullptr)->setPosition(osg::Vec3f(40.f, 0.f, 0.f));
        clone->createParticle(nullptr)->setPosition(osg::Vec3f(50.f, 0.f, 0.f));
        EXPECT_FLOAT_EQ(clone->getParticle(0)->getPosition().x(), 40.f);
        EXPECT_FLOAT_EQ(clone->getParticle(1)->getPosition().x(), 20.f);
        EXPECT_FLOAT_EQ(clone->getParticle(2)->getPosition().x(), 50.f);
        EXPECT_EQ(particles->getSimulation(), simulation);
        EXPECT_EQ(particles->numParticles(), 0);
        particles->stopSimulation(request.mSnapshots[0].mParticles);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 3);
        EXPECT_EQ(particles->numDeadParticles(), 2);
        EXPECT_FLOAT_EQ(particles->getParticle(0)->getPosition().x(), 10.f);
    }

    TEST_F(MWRenderGpuSceneVk, accounts_particle_capacity)
    {
        Device& value = shared();
        Scene scene(value);
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto a = makeParticles(*material, 0.25f, 1.f);
        auto b = makeParticles(*material, 0.5f, 2.f);
        auto c = makeParticles(*material, 0.75f, 3.f);
        a->setQuota(20);
        b->setQuota(20);
        c->setQuota(1);
        ASSERT_NE(a->createParticle(nullptr), nullptr);
        ASSERT_NE(b->createParticle(nullptr), nullptr);
        auto* original = c->createParticle(nullptr);
        ASSERT_NE(original, nullptr);
        original->setPosition(osg::Vec3f(91.f, 0.f, 0.f));
        struct RestoreLimit
        {
            VkDeviceSize& mTarget;
            VkDeviceSize mOriginal;
            ~RestoreLimit() { mTarget = mOriginal; }
        } restore{ backend.mStorageLimit, backend.mStorageLimit };
        backend.mStorageLimit = SceneUtil::sBudgetVertexBytes * 40 * 4;
        const auto budget = backend.mParticleBudget;
        ASSERT_EQ(budget->mBytes.load(std::memory_order_relaxed), 0u);
        ASSERT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 0u);
        auto first = GpuSceneVkFixture::reserveParticles(*scene.mScene, *a);
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 20u);
        EXPECT_EQ(budget->mBytes.load(std::memory_order_relaxed), first->mBytes);
        EXPECT_GT(first->mBytes, 20 * sizeof(SceneUtil::ParticleState));
        auto second = GpuSceneVkFixture::reserveParticles(*scene.mScene, *b);
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 40u);
        EXPECT_EQ(budget->mBytes.load(std::memory_order_relaxed), first->mBytes + second->mBytes);
        EXPECT_EQ(GpuSceneVkFixture::reserveParticles(*scene.mScene, *c), nullptr);
        EXPECT_EQ(c->getSimulation(), nullptr);
        ASSERT_EQ(c->numParticles(), 1);
        EXPECT_EQ(c->getParticle(0), original);
        EXPECT_FLOAT_EQ(original->getPosition().x(), 91.f);
        auto held = first;
        a->discardSimulation();
        first.reset();
        EXPECT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 40u);
        held.reset();
        EXPECT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 20u);
        EXPECT_EQ(budget->mBytes.load(std::memory_order_relaxed), second->mBytes);
        b->discardSimulation();
        second.reset();
        EXPECT_EQ(budget->mCapacity.load(std::memory_order_relaxed), 0u);
        EXPECT_EQ(budget->mBytes.load(std::memory_order_relaxed), 0u);
    }
    void checkParticleFailure(Device& value, GpuSceneVkFixture::Device::Stage stage, const char* message)
    {
        SCOPED_TRACE(stage);
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        initial->setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        expectWorldAlpha(render(2, 0.5), -30.f, 0.f, 0.25f);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        cullFrame(*root, *view, 3, 0.75);
        scene.mScene->sealFrame(3);
        const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 3);
        ASSERT_EQ(sealed.size(), 1u);
        ASSERT_EQ(sealed.front()->mParticleViews.size(), 1u);
        ASSERT_EQ(sealed.front()->mSimulation.size(), 1u);
        ASSERT_FALSE(sealed.front()->mSimulation.front().mBatch.mSteps.empty());
        const auto storage = sealed.front()->mSimulation.front().mStorage;
        const auto executed = storage->mExecuted;
        const auto submitted = value.mRing->submitted();
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        bool& runnable = backend.mRunnable[stage];
        ASSERT_TRUE(runnable);
        struct RestoreStage
        {
            bool& mFlag;
            ~RestoreStage() { mFlag = true; }
        } restore{ runnable };
        runnable = false;
        value.mRing->begin(0);
        std::string failure;
        try
        {
            scene.mScene->recordFrame(3, 0);
        }
        catch (const std::exception& error)
        {
            failure = error.what();
        }
        EXPECT_EQ(failure, message);
        EXPECT_EQ(value.mRing->submitted(), submitted);
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        EXPECT_EQ(effect.mParticles->numParticles(), 0);
        scene.mScene->discardParticles();
        scene.mScene->discardFrame(3);
        EXPECT_EQ(storage->mExecuted, executed);
        EXPECT_FALSE(storage->mRecording);
        value.mRing->begin(0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        runnable = true;
        expectWorldAlpha(render(4, 1.0), -20.f, 0.f, 0.25f);
        EXPECT_EQ(effect.mParticles->getSimulation(), simulation);
        const auto snapshot = simulation->mReadback();
        ASSERT_EQ(snapshot.mStates.size(), 1u);
        EXPECT_TRUE(snapshot.mFree.empty());
        EXPECT_NEAR(snapshot.mStates[0].mPositionAge.x(), -20.f, 0.0001f);
        EXPECT_NEAR(snapshot.mStates[0].mPositionAge.w(), 1.f, 0.0001f);
        runnable = false;
        EXPECT_NO_THROW(scene.mScene->setEnabled(false));
        EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
        ASSERT_EQ(effect.mParticles->numParticles(), 1);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getPosition().x(), -20.f, 0.0001f);
        EXPECT_NEAR(effect.mParticles->getParticle(0)->getAge(), 1.0, 0.0001);
    }

    TEST_F(MWRenderGpuSceneVk, retains_failed_particle_view)
    {
        Device& value = shared();
        ASSERT_NO_FATAL_FAILURE(
            checkParticleFailure(value, GpuSceneVkFixture::Device::StageParticleView, "Particle view dispatch failed"));
        ASSERT_NO_FATAL_FAILURE(
            checkParticleFailure(value, GpuSceneVkFixture::Device::StageParticles, "Particle output dispatch failed"));
    }

    void updateParticleSort(SceneUtil::ParticleSystem& system, const osg::Matrix& matrix, double dt)
    {
        osg::ref_ptr<osgUtil::CullVisitor> visitor = new osgUtil::CullVisitor;
        visitor->pushViewport(new osg::Viewport(0, 0, 128, 128));
        visitor->pushProjectionMatrix(new osg::RefMatrix(osg::Matrix::ortho(-100, 100, -100, 100, 1, 1000)));
        visitor->pushModelViewMatrix(new osg::RefMatrix(matrix), osg::Transform::ABSOLUTE_RF);
        system.update(dt, *visitor);
        visitor->popModelViewMatrix();
        visitor->popProjectionMatrix();
        visitor->popViewport();
    }

    TEST_F(MWRenderGpuSceneVk, retains_sorted_update_order)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        auto gpu = makeParticles(*material, 0.25f, 1.f);
        const std::array<osg::Vec3f, 3> positions{ osg::Vec3f(10.f, 0.f, -30.f), osg::Vec3f(20.f, 0.f, -10.f),
            osg::Vec3f(30.f, 0.f, -20.f) };
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setQuota(3);
            system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
            for (const auto& position : positions)
            {
                auto* particle = system->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(position);
                particle->setVelocity(osg::Vec3f());
            }
        }
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
        ASSERT_NE(storage, nullptr);
        const auto owner = gpu->getSimulation();
        ASSERT_NE(owner, nullptr);
        const osg::Matrix identity = osg::Matrix::identity();
        const osg::Matrix reversed = osg::Matrix::scale(-1.0, 1.0, -1.0) * osg::Matrix::translate(0.0, 0.0, -40.0);
        const std::array<std::array<float, 3>, 4> expected{ std::array<float, 3>{ 20.f, 30.f, 10.f },
            std::array<float, 3>{ 10.f, 30.f, 20.f }, std::array<float, 3>{ 10.f, 30.f, 20.f },
            std::array<float, 3>{ 10.f, 30.f, 20.f } };
        SceneUtil::ParticleSnapshot final;
        for (std::size_t phase = 0; phase < expected.size(); ++phase)
        {
            SCOPED_TRACE(phase);
            for (auto* system : { cpu.get(), gpu.get() })
            {
                if (phase == 0)
                    updateParticleSort(*system, identity, 0.25);
                else if (phase == 1)
                    updateParticleSort(*system, reversed, 0.5);
                else if (phase == 2)
                {
                    system->setSortMode(osgParticle::ParticleSystem::SORT_FRONT_TO_BACK);
                    osg::NodeVisitor plain;
                    system->update(0.0, plain);
                }
                else
                    updateParticleSort(*system, identity, 0.0);
            }
            for (std::size_t i = 0; i < positions.size(); ++i)
            {
                ASSERT_FLOAT_EQ(cpu->getParticle(static_cast<int>(i))->getPosition().x(), expected[phase][i]);
                ASSERT_DOUBLE_EQ(
                    cpu->getParticle(static_cast<int>(i))->getDepth(), phase == 3 ? -30.0 + 10.0 * i : 10.0 * (i + 1));
            }
            GpuScene::ParticleReadback request;
            request.mCommands.push_back({ storage, gpu->sealSimulation() });
            value.mRing->begin(phase % Vulkan::sFramesInFlight);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(request);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            const auto& snapshot = request.mSnapshots[0].mParticles;
            ASSERT_EQ(snapshot.mStates.size(), positions.size());
            EXPECT_TRUE(snapshot.mFree.empty());
            EXPECT_EQ(owner->getCapacity(), 3u);
            EXPECT_EQ(gpu->numParticles(), 0);
            EXPECT_EQ(gpu->getSimulation(), owner);
            for (std::size_t i = 0; i < snapshot.mStates.size(); ++i)
            {
                SCOPED_TRACE(i);
                const auto& state = snapshot.mStates[i];
                EXPECT_FLOAT_EQ(state.mPositionAge.x(), expected[phase][i]);
                EXPECT_FLOAT_EQ(
                    state.mCurrent.w(), static_cast<float>(cpu->getParticle(static_cast<int>(i))->getDepth()));
                EXPECT_FLOAT_EQ(state.mPositionAge.w(), phase == 0 ? 0.25f : 0.75f);
                EXPECT_FLOAT_EQ(state.mAngleAlive.w(), 1.f);
            }
            final = snapshot;
        }
        gpu->stopSimulation(final);
        EXPECT_EQ(gpu->getSimulation(), nullptr);
        ASSERT_EQ(gpu->numParticles(), 3);
        EXPECT_EQ(gpu->numDeadParticles(), 0);
        for (std::size_t i = 0; i < positions.size(); ++i)
        {
            EXPECT_FLOAT_EQ(gpu->getParticle(static_cast<int>(i))->getPosition().x(), expected.back()[i]);
            EXPECT_DOUBLE_EQ(gpu->getParticle(static_cast<int>(i))->getDepth(), -30.0 + 10.0 * i);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_updater_view_order)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        cpu->setQuota(3);
        cpu->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
        cpu->setVisibilityDistance(25.0);
        for (const auto& position :
            { osg::Vec3f(10.f, 0.f, -30.f), osg::Vec3f(20.f, 0.f, -10.f), osg::Vec3f(30.f, 0.f, -20.f) })
        {
            auto* particle = cpu->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(position);
            particle->setVelocity(osg::Vec3f());
        }
        updateParticleSort(*cpu, osg::Matrix::identity(), 0.25);
        const std::array<float, 3> order{ 20.f, 30.f, 10.f };
        std::array<SceneUtil::ParticleState, 3> initial;
        for (std::size_t rank = 0; rank < initial.size(); ++rank)
        {
            ASSERT_FLOAT_EQ(cpu->getParticle(static_cast<int>(rank))->getPosition().x(), order[rank]);
            ASSERT_DOUBLE_EQ(cpu->getParticle(static_cast<int>(rank))->getDepth(), 10.0 * (rank + 1));
            initial[rank] = SceneUtil::packParticle(*cpu->getParticle(static_cast<int>(rank)));
        }
        const auto slots = particleSlots(3, 3, {});
        using ViewParams = GpuSceneVkFixture::ParticleViewParams;
        const std::array<osg::Matrix, 2> views{ osg::Matrix::identity(),
            osg::Matrix::scale(-1.0, 1.0, -1.0) * osg::Matrix::translate(0.0, 0.0, -40.0) };
        for (unsigned int frame = 0; frame < views.size(); ++frame)
        {
            SCOPED_TRACE(frame);
            std::vector<SceneUtil::ParticleQuad> expected;
            cpu->appendQuads(expected, views[frame], frame + 1);
            ASSERT_EQ(expected.size(), 2u);
            ASSERT_FLOAT_EQ(expected[0].mPosition.x(), 20.f);
            ASSERT_FLOAT_EQ(expected[1].mPosition.x(), 30.f);
            const auto view = cpu->particleView(views[frame], frame + 1);
            value.mRing->begin(frame % Vulkan::sFramesInFlight);
            ASSERT_TRUE(device.grow(device.mHit, sizeof(initial) + slots.size() * sizeof(slots.front())));
            device.upload(device.mHit, 0, initial.data(), sizeof(initial));
            device.upload(device.mHit, sizeof(initial), slots.data(), slots.size() * sizeof(slots.front()));
            ASSERT_NE(device.stream(device.mView, &view, sizeof(view)), 0u);
            std::array<SceneUtil::ParticleQuad, 5> blank{};
            blank.front().mPosition.x() = 123.f;
            blank.back().mPosition.x() = 456.f;
            ASSERT_NE(device.stream(device.mParticles, blank.data(), sizeof(blank)), 0u);
            device.barrier();
            const ViewParams params{ device.mHit.mAddress, device.mView.mAddress,
                device.mHit.mAddress + sizeof(initial), device.mParticles.mAddress, 3, 1 };
            ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, 1));
            device.barrier();
            value.mRing->submit({}, {});
            value.mRing->waitAll();
            const auto mapped = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 1, 3);
            std::size_t next = 0;
            for (const auto& actual : mapped)
            {
                if (actual.mXAxis.length2() == 0.f && actual.mYAxis.length2() == 0.f)
                {
                    EXPECT_FLOAT_EQ(actual.mColor.a(), 0.f);
                    continue;
                }
                ASSERT_LT(next, expected.size());
                const auto& wanted = expected[next++];
                EXPECT_NEAR((actual.mPosition - wanted.mPosition).length(), 0.f, 0.0001f);
                EXPECT_NEAR((actual.mXAxis - wanted.mXAxis).length(), 0.f, 0.0001f);
                EXPECT_NEAR((actual.mYAxis - wanted.mYAxis).length(), 0.f, 0.0001f);
                EXPECT_NEAR((actual.mNormal - wanted.mNormal).length(), 0.f, 0.0001f);
                EXPECT_NEAR((actual.mColor - wanted.mColor).length(), 0.f, 0.0001f);
                EXPECT_NEAR((actual.mTexCoords - wanted.mTexCoords).length(), 0.f, 0.0001f);
            }
            EXPECT_EQ(next, expected.size());
            const auto entire = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
            EXPECT_FLOAT_EQ(entire.front().mPosition.x(), 123.f);
            EXPECT_FLOAT_EQ(entire.back().mPosition.x(), 456.f);
        }
    }

    TEST_F(MWRenderGpuSceneVk, sorts_large_particle_updates)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        auto gpu = makeParticles(*material, 0.25f, 1.f);
        constexpr unsigned int capacity = 513;
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setQuota(capacity);
            system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
            system->setLevelOfDetail(3);
            for (unsigned int i = 0; i < capacity; ++i)
            {
                auto* particle = system->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(
                    osg::Vec3f(static_cast<float>(i), 0.f, -static_cast<float>((i * 37) % capacity + 1)));
                particle->setVelocity(osg::Vec3f());
            }
        }
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
        ASSERT_NE(storage, nullptr);
        const auto owner = gpu->getSimulation();
        ASSERT_NE(owner, nullptr);
        updateParticleSort(*cpu, osg::Matrix::identity(), 0.25);
        updateParticleSort(*gpu, osg::Matrix::identity(), 0.25);
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storage, gpu->sealSimulation() });
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        ASSERT_EQ(request.mSnapshots.size(), 1u);
        const auto& snapshot = request.mSnapshots[0].mParticles;
        ASSERT_EQ(snapshot.mStates.size(), capacity);
        EXPECT_TRUE(snapshot.mFree.empty());
        EXPECT_EQ(gpu->getSimulation(), owner);
        EXPECT_EQ(gpu->numParticles(), 0);
        for (unsigned int rank = 0; rank < capacity; ++rank)
        {
            SCOPED_TRACE(rank);
            const auto* expected = cpu->getParticle(rank);
            ASSERT_DOUBLE_EQ(expected->getDepth(), rank + 1.0);
            EXPECT_FLOAT_EQ(snapshot.mStates[rank].mPositionAge.x(), expected->getPosition().x());
            EXPECT_FLOAT_EQ(snapshot.mStates[rank].mCurrent.w(), static_cast<float>(expected->getDepth()));
            EXPECT_FLOAT_EQ(snapshot.mStates[rank].mPositionAge.w(), 0.25f);
            EXPECT_FLOAT_EQ(snapshot.mStates[rank].mAngleAlive.w(), 1.f);
        }
        std::vector<SceneUtil::ParticleQuad> expected;
        cpu->appendQuads(expected, osg::Matrix::identity(), 1);
        ASSERT_EQ(expected.size(), 171u);
        const auto view = gpu->particleView(osg::Matrix::identity(), 1);
        ASSERT_EQ(view.mDetail, 3u);
        using Params = GpuSceneVkFixture::ParticleViewParams;
        std::vector<SceneUtil::ParticleQuad> blank(expected.size() + 2);
        blank.front().mPosition.x() = 123.f;
        blank.back().mPosition.x() = 456.f;
        value.mRing->begin(1);
        ASSERT_NE(device.stream(device.mView, &view, sizeof(view)), 0u);
        ASSERT_NE(device.stream(device.mParticles, blank.data(), blank.size() * sizeof(blank.front())), 0u);
        device.barrier();
        const Params params{ storage->mAddress, device.mView.mAddress,
            storage->mAddress + capacity * sizeof(SceneUtil::ParticleState), device.mParticles.mAddress, capacity, 1 };
        ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, 1));
        device.barrier();
        value.mRing->submit({}, {});
        value.mRing->waitAll();
        const auto actual = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 1, expected.size());
        for (std::size_t rank = 0; rank < expected.size(); ++rank)
        {
            SCOPED_TRACE(rank);
            EXPECT_NEAR((actual[rank].mPosition - expected[rank].mPosition).length(), 0.f, 0.0001f);
            EXPECT_NEAR((actual[rank].mColor - expected[rank].mColor).length(), 0.f, 0.0001f);
        }
        const auto entire = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
        EXPECT_FLOAT_EQ(entire.front().mPosition.x(), 123.f);
        EXPECT_FLOAT_EQ(entire.back().mPosition.x(), 456.f);
        gpu->stopSimulation(snapshot);
        EXPECT_EQ(gpu->getSimulation(), nullptr);
        ASSERT_EQ(gpu->numParticles(), capacity);
        for (unsigned int rank = 0; rank < capacity; ++rank)
            EXPECT_FLOAT_EQ(gpu->getParticle(rank)->getPosition().x(), cpu->getParticle(rank)->getPosition().x());
    }

    struct SortEntry
    {
        std::uint32_t mRank = 0;
        std::uint32_t mSlot = 0;
        float mDepth = 0.f;
    };

    // The shader's comparison: empty slots last, NaN after numbers.
    bool lessSortEntry(const SortEntry& first, const SortEntry& second)
    {
        constexpr std::uint32_t empty = std::numeric_limits<std::uint32_t>::max();
        if (first.mSlot == empty || second.mSlot == empty)
            return first.mSlot != empty && second.mSlot == empty;
        const bool firstNan = std::isnan(first.mDepth);
        const bool secondNan = std::isnan(second.mDepth);
        if (firstNan != secondNan)
            return secondNan;
        return first.mDepth < second.mDepth
            || ((first.mDepth == second.mDepth || firstNan) && first.mRank < second.mRank);
    }

    // One bitonic network over every rank of the order.
    std::vector<std::uint32_t> bitonicOrder(std::vector<SortEntry> entries, std::size_t used)
    {
        const std::size_t count = entries.size();
        for (std::size_t width = 2; width <= count; width *= 2)
            for (std::size_t stride = width / 2; stride > 0; stride /= 2)
                for (std::size_t rank = 0; rank < count; ++rank)
                {
                    const std::size_t other = rank ^ stride;
                    if (other <= rank)
                        continue;
                    const bool ascending = (rank & width) == 0;
                    if (ascending ? lessSortEntry(entries[other], entries[rank])
                                  : lessSortEntry(entries[rank], entries[other]))
                        std::swap(entries[rank], entries[other]);
                }
        std::vector<std::uint32_t> slots(used);
        for (std::size_t rank = 0; rank < used; ++rank)
            slots[rank] = entries[rank].mSlot;
        return slots;
    }

    TEST_F(MWRenderGpuSceneVk, sorts_like_bitonic_reference)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float infinity = std::numeric_limits<float>::infinity();
        // Capacity and count: one block, partial, global merges, wide.
        const std::array<std::pair<unsigned int, unsigned int>, 6> cases{ std::pair{ 300u, 300u },
            std::pair{ 1500u, 1400u }, std::pair{ 5000u, 2100u }, std::pair{ 9000u, 9000u }, std::pair{ 4097u, 1u },
            std::pair{ 70000u, 600u } };
        std::size_t frame = 0;
        for (const auto& [capacity, created] : cases)
        {
            SCOPED_TRACE(capacity);
            auto particles = makeParticles(*material, 0.25f, 1.f);
            particles->setQuota(static_cast<int>(capacity));
            std::vector<float> heights;
            for (unsigned int i = 0; i < created; ++i)
            {
                float z = -static_cast<float>((i * 37) % 97) - 1.f;
                if (i % 50 == 7)
                    z = nan;
                else if (i % 61 == 5)
                    z = i % 2 == 0 ? 0.f : -0.f;
                else if (i % 89 == 3)
                    z = i % 2 == 0 ? infinity : -infinity;
                heights.push_back(z);
                auto* particle = particles->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(osg::Vec3f(static_cast<float>(i), 0.f, z));
                particle->setVelocity(osg::Vec3f());
                // These die in the second update.
                if (i % 23 == 11)
                    particle->setLifeTime(0.1f);
            }
            osg::NodeVisitor plain;
            for (unsigned int i = 13; i < created; i += 13)
                particles->destroyParticle(static_cast<int>(i));
            particles->update(0.0, plain);
            const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *particles);
            ASSERT_NE(storage, nullptr);
            const auto owner = particles->getSimulation();
            ASSERT_NE(owner, nullptr);
            const std::uint32_t count = std::bit_ceil(capacity);
            std::vector<std::uint32_t> order(created);
            std::iota(order.begin(), order.end(), 0u);
            SceneUtil::ParticleSnapshot snapshot;
            std::vector<std::uint32_t> free;
            for (const auto mode :
                { osgParticle::ParticleSystem::SORT_BACK_TO_FRONT, osgParticle::ParticleSystem::SORT_FRONT_TO_BACK })
            {
                SCOPED_TRACE(static_cast<int>(mode));
                particles->setSortMode(mode);
                // A no-op gravity step sends large updates to the grid.
                SceneUtil::ParticleStep idle;
                idle.mAction = SceneUtil::ParticleAction::Gravity;
                idle.mCount = 2;
                owner->addStep(idle);
                updateParticleSort(*particles, osg::Matrix::identity(), 0.25);
                GpuScene::ParticleReadback request;
                request.mCommands.push_back({ storage, particles->sealSimulation() });
                value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
                scene.mScene->recordParticles(request);
                scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
                value.mRing->waitAll();
                scene.mScene->finishParticles(request);
                ASSERT_EQ(request.mSnapshots.size(), 1u);
                snapshot = std::move(request.mSnapshots[0].mParticles);
                ASSERT_EQ(snapshot.mStates.size(), created);
                std::vector<std::uint32_t> sorted;
                sorted.reserve(created);
                std::vector<float> depths(created);
                for (const SceneUtil::ParticleState& state : snapshot.mStates)
                {
                    const auto slot = static_cast<std::uint32_t>(state.mPositionAge.x());
                    ASSERT_LT(slot, created);
                    sorted.push_back(slot);
                    depths[slot] = state.mCurrent.w();
                    const float z = heights[slot];
                    const float depth = mode == osgParticle::ParticleSystem::SORT_FRONT_TO_BACK ? z : -z;
                    if (!(state.mAngleAlive.w() > 0.f))
                        EXPECT_EQ(state.mCurrent.w(), infinity) << slot;
                    else if (std::isnan(z))
                        EXPECT_TRUE(std::isnan(state.mCurrent.w())) << slot;
                    else if (z == 0.f)
                        EXPECT_EQ(state.mCurrent.w(), 0.f) << slot;
                    else
                        EXPECT_EQ(state.mCurrent.w(), depth) << slot;
                }
                std::vector<SortEntry> entries(count, SortEntry{ 0, std::numeric_limits<std::uint32_t>::max(), 0.f });
                for (std::uint32_t rank = 0; rank < count; ++rank)
                    entries[rank].mRank = rank;
                for (std::uint32_t rank = 0; rank < created; ++rank)
                {
                    entries[rank].mSlot = order[rank];
                    entries[rank].mDepth = depths[order[rank]];
                }
                // Collection appends the dead in the earlier order.
                std::vector<std::uint32_t> ranks(created);
                for (std::uint32_t rank = 0; rank < created; ++rank)
                    ranks[sorted[rank]] = rank;
                if (mode == osgParticle::ParticleSystem::SORT_FRONT_TO_BACK)
                {
                    for (const std::uint32_t slot : order)
                        if (slot % 23 == 11 && slot % 13 != 0)
                            free.push_back(slot);
                    std::vector<std::uint32_t> expected(free.size());
                    std::transform(
                        free.begin(), free.end(), expected.begin(), [&](std::uint32_t slot) { return ranks[slot]; });
                    EXPECT_EQ(snapshot.mFree, expected);
                }
                else
                {
                    for (const std::uint32_t rank : snapshot.mFree)
                        free.push_back(sorted[rank]);
                }
                order = bitonicOrder(std::move(entries), created);
                EXPECT_EQ(sorted, order);
            }
            particles->stopSimulation(snapshot);
            EXPECT_EQ(particles->getSimulation(), nullptr);
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_sorted_slot_reuse)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto particles = makeParticles(*material, 0.25f, 1.f);
        particles->setQuota(5);
        particles->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
        const std::array<float, 5> depths{ 30.f, 10.f, 50.f, 20.f, 40.f };
        for (std::size_t i = 0; i < depths.size(); ++i)
        {
            auto* particle = particles->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(osg::Vec3f(10.f * (i + 1), 0.f, -depths[i]));
            particle->setVelocity(osg::Vec3f(0.f, 0.f, depths[i]));
            particle->setLifeTime(i == 0 || i == 4 ? 0.5f : 100.f);
        }
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *particles);
        ASSERT_NE(storage, nullptr);
        const auto owner = particles->getSimulation();
        ASSERT_NE(owner, nullptr);
        std::size_t frame = 0;
        const auto read = [&](SceneUtil::ParticleSnapshot& snapshot) {
            GpuScene::ParticleReadback request;
            request.mCommands.push_back({ storage, particles->sealSimulation() });
            value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(request);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            snapshot = request.mSnapshots[0].mParticles;
        };
        const std::array<std::array<float, 5>, 3> expected{ std::array<float, 5>{ 20.f, 40.f, 10.f, 50.f, 30.f },
            std::array<float, 5>{ 20.f, 40.f, 10.f, 50.f, 30.f },
            std::array<float, 5>{ 20.f, 40.f, 30.f, 10.f, 50.f } };
        for (std::size_t phase = 0; phase < expected.size(); ++phase)
        {
            SCOPED_TRACE(phase);
            updateParticleSort(*particles, osg::Matrix::identity(), phase == 1 ? 1.0 : 0.0);
            SceneUtil::ParticleSnapshot snapshot;
            read(snapshot);
            ASSERT_EQ(snapshot.mStates.size(), 5u);
            const std::vector<std::uint32_t> free
                = phase == 2 ? std::vector<std::uint32_t>{ 3, 4 } : std::vector<std::uint32_t>{};
            EXPECT_EQ(snapshot.mFree, free);
            for (std::size_t rank = 0; rank < snapshot.mStates.size(); ++rank)
            {
                SCOPED_TRACE(rank);
                const auto& state = snapshot.mStates[rank];
                EXPECT_FLOAT_EQ(state.mPositionAge.x(), expected[phase][rank]);
                EXPECT_FLOAT_EQ(state.mPositionAge.w(), phase == 0 ? 0.f : 1.f);
                if (phase == 2 && rank >= 3)
                {
                    EXPECT_LE(state.mAngleAlive.w(), 0.f);
                    EXPECT_GT(state.mCurrent.w(), std::numeric_limits<float>::max());
                }
                else
                {
                    EXPECT_FLOAT_EQ(state.mAngleAlive.w(), 1.f);
                    EXPECT_FLOAT_EQ(state.mCurrent.w(), phase == 0 ? 10.f * (rank + 1) : 0.f);
                }
            }
        }
        for (const float x : { 60.f, 70.f })
        {
            SceneUtil::ParticleStep birth;
            birth.mAction = SceneUtil::ParticleAction::Spawn;
            birth.mCount = 1;
            birth.mTransform.makeIdentity();
            birth.mBoxMin.set(x, 0.f, 0.f, 0.f);
            birth.mBoxMax = birth.mBoxMin;
            birth.mSpeedLife.set(0.f, 0.f, 100.f, 0.f);
            birth.mTemplate = SceneUtil::packParticle(particles->getDefaultParticleTemplate());
            owner->addStep(birth);
        }
        updateParticleSort(*particles, osg::Matrix::identity(), 0.0);
        SceneUtil::ParticleSnapshot reborn;
        read(reborn);
        ASSERT_EQ(reborn.mStates.size(), 5u);
        EXPECT_TRUE(reborn.mFree.empty());
        const std::array<float, 5> reused{ 20.f, 40.f, 30.f, 70.f, 60.f };
        for (std::size_t rank = 0; rank < reused.size(); ++rank)
        {
            EXPECT_FLOAT_EQ(reborn.mStates[rank].mPositionAge.x(), reused[rank]);
            EXPECT_FLOAT_EQ(reborn.mStates[rank].mCurrent.w(), 0.f);
            EXPECT_FLOAT_EQ(reborn.mStates[rank].mAngleAlive.w(), 1.f);
        }
        particles->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        updateParticleSort(*particles, osg::Matrix::translate(0.0, 0.0, -50.0), 0.0);
        SceneUtil::ParticleSnapshot unsorted;
        read(unsorted);
        ASSERT_EQ(unsorted.mStates.size(), 5u);
        EXPECT_TRUE(unsorted.mFree.empty());
        for (std::size_t rank = 0; rank < reused.size(); ++rank)
        {
            EXPECT_FLOAT_EQ(unsorted.mStates[rank].mPositionAge.x(), reused[rank]);
            EXPECT_FLOAT_EQ(unsorted.mStates[rank].mCurrent.w(), 0.f);
        }
        EXPECT_EQ(particles->getSimulation(), owner);
        EXPECT_EQ(particles->numParticles(), 0);
        particles->stopSimulation(unsorted);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        ASSERT_EQ(particles->numParticles(), 5);
        EXPECT_EQ(particles->numDeadParticles(), 0);
        for (std::size_t rank = 0; rank < reused.size(); ++rank)
            EXPECT_FLOAT_EQ(particles->getParticle(static_cast<int>(rank))->getPosition().x(), reused[rank]);
    }

    TEST_F(MWRenderGpuSceneVk, samples_sparse_particle_slots)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        device.mParticles.mHost = true;
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageParticleView]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        auto gpu = makeParticles(*material, 0.25f, 1.f);
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setQuota(5);
            system->setLevelOfDetail(2);
            ASSERT_EQ(system->getSortMode(), osgParticle::ParticleSystem::NO_SORT);
            for (unsigned int i = 0; i < 3; ++i)
            {
                auto* particle = system->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(osg::Vec3f(i * 10.f, 0.f, -20.f));
                particle->setVelocity(osg::Vec3f());
                const osg::Vec4f color(i == 1 ? 1.f : 0.f, i == 2 ? 1.f : 0.f, 0.f, 0.25f);
                particle->setColorRange(osgParticle::rangev4(color, color));
            }
            system->destroyParticle(0);
            osg::NodeVisitor visitor;
            system->update(0.25, visitor);
        }
        std::vector<SceneUtil::ParticleQuad> expected;
        cpu->appendQuads(expected, osg::Matrix::identity(), 1);
        ASSERT_EQ(expected.size(), 1u);
        ASSERT_FLOAT_EQ(expected[0].mPosition.x(), 20.f);
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
        ASSERT_NE(storage, nullptr);
        EXPECT_EQ(gpu->numParticles(), 0);
        ASSERT_NE(gpu->getSimulation(), nullptr);
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storage, gpu->sealSimulation() });
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        ASSERT_EQ(request.mSnapshots.size(), 1u);
        const auto& snapshot = request.mSnapshots[0].mParticles;
        ASSERT_EQ(snapshot.mStates.size(), 3u);
        EXPECT_EQ(snapshot.mFree, std::vector<std::uint32_t>({ 0 }));
        const auto view = gpu->particleView(osg::Matrix::identity(), 1);
        ASSERT_EQ(view.mDetail, 2u);
        ASSERT_EQ(view.mSort, 0u);
        using Params = GpuSceneVkFixture::ParticleViewParams;
        std::array<SceneUtil::ParticleQuad, 5> blank{};
        blank.front().mPosition.x() = 123.f;
        blank.back().mPosition.x() = 456.f;
        value.mRing->begin(1);
        ASSERT_NE(device.stream(device.mView, &view, sizeof(view)), 0u);
        ASSERT_NE(device.stream(device.mParticles, blank.data(), sizeof(blank)), 0u);
        device.barrier();
        const Params params{ storage->mAddress, device.mView.mAddress,
            storage->mAddress + 5 * sizeof(SceneUtil::ParticleState), device.mParticles.mAddress, 5, 1 };
        ASSERT_TRUE(GpuSceneVkFixture::dispatchParticleView(device, params, 1));
        device.barrier();
        value.mRing->submit({}, {});
        value.mRing->waitAll();
        const auto actual = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 1, 3);
        EXPECT_FLOAT_EQ(actual[0].mXAxis.length2() + actual[0].mYAxis.length2(), 0.f);
        EXPECT_FLOAT_EQ(actual[0].mColor.a(), 0.f);
        EXPECT_NEAR((actual[1].mPosition - expected[0].mPosition).length(), 0.f, 0.0001f);
        EXPECT_NEAR((actual[1].mColor - expected[0].mColor).length(), 0.f, 0.0001f);
        EXPECT_NEAR((actual[1].mXAxis - expected[0].mXAxis).length(), 0.f, 0.0001f);
        EXPECT_NEAR((actual[1].mYAxis - expected[0].mYAxis).length(), 0.f, 0.0001f);
        EXPECT_FLOAT_EQ(actual[2].mXAxis.length2() + actual[2].mYAxis.length2(), 0.f);
        EXPECT_FLOAT_EQ(actual[2].mColor.a(), 0.f);
        const auto entire = mapArena<SceneUtil::ParticleQuad>(value, device.mParticles, 0, blank.size());
        EXPECT_FLOAT_EQ(entire.front().mPosition.x(), 123.f);
        EXPECT_FLOAT_EQ(entire.back().mPosition.x(), 456.f);
        gpu->stopSimulation(snapshot);
        EXPECT_EQ(gpu->getSimulation(), nullptr);
        ASSERT_EQ(gpu->numParticles(), 3);
        EXPECT_EQ(gpu->numDeadParticles(), 1);
        EXPECT_FALSE(gpu->getParticle(0)->isAlive());
        EXPECT_FLOAT_EQ(gpu->getParticle(2)->getPosition().x(), 20.f);
    }

    TEST_F(MWRenderGpuSceneVk, preserves_explicit_particle_commands)
    {
        Device& value = shared();
        Scene scene(value);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        auto gpu = makeParticles(*material, 0.25f, 1.f);
        constexpr unsigned int gridCapacity = 4097;
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setQuota(gridCapacity);
            auto& model = system->getDefaultParticleTemplate();
            model = NifOsg::ParticleAgeSetter(0.375f);
            model.setLifeTime(100.0);
            model.setSizeRange(osgParticle::rangef(2.f, 7.f));
            model.setAlphaRange(osgParticle::rangef(0.75f, 0.25f));
            model.setColorRange(
                osgParticle::rangev4(osg::Vec4f(1.f, 0.5f, 0.25f, 0.5f), osg::Vec4f(0.25f, 0.5f, 1.f, 0.25f)));
        }
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
        ASSERT_NE(storage, nullptr);
        const auto owner = gpu->getSimulation();
        ASSERT_NE(owner, nullptr);
        ASSERT_EQ(owner->getCapacity(), gridCapacity);
        unsigned int frame = 0;
        bool gridEligible = false;
        SceneUtil::ParticleSnapshot snapshot;
        const auto read = [&](std::initializer_list<float> positions, std::initializer_list<std::uint32_t> free) {
            SCOPED_TRACE(frame);
            GpuScene::ParticleReadback request;
            const auto batch = gpu->sealSimulation();
            if (!batch.mSteps.empty())
            {
                const auto& last = batch.mSteps.back();
                gridEligible = gridEligible || (last.mAction == SceneUtil::ParticleAction::Update && last.mCount == 0);
            }
            request.mCommands.push_back({ storage, batch });
            value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(request);
            ASSERT_EQ(request.mSnapshots.size(), 1u);
            snapshot = request.mSnapshots[0].mParticles;
            ASSERT_EQ(snapshot.mStates.size(), positions.size());
            ASSERT_EQ(cpu->numParticles(), static_cast<int>(positions.size()));
            EXPECT_EQ(snapshot.mFree, std::vector<std::uint32_t>(free));
            EXPECT_EQ(cpu->numDeadParticles(), static_cast<int>(free.size()));
            EXPECT_EQ(gpu->getSimulation(), owner);
            EXPECT_EQ(gpu->numParticles(), 0);
            std::size_t rank = 0;
            for (const float x : positions)
            {
                SCOPED_TRACE(rank);
                ASSERT_FLOAT_EQ(cpu->getParticle(static_cast<int>(rank))->getPosition().x(), x);
                EXPECT_FLOAT_EQ(snapshot.mStates[rank].mPositionAge.x(), x);
                auto expected = SceneUtil::packParticle(*cpu->getParticle(static_cast<int>(rank)));
                expected.mAngleAlive.w() = expected.mAngleAlive.w() > 0.f ? 1.f : 0.f;
                std::array<float, sizeof(SceneUtil::ParticleState) / sizeof(float)> expectedWords;
                std::array<float, sizeof(SceneUtil::ParticleState) / sizeof(float)> actualWords;
                std::memcpy(expectedWords.data(), &expected, sizeof(expected));
                std::memcpy(actualWords.data(), &snapshot.mStates[rank], sizeof(expected));
                for (std::size_t word = 0; word < expectedWords.size(); ++word)
                {
                    SCOPED_TRACE(word);
                    EXPECT_FLOAT_EQ(actualWords[word], expectedWords[word]);
                }
                ++rank;
            }
        };
        const auto emit = [&](float x, float z, unsigned int maximum = 2) {
            const osg::Vec3f position(x, 0.f, z);
            const osg::Vec3f angle(0.f, 0.f, x * 0.01f);
            if (maximum != 0)
            {
                if (cpu->numParticles() - cpu->numDeadParticles() > static_cast<int>(maximum))
                {
                    int oldest = -1;
                    double age = 0.0;
                    for (int rank = 0; rank < cpu->numParticles(); ++rank)
                    {
                        const auto* particle = cpu->getParticle(rank);
                        if (particle->isAlive() && (oldest == -1 || particle->getAge() > age))
                        {
                            oldest = rank;
                            age = particle->getAge();
                        }
                    }
                    if (oldest != -1)
                        cpu->reuseParticle(oldest);
                }
                auto* particle = cpu->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(position);
                particle->setAngle(angle);
            }
            osgParticle::Particle model = gpu->getDefaultParticleTemplate();
            model.setPosition(position);
            model.setAngle(angle);
            SceneUtil::ParticleStep command;
            command.mAction = SceneUtil::ParticleAction::Emit;
            command.mCount = maximum;
            command.mTemplate = SceneUtil::packParticle(model);
            owner->addStep(command);
            EXPECT_EQ(gpu->getSimulation(), owner);
            EXPECT_EQ(gpu->numParticles(), 0);
        };
        const auto clear = [&] {
            for (int rank = 0; rank < cpu->numParticles(); ++rank)
                cpu->destroyParticle(rank);
            SceneUtil::ParticleStep command;
            command.mAction = SceneUtil::ParticleAction::Clear;
            owner->addStep(command);
            EXPECT_EQ(gpu->getSimulation(), owner);
            EXPECT_EQ(gpu->numParticles(), 0);
        };
        emit(10.f, -30.f);
        emit(20.f, -10.f);
        emit(30.f, -20.f);
        ASSERT_NO_FATAL_FAILURE(read({ 10.f, 20.f, 30.f }, {}));
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
            updateParticleSort(*system, osg::Matrix::identity(), 1.0);
            system->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        }
        ASSERT_NO_FATAL_FAILURE(read({ 20.f, 30.f, 10.f }, {}));
        emit(40.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 30.f, 10.f }, {}));
        emit(50.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 50.f, 10.f }, {}));
        clear();
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 50.f, 10.f }, {}));
        for (const auto& particle : snapshot.mStates)
        {
            EXPECT_FLOAT_EQ(particle.mAngleAlive.w(), 1.f);
            EXPECT_FLOAT_EQ(particle.mAngularVelocity.w(), 1.f);
        }
        emit(60.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 50.f, 60.f }, {}));
        const auto update = [&] {
            osg::NodeVisitor visitor;
            cpu->update(0.0, visitor);
            gpu->update(0.0, visitor);
        };
        update();
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 50.f, 60.f }, { 0, 1 }));
        emit(70.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 40.f, 70.f, 60.f }, { 0 }));
        emit(80.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 70.f, 60.f }, {}));
        clear();
        update();
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 70.f, 60.f }, { 0, 1, 2 }));
        emit(90.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 70.f, 90.f }, { 0, 1 }));
        cpu->getDefaultParticleTemplate().kill();
        gpu->getDefaultParticleTemplate().kill();
        emit(100.f, 0.f);
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 100.f, 90.f }, { 0 }));
        EXPECT_FLOAT_EQ(snapshot.mStates[1].mAngleAlive.w(), 1.f);
        EXPECT_FLOAT_EQ(snapshot.mStates[1].mAngularVelocity.w(), 1.f);
        update();
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 100.f, 90.f }, { 0, 1 }));
        emit(110.f, 0.f, 0);
        ASSERT_NO_FATAL_FAILURE(read({ 80.f, 100.f, 90.f }, { 0, 1 }));
        gpu->stopSimulation(snapshot);
        EXPECT_EQ(gpu->getSimulation(), nullptr);
        ASSERT_EQ(gpu->numParticles(), 3);
        EXPECT_EQ(gpu->numDeadParticles(), 2);
        EXPECT_EQ(gpu->createParticle(nullptr), gpu->getParticle(1));
        EXPECT_TRUE(gridEligible);
    }

    void checkRippleBirths(Device& value, unsigned int mode)
    {
        const bool forceCpu = mode == 0;
        ScopedFallback fallback;
        Fallback::Map::init({
            { "Water_MaxNumberRipples", "2" },
            { "Water_RippleFrameCount", "0" },
            { "Water_RippleLifetime", "4.0" },
            { "Water_RippleRotSpeed", "0.0" },
            { "Water_RippleTexture", "ripple" },
        });
        std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({});
        ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(vfs.get(), 1.0, &encoder.getStatelessEncoder());
        const auto shaderPath = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
        auto& shaders = resources.getSceneManager()->getShaderManager();
        shaders.setShaderPath(shaderPath);
        auto defines = TestingOpenMW::collectVulkanDefaults(shaderPath);
        shaders.setGlobalDefines(defines);
        Scene scene(value);
        if (forceCpu)
            GpuSceneVkFixture::device(*scene.mScene).mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        osg::ref_ptr<osg::Program> program = makeParticleProgram(scene);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        auto simulation = std::make_unique<RippleSimulation>(root, &resources);
        osg::PositionAttitudeTransform* rippleRoot = nullptr;
        for (unsigned int i = 0; i < root->getNumChildren(); ++i)
            if (root->getChild(i)->getName() == "Ripple Root")
                rippleRoot = dynamic_cast<osg::PositionAttitudeTransform*>(root->getChild(i));
        ASSERT_NE(rippleRoot, nullptr);
        osg::ref_ptr<SceneUtil::ParticleSystem> particles;
        for (unsigned int i = 0; i < rippleRoot->getNumChildren(); ++i)
            if (auto* candidate = dynamic_cast<SceneUtil::ParticleSystem*>(rippleRoot->getChild(i)))
                particles = candidate;
        ASSERT_NE(particles, nullptr);
        EXPECT_EQ(dynamic_cast<NifOsg::ParticleSystem*>(particles.get()), nullptr);
        EXPECT_EQ(particles->getParticleAlignment(), osgParticle::ParticleSystem::FIXED);
        particles->setCullingActive(false);
        osgParticle::Particle& particle = particles->getDefaultParticleTemplate();
        particle.setShape(osgParticle::Particle::QUAD);
        particle.setSizeRange(osgParticle::rangef(4.f, 4.f));
        particle.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        particle.setColorRange(
            osgParticle::rangev4(osg::Vec4f(1.f, 1.f, 1.f, 0.25f), osg::Vec4f(1.f, 1.f, 1.f, 0.25f)));
        osg::StateSet* state = rippleRoot->getOrCreateStateSet();
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 0.25f));
        material->setVertexColorMode(SceneUtil::VertexColorModes::Diffuse);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->setAttributeAndModes(program, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->addUniform(new osg::Uniform("alpha", 1.f));
        state->addUniform(new osg::Uniform("actorFade", 1.f));
        state->addUniform(new osg::Uniform("alphaRef", 0.f));
        state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setRenderBinDetails(0, "DepthSortedBin");
        simulation->setWaterHeight(7.f);
        simulation->setGpuScene(scene.mScene.get());
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        bool admitted = false;
        bool handoff = false;
        const auto ownership = [&] {
            if (forceCpu || handoff)
                EXPECT_EQ(particles->getSimulation(), nullptr);
            else
            {
                const auto gpu = particles->getSimulation();
                EXPECT_NE(gpu, nullptr);
                EXPECT_EQ(particles->numParticles(), 0);
                if (gpu != nullptr)
                {
                    EXPECT_EQ(gpu->getCapacity(), 3u);
                }
            }
        };
        const auto emit = [&](float x) {
            simulation->emitRipple(osg::Vec3f(x, 0.f, 7.f));
            if (admitted)
                ownership();
        };
        const auto snapshot = [&] {
            if (const auto gpu = particles->getSimulation())
                return gpu->mReadback();
            SceneUtil::ParticleSnapshot result;
            SceneUtil::ParticleSystem::ScopedReadLock lock(*particles->getReadWriteMutex());
            for (int i = 0; i < particles->numParticles(); ++i)
                result.mStates.push_back(SceneUtil::packParticle(*particles->getParticle(i)));
            return result;
        };
        const auto positions = [&](std::initializer_list<float> expected) {
            std::vector<float> actual;
            for (const auto& item : snapshot().mStates)
                if (item.mAngleAlive.w() > 0.f)
                {
                    actual.push_back(item.mPositionAge.x());
                    EXPECT_FLOAT_EQ(item.mPositionAge.y(), 0.f);
                    EXPECT_FLOAT_EQ(item.mPositionAge.z(), 0.f);
                }
            std::sort(actual.begin(), actual.end());
            std::vector<float> wanted(expected);
            std::sort(wanted.begin(), wanted.end());
            EXPECT_EQ(actual, wanted);
        };
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };

        emit(-60.f);
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        expectWorldAlpha(render(2, 0.1), -60.f, 0.f, 0.25f);
        admitted = true;
        ownership();
        emit(-20.f);
        emit(20.f);
        render(3, 0.1);
        positions({ -60.f, -20.f, 20.f });
        ownership();
        emit(60.f);
        const auto replaced = render(4, 0.1);
        positions({ -20.f, 20.f, 60.f });
        expectWorldAlpha(replaced, -60.f, 0.f, 0.73f);
        expectWorldAlpha(replaced, 60.f, 0.f, 0.25f);
        emit(-60.f);
        render(5, 0.1);
        positions({ -60.f, -20.f, 20.f });
        ownership();

        simulation->clear();
        ownership();
        emit(40.f);
        const auto pending = snapshot();
        ASSERT_EQ(pending.mStates.size(), 3u);
        EXPECT_EQ(std::count_if(pending.mStates.begin(), pending.mStates.end(),
                      [](const auto& item) { return item.mAngleAlive.w() > 0.f; }),
            3);
        EXPECT_EQ(std::count_if(pending.mStates.begin(), pending.mStates.end(),
                      [](const auto& item) { return item.mAngleAlive.w() > 0.f && item.mAngularVelocity.w() != 0.f; }),
            2);
        positions({ -20.f, 20.f, 40.f });
        const auto cleared = render(6, 0.2);
        positions({ 40.f });
        expectWorldAlpha(cleared, -20.f, 0.f, 0.73f);
        expectWorldAlpha(cleared, 20.f, 0.f, 0.73f);
        expectWorldAlpha(cleared, 40.f, 0.f, 0.25f);
        const auto mixed = snapshot();
        ASSERT_EQ(mixed.mStates.size(), 3u);
        if (!forceCpu)
        {
            EXPECT_EQ(mixed.mFree, (std::vector<std::uint32_t>{ 1, 2 }));
        }
        if (mode == 2)
        {
            scene.mScene->setEnabled(false);
            handoff = true;
            ownership();
            EXPECT_EQ(particles->numParticles(), 3);
            EXPECT_EQ(particles->numDeadParticles(), 2);
        }
        emit(-40.f);
        emit(0.f);
        const auto reused = snapshot();
        ASSERT_EQ(reused.mStates.size(), 3u);
        EXPECT_FLOAT_EQ(reused.mStates[0].mPositionAge.x(), 40.f);
        EXPECT_FLOAT_EQ(reused.mStates[1].mPositionAge.x(), 0.f);
        EXPECT_FLOAT_EQ(reused.mStates[2].mPositionAge.x(), -40.f);
        if (mode == 2)
        {
            scene.mScene->setEnabled(true);
            simulation->setGpuScene(scene.mScene.get());
            handoff = false;
        }
        render(7, 0.2);
        positions({ -40.f, 0.f, 40.f });
        simulation->clear();
        ownership();
        render(8, 0.2);
        positions({});
        ownership();
        const auto dead = snapshot();
        ASSERT_EQ(dead.mStates.size(), 3u);
        if (!forceCpu)
        {
            EXPECT_EQ(dead.mFree, (std::vector<std::uint32_t>{ 0, 1, 2 }));
        }
        if (mode == 2)
        {
            scene.mScene->setEnabled(false);
            handoff = true;
            ownership();
            EXPECT_EQ(particles->numParticles(), 3);
            EXPECT_EQ(particles->numDeadParticles(), 3);
        }
        emit(-60.f);
        emit(-20.f);
        emit(20.f);
        emit(60.f);
        if (mode == 2)
        {
            positions({ -60.f, -20.f, 60.f });
            scene.mScene->setEnabled(true);
            simulation->setGpuScene(scene.mScene.get());
            handoff = false;
        }
        cullFrame(*root, *view, 9, 0.2);
        scene.mScene->discardFrame(9);
        const auto replayed = render(10, 0.3);
        positions({ -60.f, -20.f, 60.f });
        expectWorldAlpha(replayed, -60.f, 0.f, 0.25f);
        expectWorldAlpha(replayed, -20.f, 0.f, 0.25f);
        expectWorldAlpha(replayed, 20.f, 0.f, 0.73f);
        expectWorldAlpha(replayed, 60.f, 0.f, 0.25f);
        render(11, 0.3);
        positions({ -60.f, -20.f, 60.f });
        ownership();
        simulation->setWaterHeight(17.f);
        simulation->emitRipple(osg::Vec3f(0.f, 0.f, 50.f));
        cullFrame(*root, *view, 12, 0.3);
        scene.mScene->sealFrame(12);
        const auto dynamic = GpuSceneVkFixture::dynamics(*scene.mScene, 12);
        ASSERT_EQ(dynamic.size(), 1u);
        EXPECT_NEAR(dynamic.front().mWorld.getTrans().z(), 17.f, 0.0001f);
        renderScene(value, scene, *view, 12, 12 % Vulkan::sFramesInFlight);
        positions({ -60.f, -20.f, 60.f });
        render(13, 4.5);
        render(14, 4.6);
        positions({});
    }

    TEST_F(MWRenderGpuSceneVk, cpu_ripple_births)
    {
        Device& value = shared();
        checkRippleBirths(value, 0);
    }

    TEST_F(MWRenderGpuSceneVk, spawns_gpu_ripples)
    {
        Device& value = shared();
        checkRippleBirths(value, 1);
    }

    TEST_F(MWRenderGpuSceneVk, restores_ripple_slots)
    {
        Device& value = shared();
        checkRippleBirths(value, 2);
    }

    void checkRippleAnimation(Device& value, bool forceCpu, unsigned int removal)
    {
        SCOPED_TRACE(::testing::Message() << "cpu=" << forceCpu << " removal=" << removal);
        ScopedFallback fallback;
        Fallback::Map::init({
            { "Water_MaxNumberRipples", "2" },
            { "Water_RippleFrameCount", "4" },
            { "Water_RippleLifetime", "1.0" },
            { "Water_RippleRotSpeed", "0.5" },
            { "Water_RippleTexture", "ripple" },
        });
        std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({});
        ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(vfs.get(), 1.0, &encoder.getStatelessEncoder());
        const auto shaderPath = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
        auto& shaders = resources.getSceneManager()->getShaderManager();
        shaders.setShaderPath(shaderPath);
        auto defines = TestingOpenMW::collectVulkanDefaults(shaderPath);
        shaders.setGlobalDefines(defines);
        Scene scene(value);
        if (forceCpu)
            GpuSceneVkFixture::device(*scene.mScene).mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["disableNormals"] = "1";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["particle"] = "1";
        object.mDefines["particleOcclusion"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["softParticles"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::Group* root = scene.mScene->getNode();
        auto simulation = std::make_unique<RippleSimulation>(root, &resources);
        osg::PositionAttitudeTransform* rippleRoot = nullptr;
        for (unsigned int i = 0; i < root->getNumChildren(); ++i)
            if (root->getChild(i)->getName() == "Ripple Root")
                rippleRoot = dynamic_cast<osg::PositionAttitudeTransform*>(root->getChild(i));
        ASSERT_NE(rippleRoot, nullptr);
        osg::ref_ptr<SceneUtil::ParticleSystem> particles;
        for (unsigned int i = 0; i < rippleRoot->getNumChildren(); ++i)
            if (auto* candidate = dynamic_cast<SceneUtil::ParticleSystem*>(rippleRoot->getChild(i)))
                particles = candidate;
        ASSERT_NE(particles, nullptr);
        ASSERT_EQ(typeid(*particles), typeid(SceneUtil::ParticleSystem));
        particles->setCullingActive(false);
        auto* flip = dynamic_cast<NifOsg::FlipController*>(rippleRoot->getUpdateCallback());
        ASSERT_NE(flip, nullptr);
        ASSERT_EQ(flip->getTextures().size(), 4u);
        const std::array<unsigned char, 4> alphas{ 255, 128, 64, 192 };
        for (std::size_t i = 0; i < alphas.size(); ++i)
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE);
            image->data()[0] = image->data()[1] = image->data()[2] = 255;
            image->data()[3] = alphas[i];
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
            texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
            texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
            flip->getTextures()[i] = texture;
        }
        osg::StateSet* state = rippleRoot->getOrCreateStateSet();
        state->setTextureAttribute(0, flip->getTextures()[0], osg::StateAttribute::ON);
        state->setAttributeAndModes(program, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->addUniform(new osg::Uniform("diffuseMap", 0));
        state->addUniform(new osg::Uniform("alpha", 1.f));
        state->addUniform(new osg::Uniform("actorFade", 1.f));
        state->addUniform(new osg::Uniform("alphaRef", 0.f));
        state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        state->setRenderBinDetails(0, "DepthSortedBin");
        simulation->setGpuScene(scene.mScene.get());
        simulation->emitRipple(osg::Vec3f(0.f, 0.f, 0.f));
        ASSERT_EQ(particles->numParticles(), 1);
        osgParticle::Particle expected = *particles->getParticle(0);
        const float initialAngle = expected.getAngle().z();
        osg::observer_ptr<osg::Node> removedRoot = rippleRoot;
        osg::observer_ptr<SceneUtil::ParticleSystem> retired = particles;
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto ownership = [&] {
            if (forceCpu)
                EXPECT_EQ(particles->getSimulation(), nullptr);
            else
            {
                ASSERT_NE(particles->getSimulation(), nullptr);
                EXPECT_EQ(particles->getSimulation()->getCapacity(), 3u);
                EXPECT_EQ(particles->numParticles(), 0);
            }
        };
        const auto compare = [&] {
            SceneUtil::ParticleSnapshot snapshot;
            if (const auto gpu = particles->getSimulation())
                snapshot = gpu->mReadback();
            else
            {
                SceneUtil::ParticleSystem::ScopedReadLock lock(*particles->getReadWriteMutex());
                ASSERT_EQ(particles->numParticles(), 1);
                snapshot.mStates.push_back(SceneUtil::packParticle(*particles->getParticle(0)));
            }
            ASSERT_EQ(snapshot.mStates.size(), 1u);
            const auto packed = SceneUtil::packParticle(expected);
            const auto& actual = snapshot.mStates.front();
            EXPECT_NEAR(actual.mPositionAge.w(), packed.mPositionAge.w(), 0.00001f);
            EXPECT_NEAR(actual.mCurrent.x(), packed.mCurrent.x(), 0.00001f);
            EXPECT_NEAR(actual.mCurrent.y(), packed.mCurrent.y(), 0.00001f);
            EXPECT_NEAR(actual.mAngleAlive.z(), packed.mAngleAlive.z(), 0.00001f);
            EXPECT_EQ(actual.mColor, packed.mColor);
            EXPECT_EQ(actual.mAngleAlive.w() > 0.f, packed.mAngleAlive.w() > 0.f);
        };
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        if (removal != 2)
        {
            if (removal == 1)
                particles->setNodeMask(0);
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
            particles->setNodeMask(~0u);
        }
        if (removal != 0)
        {
            simulation.reset();
            rippleRoot = nullptr;
            EXPECT_FALSE(removedRoot.valid());
        }
        if (removal == 2)
        {
            cullFrame(*root, *view, 1, 0.0);
            scene.mScene->discardFrame(1);
        }
        const auto first = render(2, 0.1);
        if (removal == 0)
        {
            EXPECT_EQ(rippleRoot->getStateSet()->getTextureAttribute(0, osg::StateAttribute::TEXTURE),
                flip->getTextures()[1].get());
        }
        ASSERT_TRUE(expected.update(0.1, false));
        ASSERT_NO_FATAL_FAILURE(ownership());
        ASSERT_NO_FATAL_FAILURE(compare());
        EXPECT_FLOAT_EQ(expected.getCurrentSize(), 15.f);
        EXPECT_NEAR(expected.getAngle().z(), initialAngle + 0.05f, 0.00001f);
        expectWorldAlpha(first, 0.f, 0.f, 0.7f * 128.f / 255.f);
        expectWorldAlpha(first, 25.f, 0.f, 0.73f);
        if (removal == 0)
        {
            simulation.reset();
            rippleRoot = nullptr;
            EXPECT_FALSE(removedRoot.valid());
        }
        cullFrame(*root, *view, 3, 0.2);
        scene.mScene->sealFrame(3);
        cullFrame(*root, *view, 4, 0.28);
        scene.mScene->sealFrame(4);
        const auto second = renderScene(value, scene, *view, 3, 3 % Vulkan::sFramesInFlight);
        ASSERT_TRUE(expected.update(0.1, false));
        EXPECT_NEAR(expected.getCurrentSize(), 31.5f, 0.00001f);
        expectWorldAlpha(second, 0.f, 0.f, 0.7f * expected.getCurrentAlpha() * 64.f / 255.f);
        expectWorldAlpha(second, 25.f, 0.f, 0.7f * expected.getCurrentAlpha() * 64.f / 255.f);
        const auto third = renderScene(value, scene, *view, 4, 4 % Vulkan::sFramesInFlight);
        ASSERT_TRUE(expected.update(0.08, false));
        EXPECT_NEAR(expected.getCurrentSize(), 48.f, 0.00001f);
        EXPECT_NEAR(expected.getAngle().z(), initialAngle + 0.14f, 0.00001f);
        expectWorldAlpha(third, 0.f, 0.f, 0.7f * expected.getCurrentAlpha() * 192.f / 255.f);
        ASSERT_NO_FATAL_FAILURE(ownership());
        ASSERT_NO_FATAL_FAILURE(compare());
        render(5, 1.2);
        const auto dead = render(6, 1.3);
        expectWorldAlpha(dead, 0.f, 0.f, 0.73f);
        expectWorldAlpha(dead, 25.f, 0.f, 0.73f);
        particles = nullptr;
        for (unsigned int frame = 7; frame != 7 + Vulkan::sFramesInFlight * 3; ++frame)
            expectWorldAlpha(render(frame, 1.3 + frame * 0.01), 0.f, 0.f, 0.73f);
        EXPECT_FALSE(retired.valid());
    }

    TEST_F(MWRenderGpuSceneVk, animates_cpu_ripple_tails)
    {
        Device& value = shared();
        for (unsigned int removal = 0; removal < 3; ++removal)
            ASSERT_NO_FATAL_FAILURE(checkRippleAnimation(value, true, removal));
    }

    TEST_F(MWRenderGpuSceneVk, animates_gpu_ripple_tails)
    {
        Device& value = shared();
        for (unsigned int removal = 0; removal < 3; ++removal)
            ASSERT_NO_FATAL_FAILURE(checkRippleAnimation(value, false, removal));
    }

    TEST_F(MWRenderGpuSceneVk, spawns_vertex_packets)
    {
        Device& value = shared();
        unsigned int frame = 0;
        for (const unsigned int vertexCount : { 1u, 14u })
        {
            SCOPED_TRACE(vertexCount);
            Scene scene(value);
            auto& device = GpuSceneVkFixture::device(*scene.mScene);
            ASSERT_TRUE(device.mRunnable[GpuSceneVkFixture::Device::StageSimulate]);
            const auto material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto cpu = makeParticles(*material, 0.25f, 1.f);
            auto gpu = makeParticles(*material, 0.25f, 1.f);
            for (auto* system : { cpu.get(), gpu.get() })
            {
                system->setQuota(5);
                for (unsigned int i = 0; i < 3; ++i)
                {
                    auto* particle = system->createParticle(nullptr);
                    ASSERT_NE(particle, nullptr);
                    particle->setPosition(osg::Vec3f(100.f + i, 200.f, 300.f));
                }
                osg::NodeVisitor visitor;
                system->destroyParticle(2);
                system->update(0.0, visitor);
                system->destroyParticle(0);
                system->update(0.0, visitor);
                ASSERT_EQ(system->numParticles(), 3);
                ASSERT_EQ(system->numDeadParticles(), 2);
            }
            const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
            ASSERT_NE(storage, nullptr);
            const auto owner = gpu->getSimulation();
            ASSERT_NE(owner, nullptr);
            std::vector<osg::Vec3f> vertices;
            vertices.reserve(vertexCount);
            for (unsigned int i = 0; i < vertexCount; ++i)
                vertices.emplace_back(2.f + i * 2.f, 3.f + i, 4.f - i * 3.f);
            const auto source = vertices;
            osg::ref_ptr<NifOsg::ParticleShooter> shooter
                = new NifOsg::ParticleShooter(3.f, 3.f, 0.7f, 0.f, 1.1f, 0.f, 50.f, 0.f);
            SceneUtil::ParticleStep spawn;
            spawn.mCount = 9;
            spawn.mSeed = 8;
            spawn.mTransform
                = osg::Matrixf::rotate(0.25f, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrixf::translate(4.f, -7.f, 2.f);
            spawn.mTemplate = SceneUtil::packParticle(gpu->getDefaultParticleTemplate());
            shooter->fillStep(spawn);
            owner->addVertices(spawn, vertices);
            const auto first = gpu->sealSimulation();
            ASSERT_EQ(first.mSteps.size(), 1u + (vertexCount + 12u) / 13u);
            EXPECT_EQ(first.mSteps.front().mAction, SceneUtil::ParticleAction::SpawnVertices);
            EXPECT_EQ(std::bit_cast<std::uint32_t>(first.mSteps.front().mBoxMin.w()), vertexCount);
            EXPECT_EQ(owner->lastBirth(), first.mFirst + first.mSteps.size());
            const auto frozen = first.mSteps;
            std::fill(vertices.begin(), vertices.end(), osg::Vec3f(-999.f, -999.f, -999.f));
            vertices.clear();
            vertices.shrink_to_fit();

            for (const unsigned int count : { 1u, 0u })
            {
                auto header = first.mSteps.front();
                header.mCount = count;
                owner->addStep(header);
                for (std::size_t i = 1; i < first.mSteps.size(); ++i)
                {
                    auto payload = first.mSteps[i];
                    payload.mAction = SceneUtil::ParticleAction::Clear;
                    payload.mDt = 99.f;
                    owner->addStep(payload);
                }
            }
            SceneUtil::ParticleStep update;
            update.mAction = SceneUtil::ParticleAction::Update;
            update.mDt = 0.25f;
            owner->addStep(update);
            const auto second = gpu->sealSimulation();
            ASSERT_EQ(first.mSteps.size(), frozen.size());
            EXPECT_EQ(std::memcmp(first.mSteps.data(), frozen.data(), frozen.size() * sizeof(frozen.front())), 0);

            const std::array<unsigned int, 4> selected{ 13, 10, 1, 2 };
            unsigned int born = 0;
            for (unsigned int i = 0; i < spawn.mCount; ++i)
            {
                auto* particle = cpu->createParticle(nullptr);
                if (particle == nullptr)
                    continue;
                ASSERT_LT(born, selected.size());
                particle->setPosition(source[vertexCount == 1 ? 0 : selected[born]]);
                shooter->shoot(particle);
                particle->transformPositionVelocity(osg::Matrix(spawn.mTransform));
                ++born;
            }
            ASSERT_EQ(born, 4u);
            const auto read = [&](const SceneUtil::ParticleBatch& batch) {
                GpuScene::ParticleReadback request;
                request.mCommands.push_back({ storage, batch });
                value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
                scene.mScene->recordParticles(request);
                scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
                value.mRing->waitAll();
                scene.mScene->finishParticles(request);
                ASSERT_EQ(request.mSnapshots.size(), 1u);
                const auto& snapshot = request.mSnapshots.front().mParticles;
                ASSERT_EQ(snapshot.mStates.size(), 5u);
                EXPECT_TRUE(snapshot.mFree.empty());
                ASSERT_EQ(cpu->numParticles(), 5);
                EXPECT_EQ(cpu->numDeadParticles(), 0);
                EXPECT_EQ(gpu->getSimulation(), owner);
                EXPECT_EQ(gpu->numParticles(), 0);
                for (std::size_t rank = 0; rank < snapshot.mStates.size(); ++rank)
                {
                    SCOPED_TRACE(rank);
                    auto expected = SceneUtil::packParticle(*cpu->getParticle(static_cast<int>(rank)));
                    expected.mAngleAlive.w() = expected.mAngleAlive.w() > 0.f ? 1.f : 0.f;
                    std::array<float, sizeof(SceneUtil::ParticleState) / sizeof(float)> actualWords;
                    std::array<float, sizeof(SceneUtil::ParticleState) / sizeof(float)> expectedWords;
                    std::memcpy(actualWords.data(), &snapshot.mStates[rank], sizeof(expected));
                    std::memcpy(expectedWords.data(), &expected, sizeof(expected));
                    for (std::size_t word = 0; word < expectedWords.size(); ++word)
                    {
                        SCOPED_TRACE(word);
                        EXPECT_NEAR(actualWords[word], expectedWords[word], 0.0001f);
                    }
                }
            };
            ASSERT_NO_FATAL_FAILURE(read(first));
            osg::NodeVisitor visitor;
            cpu->update(0.25, visitor);
            ASSERT_NO_FATAL_FAILURE(read(second));
        }
    }

    TEST_F(MWRenderGpuSceneVk, retains_vertex_particle_births)
    {
        Device& value = shared();
        Scene scene(value);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setFlags(Nif::NiParticleSystemController::BSPArrayController_AtVertex);
        effect.mEmitter->setPlacer(nullptr);
        effect.mEmitter->setGeometryEmitterTarget(42);
        osg::ref_ptr<osg::Group> target = new osg::Group;
        target->setUserValue("recordIndex", 42u);
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back(osg::Vec3f(-40.f, 0.f, 0.f));
        geometry->setVertexArray(vertices);
        target->addChild(geometry);
        effect.mRoot->addChild(target);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 0.5);
        scene.mScene->sealFrame(2);
        const auto particles = effect.mParticles;
        const auto simulation = particles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        EXPECT_EQ(particles->numParticles(), 0);
        const auto reader = simulation->mReadback;
        {
            const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
            ASSERT_EQ(sealed.size(), 1u);
            ASSERT_EQ(sealed.front()->mSimulation.size(), 1u);
            const auto& steps = sealed.front()->mSimulation.front().mBatch.mSteps;
            EXPECT_TRUE(std::any_of(steps.begin(), steps.end(),
                [](const auto& step) { return step.mAction == SceneUtil::ParticleAction::SpawnVertices; }));
        }
        (*vertices)[0] = osg::Vec3f(40.f, 0.f, 0.f);
        osg::observer_ptr<osg::Vec3Array> removedVertices = vertices;
        geometry->setVertexArray(nullptr);
        vertices = nullptr;
        effect.mRoot->removeChild(target);
        target = nullptr;
        geometry = nullptr;
        osg::observer_ptr<NifOsg::Emitter> removedEmitter = effect.mEmitter;
        root->removeChild(effect.mRoot);
        effect = {};
        EXPECT_FALSE(removedVertices.valid());
        EXPECT_FALSE(removedEmitter.valid());
        const auto first = renderScene(value, scene, *view, 2, 0);
        expectWorldAlpha(first, -30.f, 0.f, 0.25f);
        expectWorldAlpha(first, 50.f, 0.f, 0.73f);
        const auto born = reader();
        ASSERT_EQ(born.mStates.size(), 1u);
        EXPECT_TRUE(born.mFree.empty());
        EXPECT_NEAR(born.mStates[0].mPositionAge.x(), -30.f, 0.0001f);
        EXPECT_NEAR(born.mStates[0].mPositionAge.w(), 0.5f, 0.0001f);
        EXPECT_NEAR(born.mStates[0].mVelocityLife.x(), 20.f, 0.0001f);
        EXPECT_NEAR(born.mStates[0].mVelocityLife.y(), 0.f, 0.0001f);
        EXPECT_NEAR(born.mStates[0].mVelocityLife.z(), 0.f, 0.0001f);
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        expectWorldAlpha(render(3, 1.0), -20.f, 0.f, 0.25f);
        const auto tail = render(4, 1.5);
        expectWorldAlpha(tail, -10.f, 0.f, 0.25f);
        expectWorldAlpha(tail, -30.f, 0.f, 0.73f);
        expectWorldAlpha(tail, 50.f, 0.f, 0.73f);
        const auto survived = reader();
        ASSERT_EQ(survived.mStates.size(), 1u);
        EXPECT_TRUE(survived.mFree.empty());
        EXPECT_NEAR(survived.mStates[0].mPositionAge.x(), -10.f, 0.0001f);
        EXPECT_NEAR(survived.mStates[0].mPositionAge.w(), 1.5f, 0.0001f);
        EXPECT_EQ(particles->numParticles(), 0);
        EXPECT_EQ(particles->getSimulation(), simulation);
        const auto expired = render(5, 1.75);
        expectWorldAlpha(expired, -10.f, 0.f, 0.73f);
        expectWorldAlpha(expired, -30.f, 0.f, 0.73f);
        expectWorldAlpha(expired, 50.f, 0.f, 0.73f);
    }

    void expectWeatherState(
        const SceneUtil::ParticleState& actual, const osgParticle::Particle& particle, float relativeTolerance = 0.f)
    {
        const auto expected = SceneUtil::packParticle(particle);
        std::array<float, sizeof(expected) / sizeof(float)> actualWords;
        std::array<float, sizeof(expected) / sizeof(float)> expectedWords;
        std::memcpy(actualWords.data(), &actual, sizeof(actual));
        std::memcpy(expectedWords.data(), &expected, sizeof(expected));
        for (std::size_t i = 0; i < actualWords.size(); ++i)
        {
            SCOPED_TRACE(i);
            EXPECT_NEAR(
                actualWords[i], expectedWords[i], std::max(0.0001f, std::abs(expectedWords[i]) * relativeTolerance));
        }
    }

    TEST_F(MWRenderGpuSceneVk, applies_weather_packets)
    {
        Device& value = shared();
        Scene scene(value);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto cpu = makeParticles(*material, 0.25f, 1.f);
        auto gpu = makeParticles(*material, 0.25f, 1.f);
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform;
        const osg::Matrixd world = osg::Matrixd::scale(2.0, 2.0, 2.0) * osg::Matrixd::translate(4.0, -8.0, 12.0);
        root->setMatrix(world);
        root->addChild(cpu);
        root->addChild(gpu);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setViewMatrix(osg::Matrixd::identity());
        osg::ref_ptr<WrapAroundOperator> cpuWrap = new WrapAroundOperator(camera, osg::Vec3f(20.f, 30.f, 40.f));
        osg::ref_ptr<WrapAroundOperator> gpuWrap = new WrapAroundOperator(camera, osg::Vec3f(20.f, 30.f, 40.f));
        auto alpha = std::make_shared<float>(0.8f);
        osg::ref_ptr<WeatherAlphaOperator> cpuAlpha = new WeatherAlphaOperator(alpha, true);
        osg::ref_ptr<WeatherAlphaOperator> gpuAlpha = new WeatherAlphaOperator(alpha, true);
        const osg::Vec3f motion(6.f, -10.f, 4.f);
        const std::array<osg::Vec3f, 8> points{ osg::Vec3f(-10.f, -15.f, -20.f), osg::Vec3f(10.f, 15.f, 20.f),
            osg::Vec3f(-10.001f, -15.001f, -20.001f), osg::Vec3f(10.001f, 15.001f, 20.001f),
            osg::Vec3f(-70.f, -105.f, -140.f), osg::Vec3f(70.f, 105.f, 140.f), osg::Vec3f(-69.75f, 104.75f, -139.75f),
            osg::Vec3f(70.25f, -105.25f, 140.25f) };
        for (auto* system : { cpu.get(), gpu.get() })
        {
            system->setQuota(static_cast<int>(points.size()));
            for (const auto& point : points)
            {
                auto* particle = system->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(osg::Matrixd::inverse(world).preMult(point + motion));
            }
            system->destroyParticle(7);
            osg::NodeVisitor visitor;
            system->update(0.0, visitor);
        }
        const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
        ASSERT_NE(storage, nullptr);
        const auto owner = gpu->getSimulation();
        ASSERT_NE(owner, nullptr);
        camera->setViewMatrix(osg::Matrixd::translate(-motion));
        cpuWrap->setEnabled(false);
        gpuWrap->setEnabled(false);
        cpuWrap->operateParticles(cpu, 0.0);
        gpuWrap->operateParticles(gpu, 0.0);
        cpuAlpha->setEnabled(false);
        gpuAlpha->setEnabled(false);
        cpuAlpha->operateParticles(cpu, 0.0);
        gpuAlpha->operateParticles(gpu, 0.0);
        auto batch = gpu->sealSimulation();
        ASSERT_EQ(batch.mSteps.size(), 2u);
        EXPECT_EQ(batch.mSteps.front().mAction, SceneUtil::ParticleAction::Wrap);
        batch.mSteps.back().mAction = SceneUtil::ParticleAction::Clear;
        const auto read = [&](const SceneUtil::ParticleBatch& commands, unsigned int frame) {
            GpuScene::ParticleReadback request;
            request.mCommands.push_back({ storage, commands });
            value.mRing->begin(frame % Vulkan::sFramesInFlight);
            scene.mScene->recordParticles(request);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            value.mRing->waitAll();
            scene.mScene->finishParticles(request);
            EXPECT_EQ(request.mSnapshots.size(), 1u);
            return request.mSnapshots.empty() ? SceneUtil::ParticleSnapshot{} : request.mSnapshots.front().mParticles;
        };
        auto snapshot = read(batch, 0);
        ASSERT_EQ(snapshot.mStates.size(), points.size());
        ASSERT_EQ(snapshot.mFree, (std::vector<std::uint32_t>{ 7 }));
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            SCOPED_TRACE(i);
            expectWeatherState(snapshot.mStates[i], *cpu->getParticle(static_cast<int>(i)));
        }
        EXPECT_EQ(world.preMult(cpu->getParticle(0)->getPosition()), points[0]);
        EXPECT_EQ(world.preMult(cpu->getParticle(1)->getPosition()), points[1]);

        const osg::Vec3f nextMotion = motion * 2.f;
        cpuWrap->setRange(osg::Vec3f(40.f, 60.f, 40.f));
        gpuWrap->setRange(osg::Vec3f(40.f, 60.f, 40.f));
        camera->setViewMatrix(osg::Matrixd::translate(-nextMotion));
        cpuWrap->operateParticles(cpu, 0.0);
        gpuWrap->operateParticles(gpu, 0.0);
        cpuAlpha->setEnabled(true);
        gpuAlpha->setEnabled(true);
        cpuAlpha->operateParticles(cpu, 0.0);
        gpuAlpha->operateParticles(gpu, 0.0);
        const auto paired = gpu->sealSimulation();
        ASSERT_EQ(paired.mSteps.size(), 3u);
        EXPECT_EQ(paired.mSteps[0].mAction, SceneUtil::ParticleAction::Wrap);
        EXPECT_EQ(paired.mSteps[0].mBoxMin, osg::Vec4f(40.f, 60.f, 40.f, 0.f));
        EXPECT_EQ(paired.mSteps[2].mAction, SceneUtil::ParticleAction::WeatherAlpha);
        snapshot = read(paired, 1);
        ASSERT_EQ(snapshot.mStates.size(), points.size());
        ASSERT_EQ(snapshot.mFree, (std::vector<std::uint32_t>{ 7 }));
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            SCOPED_TRACE(i);
            expectWeatherState(snapshot.mStates[i], *cpu->getParticle(static_cast<int>(i)));
        }
        EXPECT_FLOAT_EQ(snapshot.mStates[0].mSizeAlpha.z(), *alpha * 0.6f);
        EXPECT_FLOAT_EQ(snapshot.mStates[7].mSizeAlpha.z(), 1.f);

        for (bool rain : { true, false })
        {
            SCOPED_TRACE(rain);
            osg::ref_ptr<WeatherAlphaOperator> cpuValue = new WeatherAlphaOperator(alpha, rain);
            osg::ref_ptr<WeatherAlphaOperator> gpuValue = new WeatherAlphaOperator(alpha, rain);
            cpuValue->operateParticles(cpu, 0.0);
            gpuValue->operateParticles(gpu, 0.0);
            snapshot = read(gpu->sealSimulation(), rain ? 2 : 3);
            ASSERT_EQ(snapshot.mStates.size(), points.size());
            for (std::size_t i = 0; i < points.size(); ++i)
                expectWeatherState(snapshot.mStates[i], *cpu->getParticle(static_cast<int>(i)));
            EXPECT_FLOAT_EQ(snapshot.mStates[0].mSizeAlpha.z(), *alpha * (rain ? 0.6f : 1.f));
            EXPECT_FLOAT_EQ(snapshot.mStates[7].mSizeAlpha.z(), 1.f);
        }
        EXPECT_EQ(gpu->numParticles(), 0);
        EXPECT_EQ(gpu->getSimulation(), owner);
    }

    TEST_F(MWRenderGpuSceneVk, spawns_rain_packets)
    {
        Device& value = shared();
        unsigned int frame = 0;
        for (bool relative : { false, true })
        {
            SCOPED_TRACE(relative);
            Scene scene(value);
            const auto material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto cpu = makeParticles(*material, 0.25f, 1.f);
            auto gpu = makeParticles(*material, 0.25f, 1.f);
            for (auto* system : { cpu.get(), gpu.get() })
            {
                system->setQuota(4);
                system->getDefaultParticleTemplate().setLifeTime(7.0);
                system->getDefaultParticleTemplate().setAngle(osg::Vec3f(0.2f, 0.4f, 0.6f));
                for (unsigned int i = 0; i < 3; ++i)
                {
                    auto* particle = system->createParticle(nullptr);
                    ASSERT_NE(particle, nullptr);
                    particle->setPosition(osg::Vec3f(100.f + i, 200.f, 300.f));
                }
                system->destroyParticle(2);
                osg::NodeVisitor visitor;
                system->update(0.0, visitor);
                system->destroyParticle(0);
                system->update(0.0, visitor);
            }
            const auto storage = GpuSceneVkFixture::reserveParticles(*scene.mScene, *gpu);
            ASSERT_NE(storage, nullptr);
            const auto owner = gpu->getSimulation();
            ASSERT_NE(owner, nullptr);
            osg::ref_ptr<RainShooter> shooter = new RainShooter;
            constexpr float speed = 575.f;
            constexpr float wind = 2.4f;
            shooter->setVelocity(speed, wind);
            const osg::Vec3f point(3.f, -5.f, 7.f);
            std::array<SceneUtil::ParticleStep, 2> packet;
            auto& header = packet.front();
            header.mAction = SceneUtil::ParticleAction::SpawnRain;
            header.mCount = 9;
            header.mSeed = 17;
            header.mBoxMin.set(point.x(), point.y(), point.z(), relative ? 1.f : 0.f);
            header.mBoxMax.set(point.x(), point.y(), point.z(), 0.f);
            header.mTransform = osg::Matrixf::scale(2.f, 3.f, 4.f) * osg::Matrixf::translate(4.f, -7.f, 2.f);
            packet.back().mTransform = osg::Matrixf::scale(1.f, 2.f, 3.f) * osg::Matrixf::translate(-8.f, 5.f, -6.f);
            osgParticle::Particle initial = cpu->getDefaultParticleTemplate();
            shooter->shoot(&initial);
            EXPECT_FLOAT_EQ(initial.getVelocity().y(), -speed * wind / 50.f);
            EXPECT_FLOAT_EQ(initial.getVelocity().z(), -speed);
            EXPECT_FLOAT_EQ(initial.getAngle().x(), -std::atan(wind / 50.f));
            EXPECT_NEAR(-initial.getVelocity().z() / Constants::UnitsPerMeter, 8.2153f, 0.0001f);
            EXPECT_NEAR(
                initial.getVelocity().y() / initial.getVelocity().z(), std::tan(-initial.getAngle().x()), 1e-6f);
            osgParticle::Particle calm = initial;
            shooter->setVelocity(speed, 0.f);
            shooter->shoot(&calm);
            EXPECT_FLOAT_EQ(calm.getVelocity().y(), 0.f);
            EXPECT_FLOAT_EQ(calm.getVelocity().z(), -speed);
            EXPECT_FLOAT_EQ(calm.getAngle().x(), 0.f);
            osgParticle::Particle opposite = initial;
            shooter->setVelocity(speed, -wind);
            shooter->shoot(&opposite);
            EXPECT_GT(opposite.getVelocity().y(), 0.f);
            EXPECT_GT(opposite.getAngle().x(), 0.f);
            EXPECT_FLOAT_EQ(opposite.getVelocity().z(), -speed);
            shooter->setVelocity(speed, wind);
            osgParticle::Particle split = initial;
            split.setPosition(point);
            split.update(0.25, false);
            split.update(0.75, false);
            osgParticle::Particle whole = initial;
            whole.setPosition(point);
            whole.update(1.0, false);
            EXPECT_NEAR((split.getPosition() - whole.getPosition()).length(), 0.f, 1e-5f);
            EXPECT_NEAR(split.getPosition().y() - point.y(), -speed * wind / 50.f, 1e-5f);
            EXPECT_NEAR(split.getPosition().z() - point.z(), -speed, 1e-5f);
            header.mTemplate = SceneUtil::packParticle(initial);
            const auto original = packet;
            owner->addPacket(packet, header.mCount);
            for (const float dt : { 0.25f, 0.75f })
            {
                SceneUtil::ParticleStep update;
                update.mDt = dt;
                owner->addStep(update);
            }
            const auto first = gpu->sealSimulation();
            packet.front().mCount = 0;
            packet.back().mAction = SceneUtil::ParticleAction::Clear;
            owner->addPacket(packet);
            const auto second = gpu->sealSimulation();
            EXPECT_EQ(std::memcmp(first.mSteps.data(), original.data(), sizeof(original)), 0);
            std::uint32_t seed = header.mSeed;
            const auto random = [&] {
                seed = seed * 747796405u + 2891336453u;
                const auto word = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
                return static_cast<float>(((word >> 22u) ^ word) >> 8u) / 16777215.f;
            };
            unsigned int born = 0;
            for (unsigned int i = 0; i < original.front().mCount; ++i)
            {
                auto* particle = cpu->createParticle(nullptr);
                if (particle == nullptr)
                    continue;
                particle->setPosition(point);
                shooter->shoot(particle);
                random();
                random();
                random();
                if (relative)
                    particle->transformPositionVelocity(
                        osg::Matrix(original.front().mTransform), osg::Matrix(original.back().mTransform), random());
                else
                    particle->transformPositionVelocity(osg::Matrix(original.front().mTransform));
                ++born;
            }
            osg::NodeVisitor visitor;
            cpu->update(0.25, visitor);
            cpu->update(0.75, visitor);
            ASSERT_EQ(born, 3u);
            for (const auto* batch : { &first, &second })
            {
                GpuScene::ParticleReadback request;
                request.mCommands.push_back({ storage, *batch });
                value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
                scene.mScene->recordParticles(request);
                scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
                value.mRing->waitAll();
                scene.mScene->finishParticles(request);
                ASSERT_EQ(request.mSnapshots.size(), 1u);
                const auto& snapshot = request.mSnapshots.front().mParticles;
                ASSERT_EQ(snapshot.mStates.size(), 4u);
                EXPECT_TRUE(snapshot.mFree.empty());
                for (std::size_t i = 0; i < snapshot.mStates.size(); ++i)
                {
                    SCOPED_TRACE(i);
                    expectWeatherState(snapshot.mStates[i], *cpu->getParticle(static_cast<int>(i)),
                        std::numeric_limits<float>::epsilon());
                }
                EXPECT_EQ(gpu->numParticles(), 0);
                EXPECT_EQ(gpu->getSimulation(), owner);
            }
        }
    }

    void checkWeatherTail(Device& value, bool forceCpu, bool cold)
    {
        SCOPED_TRACE(::testing::Message() << "cpu=" << forceCpu << " cold=" << cold);
        Scene scene(value);
        if (forceCpu)
            GpuSceneVkFixture::device(*scene.mScene).mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->getDefaultParticleTemplate().setLifeTime(1.0);
        auto* initial = effect.mParticles->createParticle(nullptr);
        ASSERT_NE(initial, nullptr);
        initial->setPosition(osg::Vec3f(-40.f, 40.f, 0.f));
        initial->setVelocity(osg::Vec3f(0.f, 4.f, 0.f));
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setViewMatrix(osg::Matrixd::identity());
        auto input = std::make_shared<float>(0.5f);
        osg::ref_ptr<WrapAroundOperator> wrap = new WrapAroundOperator(camera, osg::Vec3f(100.f, 100.f, 100.f));
        osg::ref_ptr<WeatherAlphaOperator> alpha = new WeatherAlphaOperator(input, true);
        effect.mProgram->addOperator(wrap);
        effect.mProgram->addOperator(alpha);
        osg::ref_ptr<osgParticle::ModularProgram> program = effect.mProgram;
        osg::ref_ptr<SceneUtil::ParticleSystem> particles = effect.mParticles;
        osg::ref_ptr<SceneUtil::ParticleSystem> otherParticles = new SceneUtil::ParticleSystem;
        ASSERT_NE(otherParticles->createParticle(nullptr), nullptr);
        osg::ref_ptr<osgParticle::ModularProgram> other = new osgParticle::ModularProgram;
        other->setParticleSystem(otherParticles);
        other->addOperator(alpha);
        osg::ref_ptr<osg::MatrixTransform> owner = new osg::MatrixTransform;
        owner->setMatrix(osg::Matrixd::translate(0.f, 20.f, 0.f));
        owner->addChild(effect.mRoot);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(owner);
        root->addChild(other);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Sky);
        owner->setCullCallback(new osg::NodeCallback);
        osg::ref_ptr<osg::Camera> unrelated = new osg::Camera;
        unrelated->setClearMask(0);
        owner->addChild(unrelated);
        scene.mScene->capture(*owner, GpuProducer::Scene);
        ASSERT_NO_THROW(GpuSceneVkFixture::particleEntry(*scene.mScene, *particles));
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        osg::observer_ptr<osg::Node> removedOwner = owner.get();
        osg::observer_ptr<NifOsg::Emitter> removedEmitter = effect.mEmitter;
        osg::observer_ptr<SceneUtil::ParticleSystem> retired = particles;
        const auto render = [&](unsigned int frame, double time) {
            cullFrame(*root, *view, frame, time);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        const auto state = [&] {
            if (const auto simulation = particles->getSimulation())
                return simulation->mReadback();
            SceneUtil::ParticleSnapshot snapshot;
            SceneUtil::ParticleSystem::ScopedReadLock lock(*particles->getReadWriteMutex());
            for (int i = 0; i < particles->numParticles(); ++i)
                snapshot.mStates.push_back(SceneUtil::packParticle(*particles->getParticle(i)));
            return snapshot;
        };
        if (cold)
        {
            root->removeChild(owner);
            owner = nullptr;
            effect = {};
            EXPECT_FALSE(removedOwner.valid());
            EXPECT_FALSE(removedEmitter.valid());
        }
        expectWorldAlpha(render(1, 0.0), -40.f, 60.f, 0.25f);
        if (!cold)
            root->removeChild(owner);
        expectWorldAlpha(render(2, 0.25), -40.f, -39.f, 0.075f);
        if (forceCpu)
            EXPECT_EQ(particles->getSimulation(), nullptr);
        else
        {
            ASSERT_NE(particles->getSimulation(), nullptr);
            EXPECT_EQ(particles->numParticles(), 0);
        }
        EXPECT_NE(program->getOperator(0), wrap.get());
        EXPECT_NE(program->getOperator(1), alpha.get());
        EXPECT_EQ(other->getOperator(0), alpha.get());
        auto snapshot = state();
        ASSERT_EQ(snapshot.mStates.size(), 1u);
        EXPECT_NEAR(snapshot.mStates[0].mPositionAge.y(), -59.f, 0.0001f);
        EXPECT_NEAR(snapshot.mStates[0].mPositionAge.w(), 0.25f, 0.0001f);
        EXPECT_FLOAT_EQ(snapshot.mStates[0].mSizeAlpha.z(), 0.3f);
        *input = 0.9f;
        camera->setViewMatrix(osg::Matrixd::translate(0.f, -12.f, 0.f));
        if (cold)
            camera = nullptr;
        expectWorldAlpha(render(3, 0.5), -40.f, -38.f, 0.075f);
        snapshot = state();
        ASSERT_EQ(snapshot.mStates.size(), 1u);
        EXPECT_FLOAT_EQ(snapshot.mStates[0].mSizeAlpha.z(), 0.3f);
        EXPECT_FLOAT_EQ(otherParticles->getParticle(0)->getAlphaRange().minimum, 0.9f * 0.6f);
        if (!cold)
        {
            root->addChild(owner);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Sky);
            expectWorldAlpha(render(4, 0.75), -40.f, -49.f, 0.135f);
            EXPECT_EQ(program->getOperator(0), wrap.get());
            EXPECT_EQ(program->getOperator(1), alpha.get());
            snapshot = state();
            ASSERT_EQ(snapshot.mStates.size(), 1u);
            EXPECT_NEAR(snapshot.mStates[0].mPositionAge.w(), 0.75f, 0.0001f);
            EXPECT_FLOAT_EQ(snapshot.mStates[0].mSizeAlpha.z(), 0.9f * 0.6f);
            root->removeChild(owner);
            owner = nullptr;
            effect = {};
            camera = nullptr;
            EXPECT_FALSE(removedOwner.valid());
            EXPECT_FALSE(removedEmitter.valid());
        }
        else
            expectWorldAlpha(render(4, 0.75), -40.f, -37.f, 0.075f);
        expectWorldAlpha(render(5, 1.0), -40.f, cold ? -36.f : -48.f, cold ? 0.075f : 0.135f);
        expectWorldAlpha(render(6, 1.25), -40.f, cold ? -35.f : -47.f, cold ? 0.075f : 0.135f);
        expectWorldAlpha(render(7, 1.5), -40.f, cold ? -35.f : -47.f, 0.73f);
        particles = nullptr;
        program = nullptr;
        for (unsigned int frame = 8; frame != 8 + Vulkan::sFramesInFlight * 3; ++frame)
            render(frame, 2.0 + frame * 0.1);
        EXPECT_FALSE(retired.valid());
        EXPECT_EQ(other->getOperator(0), alpha.get());
    }

    TEST_F(MWRenderGpuSceneVk, retains_weather_tails)
    {
        Device& value = shared();
        for (bool forceCpu : { false, true })
            for (bool cold : { false, true })
                ASSERT_NO_FATAL_FAILURE(checkWeatherTail(value, forceCpu, cold));
    }

    TEST_F(MWRenderGpuSceneVk, reports_occupied_particle_slots)
    {
        Device& value = shared();
        Scene scene(value);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->setQuota(4);
        effect.mParticles->createParticle(nullptr);
        osgParticle::Particle dead;
        dead.kill();
        ASSERT_FALSE(dead.update(0.0, false));
        effect.mParticles->createParticle(&dead);
        effect.mParticles->createParticle(nullptr);
        effect.mParticles->destroyParticle(2);
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        ASSERT_EQ(effect.mParticles->numDeadParticles(), 1);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        auto& entry = GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles);
        const auto storage = entry.mStorage;
        ASSERT_NE(storage, nullptr);
        EXPECT_TRUE(simulation->canSpawn(2));
        EXPECT_FALSE(simulation->canSpawn(3));
        SceneUtil::ParticleStep emit;
        emit.mAction = SceneUtil::ParticleAction::Emit;
        emit.mCount = 3;
        emit.mTemplate = SceneUtil::packParticle(dead);
        simulation->addStep(emit);
        effect.mParticles->update(0.0, visitor);
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storage, effect.mParticles->sealSimulation(), effect.mParticles });
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        const auto submitted = value.mRing->submitted();
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        value.mRing->begin(0);
        EXPECT_THROW(scene.mScene->recordParticles(request), std::runtime_error);
        device.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = true;
        EXPECT_EQ(value.mRing->submitted(), submitted);
        EXPECT_EQ(storage->mExecutedBirths, 0u);
        EXPECT_EQ(storage->mRecordedBirths, 0u);
        EXPECT_TRUE(simulation->canSpawn(1));
        EXPECT_FALSE(simulation->canSpawn(2));
        scene.mScene->discardParticles();
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        scene.mScene->recordParticles(request);
        EXPECT_EQ(storage->mRecordedBirths, 1u);
        EXPECT_EQ(storage->mExecutedBirths, 0u);
        GpuSceneVkFixture::recordParticleBounds(*scene.mScene, request, 0);
        ASSERT_EQ(device.mParticleBoundsRecorded.size(), 1u);
        EXPECT_EQ(device.mParticleBoundsRecorded[0].mBirths, 1u);
        EXPECT_EQ(device.mParticleBoundsRecorded[0].mEnd, storage->mRecorded);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        GpuSceneVkFixture::applyParticleBounds(*scene.mScene, *effect.mParticles, 0);
        EXPECT_EQ(storage->mExecutedBirths, 1u);
        ASSERT_EQ(request.mSnapshots.size(), 1u);
        EXPECT_EQ(request.mSnapshots[0].mParticles.mStates.size(), 3u);
        EXPECT_TRUE(request.mSnapshots[0].mParticles.mFree.empty());
        ASSERT_TRUE(entry.mFeedback.mValid);
        EXPECT_EQ(entry.mFeedback.mAlive, 1u);
        EXPECT_EQ(entry.mFeedback.mOccupied, 3u);
        EXPECT_EQ(entry.mFeedback.mBirths, 1u);
        EXPECT_TRUE(simulation->canSpawn(1));
        EXPECT_FALSE(simulation->canSpawn(2));
        SceneUtil::ParticleStep clear;
        clear.mAction = SceneUtil::ParticleAction::Clear;
        simulation->addStep(clear);
        effect.mParticles->update(0.0, visitor);
        request.mCommands.front().mBatch = effect.mParticles->sealSimulation();
        value.mRing->begin(1);
        scene.mScene->recordParticles(request);
        GpuSceneVkFixture::recordParticleBounds(*scene.mScene, request, 1);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        GpuSceneVkFixture::applyParticleBounds(*scene.mScene, *effect.mParticles, 1);
        EXPECT_EQ(entry.mFeedback.mAlive, 0u);
        EXPECT_EQ(entry.mFeedback.mOccupied, 2u);
        EXPECT_EQ(entry.mFeedback.mBirths, 1u);
        EXPECT_TRUE(simulation->canSpawn(2));
        EXPECT_FALSE(simulation->canSpawn(3));
        ASSERT_EQ(request.mSnapshots.size(), 1u);
        EXPECT_EQ(request.mSnapshots[0].mParticles.mFree, std::vector<std::uint32_t>{ 0 });
    }

    TEST_F(MWRenderGpuSceneVk, grows_particle_bounds_readback)
    {
        Device& value = shared();
        Scene scene(value);
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        effect.mEmitter->setEnabled(false);
        effect.mParticles->setQuota(4);
        effect.mParticles->createParticle(nullptr);
        osg::NodeVisitor visitor;
        effect.mParticles->update(0.0, visitor);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        const auto storage = GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles).mStorage;
        ASSERT_NE(storage, nullptr);
        GpuScene::ParticleReadback request;
        request.mCommands.push_back({ storage, effect.mParticles->sealSimulation(), effect.mParticles });
        auto& readback = GpuSceneVkFixture::device(*scene.mScene).mParticleFeedback[0].mReadback;
        value.mRing->begin(0);
        scene.mScene->recordParticles(request);
        GpuSceneVkFixture::recordParticleBounds(*scene.mScene, request, 0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        scene.mScene->finishParticles(request);
        const VkDeviceSize capacity = readback.mCapacity;
        ASSERT_GT(capacity, 0u);
        // One record past the capacity forces a grow.
        auto command = request.mCommands.front();
        command.mBatch = {};
        GpuScene::ParticleReadback wide;
        wide.mCommands.assign(capacity / (sizeof(osg::Vec4f) * 2) + 1, command);
        value.mRing->begin(0);
        GpuSceneVkFixture::recordParticleBounds(*scene.mScene, wide, 0);
        scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
        value.mRing->waitAll();
        EXPECT_GT(readback.mCapacity, capacity);
    }

    TEST_F(MWRenderGpuSceneVk, particle_bounds_lag_two_frames)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        auto view = makeCullView(*root);
        const auto& entry = GpuSceneVkFixture::particleEntry(*scene.mScene, *effect.mParticles);
        // The simulation end each frame recorded.
        std::vector<std::uint64_t> ends;
        unsigned int read = 0;
        // Frames overlap on the ring without idle waits.
        for (unsigned int frame = 0; frame < 16; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame, 0.1 * frame);
            // The cull applies what the last record read.
            if (entry.mFeedback.mValid)
            {
                EXPECT_TRUE(entry.mFeedback.mApplied);
            }
            scene.mScene->sealFrame(frame);
            const std::size_t slot = frame % Vulkan::sFramesInFlight;
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot);
            ASSERT_NE(entry.mStorage, nullptr);
            // Every frame after the first steps the simulation.
            if (!ends.empty() && ends.back() != 0)
            {
                EXPECT_GT(entry.mStorage->mRecorded, ends.back());
            }
            ends.push_back(entry.mStorage->mRecorded);
            scene.mScene->particlesSubmitted(value.mRing->submit({}, {}));
            if (!entry.mFeedback.mValid)
                continue;
            // Bounds read at frame N come from N-2 or later.
            const auto source = std::find(ends.rbegin(), ends.rend(), entry.mFeedback.mEnd);
            ASSERT_NE(source, ends.rend());
            EXPECT_GE(ends.rend() - source + 1, static_cast<std::ptrdiff_t>(frame)) << testing::PrintToString(ends);
            ++read;
        }
        value.mRing->waitAll();
        EXPECT_GE(read, 12u);
    }

    TEST_F(MWRenderGpuSceneVk, retries_weather_particle_handoff)
    {
        // Rain spawn seeds come from the global generator.
        Misc::Rng::init(1);
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mValidation.mSync = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-weather-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        struct StopRenderer
        {
            std::unique_ptr<Clockwork::Renderer>& mRenderer;
            ~StopRenderer()
            {
                if (mRenderer != nullptr)
                    mRenderer->stop(false);
            }
        } stopRenderer{ renderer };
        const auto material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto particles = makeParticles(*material, 0.25f, 4.f);
        particles->setQuota(std::numeric_limits<int>::max());
        particles->setEmissionCapacity(5);
        particles->createParticle(nullptr)->setPosition(osg::Vec3f(75.f, 0.f, 0.f));
        osg::ref_ptr<RainEmitter> emitter = new RainEmitter;
        emitter->setParticleSystem(particles);
        osg::ref_ptr<RainCounter> counter = new RainCounter;
        counter->setNumberOfParticlesPerSecondToCreate(7.5);
        emitter->setCounter(counter);
        osg::ref_ptr<RainShooter> shooter = new RainShooter;
        shooter->setVelocity(0.f, 0.f);
        emitter->setShooter(shooter);
        osg::ref_ptr<osgParticle::BoxPlacer> placer = new osgParticle::BoxPlacer;
        placer->setCenter(osg::Vec3f(-40.f, 0.f, 0.f));
        placer->setXRange(0.f, 0.f);
        placer->setYRange(0.f, 0.f);
        placer->setZRange(0.f, 0.f);
        emitter->setPlacer(placer);
        osg::ref_ptr<osg::Camera> weatherCamera = new osg::Camera;
        auto alpha = std::make_shared<float>(1.f);
        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        program->setParticleSystem(particles);
        program->addOperator(new WrapAroundOperator(weatherCamera, osg::Vec3f(100.f, 100.f, 100.f)));
        program->addOperator(new WeatherAlphaOperator(alpha, true));
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> weather = new osg::Group;
        weather->addChild(program);
        weather->addChild(emitter);
        weather->addChild(particleNode(*particles));
        weather->addChild(updater);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(weather);
        scene.mScene->capture(*weather, GpuProducer::Animation);
        auto other = makeParticleEffect(*material);
        other.mEmitter->setEnabled(false);
        other.mParticles->createParticle(nullptr);
        root->addChild(other.mRoot);
        scene.mScene->capture(*other.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        cullFrame(*root, *view, 1, 0.0);
        scene.mScene->discardFrame(1);
        cullFrame(*root, *view, 2, 5.0);
        scene.mScene->sealFrame(2);
        const auto simulation = particles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        ASSERT_EQ(simulation->getCapacity(), 5u);
        ASSERT_EQ(particles->numParticles(), 0);
        const auto reader = simulation->mReadback;
        const auto otherSimulation = other.mParticles->getSimulation();
        ASSERT_NE(otherSimulation, nullptr);
        const auto otherReader = otherSimulation->mReadback;
        const auto before = reader();
        ASSERT_EQ(before.mStates.size(), 2u);
        EXPECT_NEAR(before.mStates[0].mPositionAge.x(), -25.f, 0.0001f);
        EXPECT_NEAR(before.mStates[1].mPositionAge.x(), -40.f, 0.0001f);
        EXPECT_NEAR(before.mStates[0].mCurrent.y(), 0.6f, 0.0001f);
        EXPECT_NEAR(before.mStates[1].mCurrent.y(), 1.f, 0.0001f);
        auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 2);
        ASSERT_EQ(sealed.size(), 1u);
        auto& entry = GpuSceneVkFixture::particleEntry(*scene.mScene, *particles);
        auto storage = entry.mStorage;
        ASSERT_NE(storage, nullptr);
        const auto previous = std::find_if(sealed.front()->mSimulation.begin(), sealed.front()->mSimulation.end(),
            [&](const auto& command) { return command.mStorage == storage; });
        ASSERT_NE(previous, sealed.front()->mSimulation.end());
        const auto previousSize = previous->mBatch.mSteps.size();
        EXPECT_EQ(previous->mBatch.mBirths, 1u);
        EXPECT_TRUE(simulation->canSpawn(3));
        EXPECT_FALSE(simulation->canSpawn(4));
        auto* driver = renderer->sceneDevice().mDriver;
        driver->quiesce();
        auto& backend = GpuSceneVkFixture::device(*scene.mScene);
        struct RestoreStage
        {
            bool& mFlag;
            bool mActive = true;
            void restore()
            {
                if (mActive)
                {
                    mFlag = true;
                    mActive = false;
                }
            }
            ~RestoreStage() { restore(); }
        } restoreStage{ backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] };
        const auto hazards = syncHazards(renderer->device().instance());
        const auto vuids = vuidMessages(renderer->device().instance());
        const double previousTime = emitter->getCurrentTime();
        counter->setNumberOfParticlesPerSecondToCreate(12.5);
        *alpha = 0.5f;
        weatherCamera->setViewMatrix(osg::Matrixd::translate(-10.f, 0.f, 0.f));
        backend.mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
        EXPECT_THROW(cullFrame(*root, *view, 3, 5.25), std::runtime_error);
        EXPECT_EQ(particles->getSimulation(), simulation);
        EXPECT_EQ(entry.mStorage, storage);
        EXPECT_FALSE(entry.mOutputDenied);
        EXPECT_EQ(particles->numParticles(), 0);
        EXPECT_DOUBLE_EQ(emitter->getCurrentTime(), previousTime);
        osg::ref_ptr<RainCounter> pending = new RainCounter(*counter, osg::CopyOp::SHALLOW_COPY);
        EXPECT_EQ(pending->numParticlesToCreate(0.04), 0);
        const auto failedBatch = particles->sealSimulation();
        EXPECT_EQ(failedBatch.mBirths, 1u);
        EXPECT_TRUE(std::any_of(failedBatch.mSteps.begin(), failedBatch.mSteps.end(),
            [](const auto& step) { return step.mAction == SceneUtil::ParticleAction::Wrap; }));
        EXPECT_TRUE(std::any_of(failedBatch.mSteps.begin(), failedBatch.mSteps.end(),
            [](const auto& step) { return step.mAction == SceneUtil::ParticleAction::WeatherAlpha; }));
        restoreStage.restore();
        scene.mScene->discardFrame(3);
        view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        EXPECT_NO_THROW(cullFrame(*root, *view, 3, 5.25));
        EXPECT_EQ(particles->getSimulation(), nullptr);
        EXPECT_EQ(entry.mStorage, nullptr);
        EXPECT_TRUE(entry.mOutputDenied);
        EXPECT_FALSE(entry.mFeedback.mValid);
        ASSERT_EQ(particles->numParticles(), 4);
        EXPECT_NEAR(particles->getParticle(0)->getPosition().x(), -35.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(1)->getPosition().x(), -50.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(2)->getPosition().x(), -40.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(0)->getAge(), 5.25, 0.0001);
        EXPECT_NEAR(particles->getParticle(1)->getAge(), 5.25, 0.0001);
        EXPECT_NEAR(particles->getParticle(2)->getAge(), 0.25, 0.0001);
        EXPECT_NEAR(particles->getParticle(0)->getCurrentAlpha(), 0.3f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(1)->getCurrentAlpha(), 0.3f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(2)->getCurrentAlpha(), 1.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(3)->getPosition().x(), -40.f, 0.0001f);
        EXPECT_NEAR(particles->getParticle(3)->getAge(), 0.25, 0.0001);
        emitter->traverse(*view->getCullVisitor());
        EXPECT_EQ(particles->numParticles(), 4);
        EXPECT_THROW(reader(), std::runtime_error);
        EXPECT_NO_THROW(otherReader());
        EXPECT_EQ(other.mParticles->getSimulation(), otherSimulation);
        EXPECT_FALSE(GpuSceneVkFixture::particleReaderClosed(*scene.mScene));
        EXPECT_EQ(previous->mStorage, storage);
        EXPECT_EQ(previous->mBatch.mSteps.size(), previousSize);
        EXPECT_EQ(previous->mBatch.mBirths, 1u);
        scene.mScene->sealFrame(3);
        auto handoff = GpuSceneVkFixture::sealed(*scene.mScene, 3);
        ASSERT_EQ(handoff.size(), 1u);
        EXPECT_FALSE(std::any_of(handoff.front()->mSimulation.begin(), handoff.front()->mSimulation.end(),
            [&](const auto& command) { return command.mStorage == storage; }));
        EXPECT_EQ(handoff.front()->mParticles.size(), 4u);
        cullFrame(*root, *view, 4, 5.5);
        EXPECT_EQ(particles->numParticles(), 7);
        EXPECT_EQ(particles->getSimulation(), nullptr);
        EXPECT_EQ(entry.mStorage, nullptr);
        EXPECT_TRUE(entry.mOutputDenied);
        scene.mScene->sealFrame(4);
        EXPECT_NO_THROW(renderer->detachScene());
        EXPECT_NO_THROW(scene.mScene->detachDevice());
        EXPECT_NO_THROW(renderer->stop());
        EXPECT_EQ(syncHazards(renderer->device().instance()), hazards);
        EXPECT_EQ(vuidMessages(renderer->device().instance()), vuids);
        sealed.clear();
        handoff.clear();
        storage.reset();
        EXPECT_NO_THROW(renderer.reset());
    }

    TEST_F(MWRenderGpuSceneVk, reports_weather_particle_paths)
    {
        Device& value = shared();
        for (const bool forceCpu : { false, true })
        {
            SCOPED_TRACE(forceCpu);
            Scene scene(value);
            if (forceCpu)
                GpuSceneVkFixture::device(*scene.mScene).mRunnable[GpuSceneVkFixture::Device::StageSimulate] = false;
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            auto effect = makeParticleEffect(*material);
            effect.mParticles->setName("Snow");
            osg::ref_ptr<osg::Camera> weatherCamera = new osg::Camera;
            effect.mProgram->addOperator(new WrapAroundOperator(weatherCamera, osg::Vec3f(100.f, 100.f, 100.f)));
            effect.mProgram->addOperator(new WeatherAlphaOperator(std::make_shared<float>(1.f), false));
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            auto view = makeCullView(*root);
            scene.mScene->setPrepassCamera(view->getCamera());
            for (unsigned int frame = 1; frame != 5; ++frame)
            {
                cullFrame(*root, *view, frame, 0.25 * frame);
                scene.mScene->sealFrame(frame);
                renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            }
            const GpuState state = scene.mScene->state();
            ASSERT_EQ(state.mWeather.size(), 1u);
            const GpuState::Weather& weather = state.mWeather.front();
            EXPECT_EQ(weather.mName, "Snow");
            EXPECT_EQ(weather.mCapacity, 2u);
            if (forceCpu)
            {
                EXPECT_EQ(weather.mFallback, "no particle compute stages");
                EXPECT_EQ(effect.mParticles->getSimulation(), nullptr);
                const int alive = effect.mParticles->numParticles() - effect.mParticles->numDeadParticles();
                EXPECT_GE(alive, 1);
                EXPECT_EQ(weather.mAlive, static_cast<std::uint32_t>(alive));
            }
            else
            {
                // The GPU count is the bounds feedback's.
                EXPECT_EQ(weather.mFallback, "");
                EXPECT_NE(effect.mParticles->getSimulation(), nullptr);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, updates_weather_flakes_across_workgroups)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        auto effect = makeParticleEffect(*material);
        // A sorted NIF system big enough for the grid update.
        constexpr int flakes = 4097;
        effect.mParticles->setQuota(flakes);
        effect.mParticles->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
        for (int i = 0; i < flakes; ++i)
            effect.mParticles->createParticle(nullptr)->setPosition(osg::Vec3f(static_cast<float>(i % 64), 0.f, 0.f));
        prepareWeatherFlakes(*effect.mRoot);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(effect.mRoot);
        scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        std::size_t updates = 0;
        for (unsigned int frame = 1; frame != 5; ++frame)
        {
            SCOPED_TRACE(frame);
            cullFrame(*root, *view, frame, 0.25 * frame);
            scene.mScene->sealFrame(frame);
            for (const auto& sealed : GpuSceneVkFixture::sealed(*scene.mScene, frame))
                for (const auto& command : sealed->mSimulation)
                {
                    if (command.mBatch.mSteps.empty())
                        continue;
                    // The grid update takes an unsorted last update.
                    const SceneUtil::ParticleStep& last = command.mBatch.mSteps.back();
                    EXPECT_EQ(last.mAction, SceneUtil::ParticleAction::Update);
                    EXPECT_EQ(last.mCount, 0u);
                    ++updates;
                }
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        }
        EXPECT_GT(updates, 0u);
        const auto simulation = effect.mParticles->getSimulation();
        ASSERT_NE(simulation, nullptr);
        EXPECT_EQ(simulation->getCapacity(), static_cast<unsigned int>(flakes));
        const auto snapshot = simulation->mReadback();
        EXPECT_EQ(std::count_if(snapshot.mStates.begin(), snapshot.mStates.end(),
                      [](const SceneUtil::ParticleState& state) { return state.mAngleAlive.w() > 0.f; }),
            flakes);
    }

    TEST_F(MWRenderGpuSceneVk, wraps_blizzard_around_camera)
    {
        Device& value = shared();
        Scene scene(value);
        osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
        ASSERT_NE(material, nullptr);
        const std::array<osg::Vec3f, 4> starts{ osg::Vec3f(400.f, -300.f, 200.f), osg::Vec3f(-650.f, 250.f, -150.f),
            osg::Vec3f(30.f, 900.f, 10.f), osg::Vec3f(-20.f, 10.f, -500.f) };
        const osg::Vec3f range(100.f, 100.f, 80.f);
        osg::ref_ptr<osg::Camera> weatherCamera = new osg::Camera;
        // The storm direction turns the blizzard node.
        osg::ref_ptr<osg::PositionAttitudeTransform> storm = new osg::PositionAttitudeTransform;
        storm->setAttitude(osg::Quat(0.6, osg::Z_AXIS));
        // blizzard.nif's flake and mist sprite sizes.
        const std::array<float, 2> sizes{ 150.f, 500.f };
        std::array<ParticleEffect, 2> effects{ makeParticleEffect(*material), makeParticleEffect(*material) };
        for (std::size_t i = 0; i < effects.size(); ++i)
        {
            ParticleEffect& effect = effects[i];
            effect.mEmitter->setEnabled(false);
            effect.mParticles->getDefaultParticleTemplate().setSizeRange(osgParticle::rangef(sizes[i], sizes[i]));
            effect.mParticles->setQuota(static_cast<int>(starts.size()));
            for (const osg::Vec3f& start : starts)
                effect.mParticles->createParticle(nullptr)->setPosition(start);
            // The sky builds modern blizzard programs like this.
            if (wrapsWeather(*effect.mParticles, MWWorld::sBlizzardWeather, false, true))
                effect.mProgram->addOperator(new WrapAroundOperator(weatherCamera, range));
            effect.mProgram->addOperator(new WeatherAlphaOperator(std::make_shared<float>(1.f), false));
            prepareWeatherFlakes(*effect.mRoot);
            storm->addChild(effect.mRoot);
        }
        osg::Group* root = scene.mScene->getNode();
        root->addChild(storm);
        scene.mScene->capture(*storm, GpuProducer::Animation);
        auto view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());
        for (unsigned int frame = 1; frame != 5; ++frame)
        {
            weatherCamera->setViewMatrix(
                osg::Matrixd::translate(osg::Vec3f(-70.f, 45.f, -30.f) * static_cast<float>(frame)));
            cullFrame(*root, *view, frame, 0.25 * frame);
            scene.mScene->sealFrame(frame);
            renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        }
        for (std::size_t i = 0; i < effects.size(); ++i)
        {
            SCOPED_TRACE(sizes[i]);
            const auto simulation = effects[i].mParticles->getSimulation();
            ASSERT_NE(simulation, nullptr);
            const auto snapshot = simulation->mReadback();
            const osg::Matrixd world = effects[i].mParticles->getWorldMatrices().front();
            // The sky's frame keeps the camera at its origin.
            const osg::Vec3f half = range / 2.f;
            std::size_t alive = 0;
            for (const SceneUtil::ParticleState& state : snapshot.mStates)
            {
                if (state.mAngleAlive.w() <= 0.f)
                    continue;
                const osg::Vec3f local(state.mPositionAge.x(), state.mPositionAge.y(), state.mPositionAge.z());
                const osg::Vec3f point = world.preMult(local);
                SCOPED_TRACE(alive);
                for (unsigned int axis = 0; axis < 3; ++axis)
                {
                    // Flakes fold into the box; mist keeps its place.
                    if (i == 0)
                        EXPECT_LE(std::abs(point[axis]), half[axis] + 0.01f) << axis;
                    else
                        EXPECT_NEAR(local[axis], starts[alive][axis], 0.01f) << axis;
                }
                ++alive;
            }
            EXPECT_EQ(alive, starts.size());
        }
    }

    TEST_F(MWRenderGpuSceneVk, scales_snow_and_blizzard_density)
    {
        Device& value = shared();
        // A NIF flake system: one lifetime's births fill its quota.
        constexpr int nifCount = 70;
        constexpr double step = 0.1;
        for (const float scale : { sSnowParticleScale, sBlizzardParticleScale })
        {
            SCOPED_TRACE(scale);
            Scene scene(value);
            osg::ref_ptr<osg::Program> material = makeParticleProgram(scene);
            ASSERT_NE(material, nullptr);
            // Its shooter gives each flake one second.
            auto effect = makeParticleEffect(*material);
            effect.mParticles->setQuota(nifCount);
            osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
            counter->setNumberOfParticlesPerSecondToCreate(nifCount);
            effect.mEmitter->setCounter(counter);
            // A lifetime of NIF births, oldest first like snow.nif.
            for (int i = 0; i < nifCount; ++i)
            {
                const NifOsg::ParticleAgeSetter age(1.f - (static_cast<float>(i) + 0.5f) / nifCount);
                effect.mParticles->createParticle(&age)->setLifeTime(1.0);
            }
            scaleWeatherParticles(*effect.mRoot, scale);
            EXPECT_FLOAT_EQ(static_cast<float>(counter->getNumberOfParticlesPerSecondToCreate()), nifCount * scale);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(effect.mRoot);
            scene.mScene->capture(*effect.mRoot, GpuProducer::Animation);
            auto view = makeCullView(*root);
            scene.mScene->setPrepassCamera(view->getCamera());
            unsigned int frame = 0;
            const auto render = [&] {
                ++frame;
                cullFrame(*root, *view, frame, step * frame);
                scene.mScene->sealFrame(frame);
                renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            };
            render();
            const auto simulation = effect.mParticles->getSimulation();
            ASSERT_NE(simulation, nullptr);
            const auto alive = [&] {
                const auto snapshot = simulation->mReadback();
                return static_cast<std::uint32_t>(std::count_if(snapshot.mStates.begin(), snapshot.mStates.end(),
                    [](const SceneUtil::ParticleState& state) { return state.mAngleAlive.w() > 0.f; }));
            };
            const auto expected = static_cast<std::uint32_t>(std::lround(nifCount * scale));
            EXPECT_EQ(simulation->getCapacity(), expected);
            EXPECT_EQ(alive(), expected);
            // Reads follow each frame's deaths, one birth step under.
            constexpr int frames = 15;
            double sum = 0.0;
            for (int i = 0; i < frames; ++i)
            {
                render();
                const std::uint32_t count = alive();
                EXPECT_LE(count, expected);
                sum += count;
            }
            EXPECT_NEAR(sum / frames, expected - nifCount * scale * step, 1.0);
        }
    }

    TEST_F(MWRenderGpuSceneVk, drains_frames_before_stop)
    {
        Device& value = shared();
        if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
            GTEST_SKIP() << "Headless surface unavailable";
        Clockwork::RendererOptions options;
        options.mWidth = 64;
        options.mHeight = 64;
        options.mEntry = Settings::RendererEntry::Vulkan13;
        options.mValidation.mCore = true;
        options.mValidation.mSync = true;
        options.mCachePath = std::filesystem::temp_directory_path() / "particle-drain-cache";
        auto renderer = Clockwork::Renderer::create(options);
        ASSERT_NE(renderer, nullptr);
        Scene scene(value);
        scene.mScene->detachDevice();
        scene.mScene->attachDevice(renderer->sceneDevice());
        renderer->setScene(scene.mScene.get(), &scene.mShaders);
        struct StopRenderer
        {
            std::unique_ptr<Clockwork::Renderer>& mRenderer;
            ~StopRenderer()
            {
                if (mRenderer != nullptr)
                    mRenderer->stop(false);
            }
        } stopRenderer{ renderer };
        const auto hazards = syncHazards(renderer->device().instance());
        const auto vuids = vuidMessages(renderer->device().instance());
        const auto threading = [&] {
            std::uint32_t count = 0;
            for (const auto& message : renderer->device().instance().messages())
                if (message.mId == "UNASSIGNED-Threading-Info")
                    count += message.mCount;
            return count;
        };
        const auto initialThreading = threading();
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        auto surface = makeColdSurface(*program, 0.f, 0.5f);
        const auto source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(source, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        auto chunk = scene.mScene->createChunk(
            std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(chunk);
        osgViewer::Viewer viewer;
        viewer.setThreadingModel(osgViewer::Viewer::SingleThreaded);
        viewer.setSceneData(root);
        viewer.getCamera()->setViewport(0, 0, 64, 64);
        viewer.getCamera()->setProjectionMatrixAsOrtho(-100., 100., -100., 100., -100., 100.);
        viewer.getCamera()->setViewMatrix(osg::Matrixd::identity());
        scene.mScene->setPrepassCamera(viewer.getCamera());
        scene.mScene->setOcclusionEnabled(true);
        auto* driver = renderer->sceneDevice().mDriver;
        const auto queue = [&](unsigned int frame) {
            viewer.getFrameStamp()->setFrameNumber(frame);
            viewer.getFrameStamp()->setSimulationTime(frame * 0.01);
            driver->frame(viewer, Clockwork::FrameKind::Loading);
        };
        for (unsigned int frame = 1; frame <= Vulkan::sFramesInFlight; ++frame)
        {
            queue(frame);
            driver->quiesce();
            ASSERT_TRUE(scene.mScene->occlusionSeeded());
        }
        renderer->ring().waitAll();
        const auto submitted = renderer->ring().submitted();
        struct Gate
        {
            std::promise<void> mEntered;
            std::promise<void> mRelease;
        };
        const auto gate = std::make_shared<Gate>();
        auto entered = gate->mEntered.get_future();
        const auto released = gate->mRelease.get_future().share();
        renderer->ring().retire(
            [gate, released] {
                gate->mEntered.set_value();
                released.wait();
            },
            submitted);
        queue(3);
        const bool held = entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        EXPECT_TRUE(held);
        if (!held)
        {
            gate->mRelease.set_value();
            return;
        }
        queue(4);
        std::promise<void> stopping;
        auto started = stopping.get_future();
        auto stopped = std::async(std::launch::async, [&] {
            stopping.set_value();
            renderer->stop(false);
        });
        started.wait();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (!GpuSceneVkFixture::particleReaderClosed(*scene.mScene) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_EQ(stopped.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        gate->mRelease.set_value();
        EXPECT_EQ(stopped.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_NO_THROW(stopped.get());
        EXPECT_EQ(renderer->ring().submitted(), submitted + 2);
        EXPECT_EQ(scene.mScene->pipelines(), nullptr);
        EXPECT_EQ(syncHazards(renderer->device().instance()), hazards);
        EXPECT_EQ(vuidMessages(renderer->device().instance()), vuids);
        EXPECT_EQ(threading(), initialThreading);
        EXPECT_NO_THROW(renderer->detachScene(false));
        EXPECT_NO_THROW(renderer.reset());
    }
}
