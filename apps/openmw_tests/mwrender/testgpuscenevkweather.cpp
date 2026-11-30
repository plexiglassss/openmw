#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/lightningbolt.hpp>
#include <apps/openmw/mwrender/clockwork/scene/surfaceweather.hpp>
#include <apps/openmw/mwrender/clockwork/scene/weatherlight.hpp>
#include <apps/openmw/mwrender/vismask.hpp>
#include <apps/openmw/mwworld/weather.hpp>

#include <components/misc/osguservalues.hpp>
#include <components/misc/rng.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/material.hpp>
#include <components/shader/spirvcache.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Camera>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/Math>
#include <osg/Texture2D>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    /// A floor one cloud tile across, seen from above.
    constexpr float sFloorExtent = 8192.f;
    constexpr std::uint32_t sFloorWidth = 64;

    /// Cover in the texture's first half of rows.
    osg::ref_ptr<osg::Image> halfCover()
    {
        constexpr std::size_t side = 64;
        std::vector<unsigned char> pixels(side * side * 4, 255);
        for (std::size_t row = side / 2; row < side; ++row)
            for (std::size_t column = 0; column < side; ++column)
                pixels[(row * side + column) * 4 + 3] = 0;
        return makePixels(static_cast<int>(side), static_cast<int>(side), GL_RGBA, pixels);
    }

    Clockwork::WeatherSky coveredSky(const osg::Image* image, float scroll)
    {
        Clockwork::WeatherSky sky;
        sky.mLayers[0].mImage = image;
        sky.mLayers[0].mOpacity = 1.f;
        sky.mScroll = scroll;
        sky.mDay = 1.f;
        sky.mExterior = true;
        return sky;
    }

    Clockwork::WeatherLightState lightState(const Clockwork::WeatherAmounts& amounts, const Clockwork::WeatherSky& sky)
    {
        Clockwork::WeatherLight light;
        light.advance(amounts, sky, 0.f);
        Clockwork::WeatherLightState state;
        light.write(state);
        return state;
    }

    /// A layer's texture coordinates at a world point.
    osg::Vec2d layerAt(const Clockwork::WeatherBlock& block, std::size_t layer, const osg::Vec2d& away)
    {
        const float* axes = block.mCloudAxes[layer];
        return { axes[0] * away.x() + axes[1] * away.y() + block.mCloudOrigin[layer * 2],
            axes[2] * away.x() + axes[3] * away.y() + block.mCloudOrigin[layer * 2 + 1] };
    }

    double tiled(double value)
    {
        return value - std::floor(value);
    }

    struct FloorFixture
    {
        osg::ref_ptr<osg::Group> mRoot;
        osg::ref_ptr<osgUtil::SceneView> mView;
    };

    /// @param normal The floor's shading normal.
    /// @param foliage The floor's state carries the flora mark.
    /// @param emission The floor material's grey emission.
    FloorFixture makeFloor(Scene& scene, bool perPixel = false, const osg::Vec3f& normal = { 0.f, 0.f, 1.f },
        bool foliage = false, float emission = 0.f, float extent = sFloorExtent)
    {
        FloorFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, perPixel);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*program, 0.f, extent, nullptr, Mask_Static);
        osg::Geometry& geometry = *floor->getChild(0)->asGeometry();
        auto& normals = static_cast<osg::Vec3Array&>(*geometry.getNormalArray());
        std::fill(normals.begin(), normals.end(), normal);
        if (foliage)
            geometry.getOrCreateStateSet()->setUserValue(Misc::OsgUserValues::sFoliage, true);
        if (emission > 0.f)
        {
            osg::StateSet* const state = geometry.getStateSet();
            auto& material = static_cast<SceneUtil::Material&>(*state->getAttribute(osg::StateAttribute::MATERIAL));
            material.setEmission({ emission, emission, emission, 1.f });
            material.setStateSet(state);
        }
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(-extent, extent, -extent, extent, 1.f, 4000.f);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// Glossy floor; normals swing by lean every two pixels.
    FloorFixture makeRippledFloor(Scene& scene, float lean)
    {
        constexpr float extent = 64.f;
        constexpr std::uint32_t columns = sFloorWidth / 2 + 1;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec2Array> coords = new osg::Vec2Array;
        osg::ref_ptr<osg::DrawElementsUShort> triangles = new osg::DrawElementsUShort(GL_TRIANGLES);
        for (std::uint32_t column = 0; column < columns; ++column)
        {
            const float x = -extent + 2.f * extent * static_cast<float>(column) / (columns - 1);
            const float side = column % 2 == 0 ? lean : -lean;
            for (const float y : { -extent, extent })
            {
                vertices->push_back({ x, y, 0.f });
                normals->push_back(osg::Vec3f(side, 0.f, 1.f) / std::sqrt(side * side + 1.f));
                coords->push_back({ 0.f, 0.f });
            }
            if (column == 0)
                continue;
            const auto first = static_cast<unsigned short>(column * 2 - 2);
            constexpr std::array<unsigned short, 6> corners{ 0, 2, 1, 1, 2, 3 };
            for (const unsigned short corner : corners)
                triangles->push_back(first + corner);
        }
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(vertices);
        geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(0, coords, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(triangles);

        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse({ 1.f, 1.f, 1.f, 1.f });
        material->setSpecular({ 1.f, 1.f, 1.f, 1.f });
        material->setShininess(64.f);
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        osg::StateSet* state = geometry->getOrCreateStateSet();
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        osg::ref_ptr<osg::Group> floor = new osg::Group;
        floor->addChild(geometry);
        floor->setNodeMask(Mask_Static);

        FloorFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(-extent, extent, -extent, extent, 1.f, 4000.f);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// A textured floor brightening along x, seen from above.
    FloorFixture makeRampFloor(Scene& scene, bool normalMapped)
    {
        constexpr float extent = 64.f;
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["normalMap"] = normalMapped ? "1" : "0";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = "1";
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        EXPECT_NE(program, nullptr);
        std::vector<unsigned char> pixels;
        for (std::uint32_t column = 0; column < sFloorWidth; ++column)
        {
            const auto grey = static_cast<unsigned char>(64 + 2 * column);
            pixels.insert(pixels.end(), { grey, grey, grey, 255 });
        }
        const osg::ref_ptr<osg::Texture2D> ramp
            = makeTexture(makePixels(static_cast<int>(sFloorWidth), 1, GL_RGBA, pixels));
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*program, 0.f, extent, ramp.get(), Mask_Static);
        if (normalMapped)
        {
            osg::Geometry& geometry = *floor->getChild(0)->asGeometry();
            osg::ref_ptr<osg::Vec4Array> tangents = new osg::Vec4Array(4);
            std::fill(tangents->begin(), tangents->end(), osg::Vec4f(1.f, 0.f, 0.f, 1.f));
            geometry.setTexCoordArray(7, tangents, osg::Array::BIND_PER_VERTEX);
            osg::StateSet* state = geometry.getOrCreateStateSet();
            state->setTextureAttributeAndModes(1, makeTexture(makePixels(1, 1, GL_RGBA, { 128, 128, 255, 255 })));
            state->addUniform(new osg::Uniform("normalMap", 1));
        }

        FloorFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(-extent, extent, -extent, extent, 1.f, 4000.f);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    constexpr float sCornerExtent = 64.f;

    /// @param averaged Corners carry a block's averaged normals.
    FloorFixture makeCornerFloor(Scene& scene, bool averaged)
    {
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*program, 0.f, sCornerExtent, nullptr, Mask_Static);
        osg::Geometry& geometry = *floor->getChild(0)->asGeometry();
        const auto& vertices = static_cast<const osg::Vec3Array&>(*geometry.getVertexArray());
        auto& normals = static_cast<osg::Vec3Array&>(*geometry.getNormalArray());
        for (std::size_t index = 0; index < vertices.size(); ++index)
        {
            osg::Vec3f normal(0.f, 0.f, 1.f);
            if (averaged)
            {
                normal
                    = osg::Vec3f(vertices[index].x() > 0.f ? 1.f : -1.f, vertices[index].y() > 0.f ? 1.f : -1.f, 1.f);
                normal.normalize();
            }
            normals[index] = normal;
        }

        FloorFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(
            -sCornerExtent, sCornerExtent, -sCornerExtent, sCornerExtent, 1.f, 4000.f);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// Area-weighted face normals at each vertex, as exporters smooth.
    std::vector<osg::Vec3f> smoothNormals(
        const std::vector<osg::Vec3f>& vertices, const std::vector<unsigned short>& triangles)
    {
        std::vector<osg::Vec3f> normals(vertices.size());
        for (std::size_t index = 0; index + 2 < triangles.size(); index += 3)
        {
            const osg::Vec3f& a = vertices[triangles[index]];
            const osg::Vec3f face = (vertices[triangles[index + 1]] - a) ^ (vertices[triangles[index + 2]] - a);
            for (std::size_t corner = 0; corner < 3; ++corner)
                normals[triangles[index + corner]] += face;
        }
        for (osg::Vec3f& normal : normals)
            normal.normalize();
        return normals;
    }

    /// A smooth-shaded surface over the corner floor's square.
    FloorFixture makeSurface(
        Scene& scene, const std::vector<osg::Vec3f>& corners, const std::vector<unsigned short>& triangles)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(corners.begin(), corners.end()));
        const std::vector<osg::Vec3f> normals = smoothNormals(corners, triangles);
        geometry->setNormalArray(new osg::Vec3Array(normals.begin(), normals.end()), osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(
            0, new osg::Vec2Array(static_cast<unsigned int>(corners.size())), osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<osg::DrawElementsUShort> primitives = new osg::DrawElementsUShort(GL_TRIANGLES);
        primitives->insert(primitives->end(), triangles.begin(), triangles.end());
        geometry->addPrimitiveSet(primitives);

        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, true);
        EXPECT_NE(program, nullptr);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse({ 1.f, 1.f, 1.f, 1.f });
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        osg::StateSet* state = geometry->getOrCreateStateSet();
        state->setAttributeAndModes(program, osg::StateAttribute::ON);
        state->setAttributeAndModes(material, osg::StateAttribute::ON);
        material->setStateSet(state);
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        osg::ref_ptr<osg::Group> surface = new osg::Group;
        surface->addChild(geometry);
        surface->setNodeMask(Mask_Static);

        FloorFixture result;
        osg::Group* const shared = scene.mScene->getNode();
        scene.mScene->capture(*surface, GpuProducer::Animation, Mask_Static);
        shared->addChild(surface);
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(
            -sCornerExtent, sCornerExtent, -sCornerExtent, sCornerExtent, 1.f, 4000.f);
        result.mView->setViewMatrix(
            osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    /// A four-sided mound: no two triangles share a plane.
    FloorFixture makeMound(Scene& scene)
    {
        const float e = sCornerExtent;
        return makeSurface(scene, { { -e, -e, 0.f }, { e, -e, 0.f }, { e, e, 0.f }, { -e, e, 0.f }, { 0.f, 0.f, e } },
            { 0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4 });
    }

    /// Three flat strips, 50 degrees apart, across x.
    FloorFixture makeBarrel(Scene& scene)
    {
        const float e = sCornerExtent;
        const float top = 48.f;
        const float drop = 40.f * std::tan(osg::DegreesToRadians(50.f));
        std::vector<osg::Vec3f> corners;
        for (const auto& [x, z] :
            { std::pair(-e, top - drop), std::pair(-24.f, top), std::pair(24.f, top), std::pair(e, top - drop) })
        {
            corners.emplace_back(x, -e, z);
            corners.emplace_back(x, e, z);
        }
        std::vector<unsigned short> triangles;
        for (unsigned short strip = 0; strip < 3; ++strip)
        {
            const auto first = static_cast<unsigned short>(strip * 2);
            for (const int corner : { 0, 2, 1, 1, 2, 3 })
                triangles.push_back(static_cast<unsigned short>(first + corner));
        }
        return makeSurface(scene, corners, triangles);
    }

    /// Mean distance from a reference, in shade units.
    float meanDistance(const ShadowRender& frame, const ShadowRender& reference)
    {
        float sum = 0.f;
        for (std::size_t index = 0; index < frame.mPixels.size(); index += 4)
            sum += std::abs(
                std::to_integer<int>(frame.mPixels[index]) - std::to_integer<int>(reference.mPixels[index]));
        return sum / 255.f / static_cast<float>(frame.mPixels.size() / 4);
    }

    /// The largest red step between side-by-side pixels.
    int largestStep(const ShadowRender& frame)
    {
        int largest = 0;
        for (std::uint32_t row = 0; row < frame.mHeight; ++row)
            for (std::uint32_t column = 0; column + 1 < frame.mWidth; ++column)
            {
                const std::size_t index = (std::size_t{ row } * frame.mWidth + column) * 4;
                largest = std::max(largest,
                    std::abs(
                        std::to_integer<int>(frame.mPixels[index + 4]) - std::to_integer<int>(frame.mPixels[index])));
            }
        return largest;
    }

    /// One lamp over the floor, in the overhead eye space.
    GpuSceneVkFixture::Cluster lampCluster(const osg::Vec3f& lamp)
    {
        const osg::Matrixd eye
            = osg::Matrixd::lookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
        GpuSceneVkFixture::Cluster cluster;
        cluster.mProjection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 4000.0);
        cluster.mViewInverse = osg::Matrixd::inverse(eye);
        cluster.mScreenRes = osg::Vec2f(static_cast<float>(sFloorWidth), static_cast<float>(sFloorWidth));
        cluster.mFar = 4000.f;
        cluster.mGrid = osg::Vec3i(1, 1, 1);
        cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
        cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
        const osg::Vec3f at = lamp * eye;
        SceneUtil::PointLight light{};
        light.mPosition = osg::Vec4f(at, 1.f);
        light.mDiffuse = osg::Vec4f(0.8f, 0.8f, 0.8f, 1.f);
        light.mAmbient = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        light.mSpecular = osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        light.mConstant = 1.f;
        light.mRadius = 400.f;
        cluster.mLights.push_back(light);
        return cluster;
    }

    /// The floor lit from straight above, or from below.
    /// @param specular The sun's specular colour.
    /// @param sunX The sun's lean along x.
    /// @param water The water's height, or none.
    /// @param cluster Point lights, or none.
    /// @param ambient The sun's ambient colour, or the pass default.
    ShadowRender renderFloor(Device& value, Scene& scene, FloorFixture& fixture,
        const Clockwork::WeatherLightState& weather, float diffuse, float sun = 1.f, float specular = 0.f,
        float sunX = 0.f, std::optional<float> water = std::nullopt,
        const GpuSceneVkFixture::Cluster* cluster = nullptr, const osg::Matrixf* roof = nullptr,
        const osg::Vec4f* ambient = nullptr)
    {
        // Each render culls frames of its own.
        static unsigned int frames = 0;
        const unsigned int frame = frames += 2;
        constexpr std::size_t slot = 1;
        cullFrame(*fixture.mRoot, *fixture.mView, frame - 1);
        cullFrame(*fixture.mRoot, *fixture.mView, frame);
        scene.mScene->sealFrame(frame);
        if (cluster != nullptr)
        {
            EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, fixture.mView->getCamera(), *cluster));
        }
        const DepthTargets targets = makeTargets(value, sFloorWidth, sFloorWidth, VK_FORMAT_D32_SFLOAT);
        scene.mScene->setPrepassCamera(fixture.mView->getCamera());
        scene.mScene->setCloudCover(weather.mTexels);
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass main = makeShadowPass(sFloorWidth, sFloorWidth);
        main.mScene.mSunDiffuse = { diffuse, diffuse, diffuse, 1.f };
        main.mScene.mSunSpecular = { specular, specular, specular, 1.f };
        main.mScene.mSunPosition = { sunX, 0.f, sun, 0.f };
        if (ambient != nullptr)
            main.mScene.mSunAmbient = *ambient;
        main.mScene.mFar = 4000.f;
        main.mScene.mFogStart = 1.e6f;
        main.mScene.mFogEnd = 2.e6f;
        main.mScene.mWeather = weather;
        if (roof != nullptr)
        {
            main.mDepthSpace = *roof;
            main.mHasDepthSpace = true;
        }
        main.mScene.mWaterEnabled = water.has_value();
        main.mScene.mWaterHeight = water.value_or(0.f);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = fixture.mView->getCamera();
        VkClearColorValue clear{};
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { sFloorWidth, sFloorWidth }, clear, main, false, false);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = sFloorWidth;
        result.mHeight = sFloorWidth;
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        result.mPixels = readLevel(value, next, targets.mColour, 0, sFloorWidth * sFloorWidth * 4);
        dropTargets(value, targets);
        return result;
    }

    /// The floor drawn with a probe leading main's body.
    void renderProbe(Device& value, Scene& scene, FloorFixture& floor, std::string_view lead, const std::string& name,
        ShadowRender& rendered, std::string_view preamble = {})
    {
        renderFloor(value, scene, floor, {}, 0.f);
        std::vector<GpuSceneVkFixture::Range> ranges;
        GpuSceneVkFixture::ranges(*scene.mScene, 0, false, ranges);
        ASSERT_EQ(ranges.size(), 1u);
        auto& device = GpuSceneVkFixture::device(*scene.mScene);
        const auto original = device.twin(*scene.mScene, *ranges.front().mProgram);
        ASSERT_NE(original, nullptr);
        ASSERT_EQ(original->mTemplate, "compatibility/objects");
        auto source = scene.mShaders.getSpirvSource(*original, Shader::SpirvStage::Fragment);
        ASSERT_TRUE(source.has_value());
        const std::size_t main = source->find("void main()");
        ASSERT_NE(main, std::string::npos);
        const std::size_t body = source->find('{', main);
        ASSERT_NE(body, std::string::npos);
        source->insert(body + 1, lead);
        source->insert(main, preamble);
        const auto code = scene.mShaders.compileSpirv(Shader::SpirvStage::Fragment, original->mTarget, *source, name);
        ASSERT_TRUE(code.has_value());
        auto probe = std::make_shared<Shader::SpirvProgram>(*original);
        probe->mFragment = *code;
        probe->mFragmentHash = Shader::makeSpirvKey(
            Shader::SpirvStage::Fragment, original->mTarget, *source, Shader::getSpirvCompilerVersion())
                                   .mHash;
        unsigned int replaced = 0;
        for (auto& [key, twin] : device.mTwins)
            if (twin == original)
            {
                twin = probe;
                ++replaced;
            }
        ASSERT_GT(replaced, 0u);
        rendered = renderFloor(value, scene, floor, {}, 0.f);
        ASSERT_EQ(rendered.mPixels.size(), sFloorWidth * sFloorWidth * 4);
    }

    TEST_F(MWRenderGpuSceneVk, drops_hidden_puddle_hits)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        FloorFixture floor = makeFloor(scene);
        std::ifstream file(
            std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files/shaders/compatibility/puddles.frag");
        const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto start = source.find("const int REFLECT_STEPS");
        const auto end = source.find("void main()");
        ASSERT_NE(start, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        ASSERT_GT(end, start);
        // Known planes: foreground at 500, background at 1180.
        const std::string preamble = R"(
const mat4 probeProjection = mat4(1,0,0,0, 0,1,0,0, 0,0,0,-1, 0,0,1,0);
int probeCase;
bool probeForeground(vec2 uv)
{
    return (probeCase == 1 && uv.x > 0.36 && uv.x < 0.5) || ((probeCase == 2 || probeCase == 5) && uv.x > 0.48 && uv.x < 0.5);
}
vec4 probeDepth(vec2 uv)
{
    float background = (probeCase == 5 && uv.x > 0.55) ? 1800.0 : 1180.0;
    return vec4(1.0 / (probeForeground(uv) ? 500.0 : background));
}
vec4 probeColour(vec2 uv)
{
    return probeForeground(uv) ? vec4(1,0,0,1) : vec4(0,1,0,1);
}
#define projectionMatrix probeProjection
#define near 1.0
#define sampleOpaqueDepthTex probeDepth
#define sampleOpaqueColorTex probeColour
)" + source.substr(start, end - start)
            + R"(
#undef projectionMatrix
#undef near
#undef sampleOpaqueDepthTex
#undef sampleOpaqueColorTex
)";
        ShadowRender rendered;
        // The hidden ray starts behind the foreground plane.
        ASSERT_NO_FATAL_FAILURE(renderProbe(value, scene, floor, R"(
    probeCase = int(gl_FragCoord.x * 6.0 / 64.0);
    vec3 origin = vec3(-300,0,-900);
    vec3 direction = normalize(vec3(1,0,-1));
    if (probeCase == 3)
    {
        origin = vec3(0,0,-100);
        direction = vec3(1,0,0);
    }
    if (probeCase == 4)
    {
        origin = vec3(0,0,-100);
        direction = normalize(vec3(0.96 * 1180.0,0,-1080));
    }
    vec4 hit = surfaceTrace(origin, direction);
    osg_FragColor = vec4(mix(vec3(0,0,1), hit.rgb, hit.a), hit.a);
    return;
)",
            "puddle-hidden-hit", rendered, preamble));
        const auto channel = [&](std::size_t column, std::size_t component) {
            return std::to_integer<int>(rendered.mPixels[(std::size_t{ 32 } * sFloorWidth + column) * 4 + component]);
        };
        EXPECT_GT(channel(5, 1), 250);
        EXPECT_GT(channel(5, 3), 250);
        for (const std::size_t column : { 16u, 26u, 37u })
        {
            EXPECT_EQ(channel(column, 0), 0) << column;
            EXPECT_EQ(channel(column, 2), 255) << column;
            EXPECT_EQ(channel(column, 3), 0) << column;
        }
        EXPECT_GT(channel(48, 3), 0);
        EXPECT_LT(channel(48, 3), 100);
        EXPECT_GT(channel(48, 2), channel(48, 1));
        EXPECT_GT(channel(58, 1), 250);
        EXPECT_GT(channel(58, 3), 250);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_surface_noise_continuous)
    {
        Device& value = shared();

        Scene scene(value, { { "surfaceWeather", "1" } });
        FloorFixture floor = makeFloor(scene);
        ShadowRender rendered;
        // Adjacent rows straddle both noise lattice axes.
        ASSERT_NO_FATAL_FAILURE(renderProbe(value, scene, floor, R"(
    float delta = (gl_FragCoord.y - 32.0) * 0.0002;
    float along = gl_FragCoord.x * 0.05;
    osg_FragColor = vec4(surfaceNoise(vec2(-838.0 + along, 717.0 + delta)),
        surfaceNoise(vec2(-837.0 + delta, 715.0 + along)), 0.0, 1.0);
    return;
)",
            "surface-noise-continuity", rendered));
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            int largest = 0;
            int low = 255;
            int high = 0;
            for (std::size_t column = 0; column < sFloorWidth; ++column)
            {
                const std::size_t before = (std::size_t{ 31 } * sFloorWidth + column) * 4 + channel;
                const std::size_t after = (std::size_t{ 32 } * sFloorWidth + column) * 4 + channel;
                const int first = std::to_integer<int>(rendered.mPixels[before]);
                const int second = std::to_integer<int>(rendered.mPixels[after]);
                largest = std::max(largest, std::abs(first - second));
                low = std::min(low, first);
                high = std::max(high, first);
            }
            EXPECT_LE(largest, 1) << channel;
            EXPECT_GT(high - low, 16) << channel;
        }
    }

    // The puddle loop sums the water's rings, up to reordering.
    TEST_F(MWRenderGpuSceneVk, rings_puddles_like_the_water)
    {
        Device& value = shared();

        for (const char* detail : { "0", "1", "2" })
        {
            Scene scene(value, { { "surfaceWeather", "1" }, { "rainRippleDetail", detail } });
            FloorFixture floor = makeFloor(scene);
            ShadowRender rendered;
            // Red: largest difference, 1/2550 steps; green: rings; blue: bits.
            ASSERT_NO_FATAL_FAILURE(renderProbe(value, scene, floor, R"(
    vec2 probeAt = gl_FragCoord.xy * vec2(0.031, 0.027) + vec2(-3.7, 11.3);
    float probeTime = 41.0 + gl_FragCoord.x * 0.137 + gl_FragCoord.y * 0.011;
    vec4 probeWater = rainCombined(probeAt, probeTime);
    vec4 probePuddle = surfaceRainGrids(probeAt, probeTime);
    vec3 probeApart = abs(probeWater.xyw - probePuddle.xyw);
    float probeLargest = max(probeApart.x, max(probeApart.y, probeApart.z));
    osg_FragColor = vec4(min(probeLargest * 2550.0, 255.0) / 255.0, min(length(probeWater) * 4.0, 1.0),
        floatBitsToUint(probeWater.xyw) == floatBitsToUint(probePuddle.xyw) ? 0.0 : 1.0, 1.0);
    return;
)",
                std::string("puddle-rings-") + detail, rendered));
            int largest = 0;
            std::size_t ringed = 0;
            std::size_t apart = 0;
            for (std::size_t index = 0; index < rendered.mPixels.size(); index += 4)
            {
                largest = std::max(largest, std::to_integer<int>(rendered.mPixels[index]));
                ringed += std::to_integer<int>(rendered.mPixels[index + 1]) != 0 ? 1 : 0;
                apart += std::to_integer<int>(rendered.mPixels[index + 2]) != 0 ? 1 : 0;
            }
            RecordProperty(std::string("bits-apart-") + detail, static_cast<int>(apart));
            // A missing or moved grid differs by tenths.
            EXPECT_LE(largest, 5) << detail << ", " << apart << " samples apart";
            EXPECT_GT(ringed, rendered.mPixels.size() / 4 / 64) << detail;
        }
    }

    TEST(MWRenderWeatherLight, moves_the_cover_with_the_sky_scroll)
    {
        const osg::ref_ptr<osg::Image> image = halfCover();
        for (const osg::Vec3f& facing : { osg::Vec3f(0.f, 1.f, 0.f), osg::Vec3f(0.6f, -0.8f, 0.f) })
        {
            Clockwork::WeatherSky sky = coveredSky(image.get(), 0.3f);
            sky.mLayers[0].mDirection = facing;
            const Clockwork::WeatherLightState before = lightState({ 1.f }, sky);
            sky.mScroll = 0.55f;
            const Clockwork::WeatherLightState after = lightState({ 1.f }, sky);
            const osg::Vec3d eye(-22000., -14000., 800.);
            const Clockwork::WeatherBlock first = Clockwork::weatherBlock(before, eye);
            const Clockwork::WeatherBlock second = Clockwork::weatherBlock(after, eye);
            // The dome's scroll carries the pattern along its facing.
            const osg::Vec2d drift
                = osg::Vec2d(facing.x(), facing.y()) * (0.25 * Clockwork::sCloudTile / facing.length());
            for (const osg::Vec2d& away : { osg::Vec2d(0., 0.), osg::Vec2d(3000., -7000.) })
            {
                const osg::Vec2d was = layerAt(first, 0, away);
                const osg::Vec2d now = layerAt(second, 0, away + drift);
                EXPECT_NEAR(tiled(was.x() - now.x() + 0.5), 0.5, 1e-4) << facing.x();
                EXPECT_NEAR(tiled(was.y() - now.y() + 0.5), 0.5, 1e-4) << facing.x();
            }
            for (const float origin : first.mCloudOrigin)
            {
                EXPECT_GE(origin, 0.f);
                EXPECT_LT(origin, 1.f);
            }
        }
    }

    TEST(MWRenderWeatherLight, redirectsDuringFlash)
    {
        const osg::Vec4f sun(1.f, 0.f, 0.f, 0.f);
        const osg::Vec4f ambient(1.2f, 1.1f, 1.f, 1.f);
        const osg::Vec4f diffuse(1.6f, 1.8f, 2.1f, 0.7f);
        const osg::Vec4f specular(1.4f, 1.9f, 2.2f, 0.5f);
        osg::Vec3f flash(0.f, 1.f, 1.f);
        flash.normalize();
        const Lightning strike{ flash, 1.f, 1.f, 1.f, 1.f };
        const Clockwork::LightningLight off = Clockwork::lightningLight(sun, ambient, diffuse, specular, strike, 0.f);
        EXPECT_EQ(off.mPosition, sun);
        EXPECT_EQ(off.mAmbient, ambient);
        EXPECT_EQ(off.mDiffuse, diffuse);
        EXPECT_EQ(off.mSpecular, specular);
        EXPECT_FLOAT_EQ(off.mStrength, 0.f);
        EXPECT_FLOAT_EQ(off.mBolt, 0.f);
        const Clockwork::LightningLight peak = Clockwork::lightningLight(sun, ambient, diffuse, specular, strike, 1.f);
        EXPECT_NEAR(
            (osg::Vec3f(peak.mPosition.x(), peak.mPosition.y(), peak.mPosition.z()) - flash).length(), 0.f, 1e-6f);
        EXPECT_NEAR((peak.mAmbient - osg::Vec4f(0.3f, 0.2f, 0.1f, 1.f)).length(), 0.f, 1e-6f);
        EXPECT_EQ(peak.mDiffuse, osg::Vec4f(2.f, 2.f, 2.f, 0.7f));
        EXPECT_EQ(peak.mSpecular, osg::Vec4f(2.f, 2.f, 2.f, 0.5f));
        EXPECT_FLOAT_EQ(peak.mStrength, 1.f);
        // Four times the ambient taken keeps the mean over faces.
        EXPECT_NEAR(peak.mBolt, 4.f * (ambient.x() - peak.mAmbient.x()), 1e-6f);
        const Clockwork::LightningLight partial
            = Clockwork::lightningLight(sun, ambient, diffuse, specular, strike, 0.25f);
        EXPECT_FLOAT_EQ(partial.mStrength, 0.25f);
        EXPECT_NEAR((partial.mAmbient - osg::Vec4f(0.975f, 0.875f, 0.775f, 1.f)).length(), 0.f, 1e-6f);
        EXPECT_EQ(partial.mDiffuse, osg::Vec4f(2.f, 2.f, 2.f, 0.7f));
        EXPECT_EQ(partial.mSpecular, osg::Vec4f(2.f, 2.f, 2.f, 0.5f));
        EXPECT_NEAR(partial.mBolt, 0.9f, 1e-6f);
        EXPECT_GT(partial.mPosition.x(), 0.f);
        EXPECT_GT(partial.mPosition.y(), 0.f);
        const Clockwork::LightningLight ended
            = Clockwork::lightningLight(sun, ambient, diffuse, specular, Lightning{ flash, 0.f, 0.f, 0.f, 0.f }, 1.f);
        EXPECT_EQ(ended.mPosition, sun);
        EXPECT_EQ(ended.mAmbient, ambient);
        EXPECT_EQ(ended.mDiffuse, diffuse);
        EXPECT_EQ(ended.mSpecular, specular);
        EXPECT_FLOAT_EQ(ended.mStrength, 0.f);
        EXPECT_FLOAT_EQ(ended.mBolt, 0.f);
    }

    TEST(MWRenderWeatherLight, tintedFlashLeavesTheStormAmbient)
    {
        const osg::Vec4f sun(1.f, 0.f, 0.f, 0.f);
        const osg::Vec4f storm(0.08f, 0.08f, 0.09f, 1.f);
        const osg::Vec4f diffuse(0.72f, 0.8f, 0.93f, 1.f);
        Lightning strike{ osg::Vec3f(0.f, 0.f, 1.f), 0.75f, 0.75f, 1.f, 1.f };
        strike.mFlashHue = osg::Vec3f(1.f, 0.59f, 0.47f);
        // The weather adds the tinted flash to the ambient.
        osg::Vec4f ambient = storm;
        for (int channel = 0; channel < 3; ++channel)
            ambient[channel] += strike.mBrightness * strike.mFlashHue[channel];
        const Clockwork::LightningLight peak = Clockwork::lightningLight(sun, ambient, diffuse, diffuse, strike, 1.f);
        for (int channel = 0; channel < 3; ++channel)
        {
            SCOPED_TRACE(channel);
            // A tenth of the flash stays, in its own hue.
            EXPECT_NEAR(peak.mAmbient[channel], storm[channel] + 0.1f * 0.75f * strike.mFlashHue[channel], 1e-6f);
            EXPECT_GE(peak.mAmbient[channel], storm[channel]);
        }
    }

    TEST(MWRenderWeatherLight, strengthPastOneBrightensTheBolt)
    {
        const osg::Vec4f sun(1.f, 0.f, 0.f, 0.f);
        const osg::Vec4f ambient(0.7f, 0.7f, 0.7f, 1.f);
        const osg::Vec4f diffuse(0.72f, 0.8f, 0.93f, 1.f);
        osg::Vec3f flash(0.f, 1.f, 1.f);
        flash.normalize();
        // Faint enough that both bolt lights stay under the caps.
        const Lightning strike{ flash, 0.1f, 0.1f, 1.f, 1.f };
        const Clockwork::LightningLight one = Clockwork::lightningLight(sun, ambient, diffuse, diffuse, strike, 1.f);
        const Clockwork::LightningLight two = Clockwork::lightningLight(sun, ambient, diffuse, diffuse, strike, 2.f);
        // The direction and the storm lift are whole at one.
        EXPECT_EQ(two.mPosition, one.mPosition);
        EXPECT_FLOAT_EQ(two.mStrength, one.mStrength);
        EXPECT_NEAR(two.mBolt, 2.f * one.mBolt, 1e-6f);
        for (int channel = 0; channel < 3; ++channel)
        {
            // The ambient never drops below the storm's own.
            EXPECT_FLOAT_EQ(two.mAmbient[channel], one.mAmbient[channel]);
            EXPECT_NEAR(
                two.mDiffuse[channel] - diffuse[channel], 2.f * (one.mDiffuse[channel] - diffuse[channel]), 1e-6f);
        }
    }

    /// A strike's pulse at vanilla's decrement.
    Lightning strikePulse(
        const osg::Vec3f& bolt, float strike, float seconds, const MWWorld::LightningStrokes& strokes = { 1.f, 1.f })
    {
        return MWWorld::lightningPulse(bolt, MWWorld::decayFlash(strike, 4.f, seconds), strike,
            MWWorld::decayFlash(MWWorld::sLightningPulse, 4.f, seconds), strokes);
    }

    /// A night storm's light under a pulse.
    Clockwork::LightningLight stormLight(const osg::Vec4f& sun, const Lightning& pulse, float strength = 1.f)
    {
        // Vanilla adds its flash to the ambient and the sun.
        const float flash = pulse.mBrightness;
        const osg::Vec4f flashed(flash, flash, flash, 0.f);
        const osg::Vec4f diffuse = osg::Vec4f(0.22f, 0.3f, 0.43f, 1.f) + flashed;
        return Clockwork::lightningLight(
            sun, osg::Vec4f(0.19f, 0.2f, 0.21f, 1.f) + flashed, diffuse, diffuse, pulse, strength);
    }

    /// A night storm's light some seconds after a strike.
    Clockwork::LightningLight strikeLight(const osg::Vec4f& sun, const osg::Vec3f& bolt, float strike, float seconds)
    {
        return stormLight(sun, strikePulse(bolt, strike, seconds));
    }

    osg::Vec3f lightDirection(const Clockwork::LightningLight& light)
    {
        osg::Vec3f direction(light.mPosition.x(), light.mPosition.y(), light.mPosition.z());
        direction.normalize();
        return direction;
    }

    TEST(MWRenderWeatherLight, lightsFromTheBoltAtAnyStrength)
    {
        const osg::Vec4f sun(0.f, -0.2f, 1.f, 0.f);
        osg::Vec3f bolt(0.6f, 0.3f, 0.5f);
        bolt.normalize();
        const float full = strikeLight(sun, bolt, 1.f, 0.f).mBolt;
        for (const float strike : { 1.f, 0.5f, 0.25f })
        {
            EXPECT_NEAR(strikeLight(sun, bolt, strike, 0.f).mBolt, strike * full, 1e-6f) << strike;
            // The bolt's direction holds into the dark.
            for (int step = 0; step < 60; ++step)
            {
                const Clockwork::LightningLight light = strikeLight(sun, bolt, strike, static_cast<float>(step) / 64.f);
                EXPECT_NEAR((lightDirection(light) - bolt).length(), 0.f, 1e-6f) << strike << ' ' << step;
            }
        }
    }

    TEST(MWRenderWeatherLight, carriesBoltLight)
    {
        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        sky.mBolt = 0.6f;
        sky.mBoltTop = osg::Vec3f(0.6f, 0.f, 0.8f);
        sky.mBoltGlow = 1.5f;
        sky.mBranchGlow = 0.4f;
        sky.mCloudGlow = 0.9f;
        sky.mBoltTint = osg::Vec3f(0.49f, 0.29f, 0.23f);
        const Clockwork::WeatherLightState state = lightState({}, sky);
        EXPECT_FLOAT_EQ(state.mBolt, 0.6f);
        const Clockwork::WeatherBlock block = Clockwork::weatherBlock(state, osg::Vec3d());
        EXPECT_FLOAT_EQ(block.mFlash[0], 0.6f);
        // The channel's top and glows reach the sky shader.
        EXPECT_FLOAT_EQ(block.mBoltSky[0], 0.6f);
        EXPECT_FLOAT_EQ(block.mBoltSky[2], 0.8f);
        EXPECT_FLOAT_EQ(block.mBoltSky[3], 1.5f);
        EXPECT_FLOAT_EQ(block.mFlash[1], 0.4f);
        EXPECT_FLOAT_EQ(block.mFlash[2], 0.9f);
        // The storm air's colour tints the glow.
        EXPECT_FLOAT_EQ(block.mBoltTint[0], 0.49f);
        EXPECT_FLOAT_EQ(block.mBoltTint[2], 0.23f);
        // A flash cut short by a door leaves nothing inside.
        sky.mExterior = false;
        const Clockwork::WeatherBlock inside = Clockwork::weatherBlock(lightState({}, sky), osg::Vec3d());
        for (const float value : { inside.mFlash[0], inside.mFlash[1], inside.mFlash[2], inside.mBoltSky[3] })
            EXPECT_FLOAT_EQ(value, 0.f);
    }

    /// Toward a flash at a bearing and an elevation.
    osg::Vec3f flashFrom(float bearing, float elevation)
    {
        return { std::sin(bearing) * std::cos(elevation), std::cos(bearing) * std::cos(elevation),
            std::sin(elevation) };
    }

    float elevationOf(const osg::Vec3f& direction)
    {
        return std::asin(std::clamp(direction.z() / direction.length(), -1.f, 1.f));
    }

    /// Radians between two level headings.
    float headingGap(const osg::Vec3f& first, const osg::Vec3f& second)
    {
        const float gap = std::atan2(first.x(), first.y()) - std::atan2(second.x(), second.y());
        return std::abs(std::remainder(gap, 6.2831853f));
    }

    /// Radians between two directions.
    float angleBetween(const osg::Vec3f& first, const osg::Vec3f& second)
    {
        return std::acos(std::clamp(first * second / (first.length() * second.length()), -1.f, 1.f));
    }

    /// The strikes the shape tests sample: seed, then light.
    std::vector<std::pair<std::uint32_t, osg::Vec3f>> sampleStrikes()
    {
        std::vector<std::pair<std::uint32_t, osg::Vec3f>> strikes;
        for (std::uint32_t index = 1; index <= 300; ++index)
        {
            const float elevation = 0.35f + 0.6f * static_cast<float>(index % 7) / 6.f;
            strikes.emplace_back(index * 7919u, flashFrom(0.03f * static_cast<float>(index), elevation));
        }
        return strikes;
    }

    TEST(MWRenderLightningBolt, tints_the_glow_with_the_fog)
    {
        using MWRender::Clockwork::boltGlowColour;
        const auto fog = [](float r, float g, float b) { return osg::Vec3f(r, g, b) / 255.f; };
        // Morrowind.ini day fog colours.
        const osg::Vec3f storm = boltGlowColour(fog(97.f, 104.f, 115.f));
        const osg::Vec3f ash = boltGlowColour(fog(124.f, 73.f, 58.f));
        const osg::Vec3f blight = boltGlowColour(fog(128.f, 19.f, 19.f));
        EXPECT_GT(storm.z(), storm.x());
        EXPECT_GT(storm.z(), storm.y());
        EXPECT_GT(ash.x(), ash.z());
        EXPECT_GT(ash.x(), ash.y());
        EXPECT_GT(blight.x(), 2.f * blight.y());
        EXPECT_GT(blight.x(), 2.f * blight.z());
        // The fog's level leaves the glow alone.
        EXPECT_NEAR((boltGlowColour(fog(124.f, 73.f, 58.f) * 0.1f) - ash).length(), 0.f, 1e-5f);
        EXPECT_EQ(boltGlowColour(osg::Vec3f()), osg::Vec3f(0.55f, 0.5f, 1.f));
    }

    TEST(MWRenderLightningBolt, repeats_a_strike_from_its_seed)
    {
        const osg::Vec3f light = flashFrom(1.1f, 0.5f);
        const Clockwork::BoltShape first = Clockwork::makeBolt(1701, light);
        const Clockwork::BoltShape again = Clockwork::makeBolt(1701, light);
        ASSERT_EQ(first.mPoints.size(), again.mPoints.size());
        EXPECT_EQ(first.mChannels, again.mChannels);
        EXPECT_EQ(first.mHalo, again.mHalo);
        for (std::size_t index = 0; index < first.mPoints.size(); ++index)
        {
            EXPECT_EQ(first.mPoints[index].mPosition, again.mPoints[index].mPosition) << index;
            EXPECT_EQ(first.mPoints[index].mWidth, again.mPoints[index].mWidth) << index;
            EXPECT_EQ(first.mPoints[index].mGlow, again.mPoints[index].mGlow) << index;
        }
        // Another strike takes another path.
        EXPECT_NE(first.mPoints[1].mPosition, Clockwork::makeBolt(1702, light).mPoints[1].mPosition);
    }

    TEST(MWRenderLightningBolt, keeps_points_and_branches_in_bounds)
    {
        std::size_t twigs = 0;
        for (const auto& [seed, light] : sampleStrikes())
        {
            const Clockwork::BoltShape shape = Clockwork::makeBolt(seed, light);
            ASSERT_FALSE(shape.mChannels.empty());
            EXPECT_EQ(shape.mChannels[0].mDepth, 0u) << seed;
            EXPECT_EQ(shape.mChannels[0].mFirst, 0u) << seed;
            std::size_t branches = 0;
            for (std::size_t channel = 1; channel < shape.mChannels.size(); ++channel)
            {
                const Clockwork::BoltChannel& twig = shape.mChannels[channel];
                EXPECT_GE(twig.mDepth, 1u) << seed;
                EXPECT_LE(twig.mDepth, 2u) << seed;
                EXPECT_GE(twig.mCount, 2u) << seed;
                branches += twig.mDepth == 1 ? 1 : 0;
                twigs += twig.mDepth == 2 ? 1 : 0;
            }
            EXPECT_GE(branches, Clockwork::sBoltFewestBranches) << seed;
            EXPECT_LE(branches, Clockwork::sBoltMostBranches) << seed;
            EXPECT_LE(shape.mPoints.size(), Clockwork::sBoltPoints) << seed;
            EXPECT_GE(shape.mHalo.size(), 8u) << seed;
            EXPECT_LE(shape.mHalo.size(), Clockwork::sBoltHaloPoints) << seed;
            // Ribbons at two vertices a point, then halo quads.
            const osg::ref_ptr<osg::Geometry> geometry = Clockwork::boltGeometry(shape);
            const auto* across = static_cast<const osg::Vec2Array*>(geometry->getTexCoordArray(0));
            const auto* colours = static_cast<const osg::Vec4ubArray*>(geometry->getColorArray());
            ASSERT_EQ(geometry->getVertexArray()->getNumElements(), 2 * shape.mPoints.size() + 4 * shape.mHalo.size())
                << seed;
            for (std::size_t vertex = 0; vertex < across->size(); ++vertex)
            {
                const bool halo = vertex >= 2 * shape.mPoints.size();
                EXPECT_EQ((*colours)[vertex].b(), halo ? 255 : 0) << seed;
                EXPECT_EQ(std::abs((*across)[vertex].y()), halo ? 1.f : 0.f) << seed;
                if (!halo)
                {
                    const bool trunk = vertex < 2 * std::size_t{ shape.mChannels[0].mCount };
                    EXPECT_EQ((*colours)[vertex].g(), trunk ? 0 : 255) << seed;
                }
            }
        }
        // Branches fork again in many strikes.
        EXPECT_GE(twigs, 100u);
    }

    TEST(MWRenderLightningBolt, keeps_the_path_jagged_at_pixel_scale)
    {
        for (const auto& [seed, light] : sampleStrikes())
        {
            const Clockwork::BoltShape shape = Clockwork::makeBolt(seed, light);
            const Clockwork::BoltChannel& trunk = shape.mChannels[0];
            float turning = 0.f;
            for (std::uint32_t index = trunk.mFirst + 1; index < trunk.mFirst + trunk.mCount; ++index)
            {
                const osg::Vec3f& here = shape.mPoints[index].mPosition;
                const osg::Vec3f& before = shape.mPoints[index - 1].mPosition;
                // Steps of a few pixels: 1080 rows see 60 degrees.
                EXPECT_LE(angleBetween(here, before), 0.005f) << seed << ' ' << index;
                if (index + 1 < trunk.mFirst + trunk.mCount)
                    turning += angleBetween(here - before, shape.mPoints[index + 1].mPosition - here);
            }
            // Jagged at that scale too, not straight runs.
            EXPECT_GE(turning / static_cast<float>(trunk.mCount - 2), 0.2f) << seed;
        }
    }

    TEST(MWRenderLightningBolt, runs_from_the_cloud_base_to_the_ground_under_the_light)
    {
        for (const auto& [seed, light] : sampleStrikes())
        {
            const float elevation = elevationOf(light);
            const Clockwork::BoltShape shape = Clockwork::makeBolt(seed, light);
            const Clockwork::BoltChannel& trunk = shape.mChannels[0];
            const osg::Vec3f top = shape.mPoints[trunk.mFirst].mPosition;
            const osg::Vec3f ground = shape.mPoints[trunk.mFirst + trunk.mCount - 1].mPosition;
            // The top stands over the light at twice its elevation.
            EXPECT_NEAR(
                elevationOf(top), std::clamp(2.f * elevation, Clockwork::sBoltLowest, Clockwork::sBoltHighest), 1e-4f)
                << seed;
            EXPECT_LT(headingGap(top, light), 1e-4f) << seed;
            EXPECT_NEAR((shape.mTop * Clockwork::sBoltDistance - top).length(), 0.f, 1e-2f) << seed;
            // The channel reaches the ground at the horizon near it.
            EXPECT_NEAR(ground.z(), 0.f, 1e-3f) << seed;
            EXPECT_LT(headingGap(ground, light), 0.6f) << seed;
            for (const Clockwork::BoltChannel& channel : shape.mChannels)
            {
                for (std::uint32_t index = channel.mFirst; index < channel.mFirst + channel.mCount; ++index)
                {
                    const Clockwork::BoltPoint& point = shape.mPoints[index];
                    EXPECT_NEAR(point.mPosition.length(), Clockwork::sBoltDistance, 1e-2f) << seed;
                    EXPECT_GE(point.mPosition.z(), -1e-3f) << seed;
                }
                // Every channel leads down.
                EXPECT_LT(shape.mPoints[channel.mFirst + channel.mCount - 1].mPosition.z(),
                    shape.mPoints[channel.mFirst].mPosition.z())
                    << seed;
            }
            // The halo follows the trunk from top to ground.
            EXPECT_LT(angleBetween(shape.mHalo.front(), top), 0.01f) << seed;
            EXPECT_LT(angleBetween(shape.mHalo.back(), ground), 0.01f) << seed;
            for (const osg::Vec3f& halo : shape.mHalo)
            {
                float nearest = 10.f;
                for (std::uint32_t index = trunk.mFirst; index < trunk.mFirst + trunk.mCount; ++index)
                    nearest = std::min(nearest, angleBetween(halo, shape.mPoints[index].mPosition));
                EXPECT_LT(nearest, 0.5f * Clockwork::sBoltHaloWidth) << seed;
            }
        }
    }

    TEST(MWRenderLightningBolt, ends_at_the_ground_it_is_given)
    {
        for (const auto& [seed, light] : sampleStrikes())
            for (const float ground : { 0.f, -0.05f, -0.3f })
            {
                const Clockwork::BoltShape shape = Clockwork::makeBolt(seed, light, ground);
                const Clockwork::BoltChannel& trunk = shape.mChannels[0];
                const osg::Vec3f& end = shape.mPoints[trunk.mFirst + trunk.mCount - 1].mPosition;
                EXPECT_NEAR(elevationOf(end), ground, 1e-3f) << seed << ' ' << ground;
                for (const Clockwork::BoltPoint& point : shape.mPoints)
                    EXPECT_GE(elevationOf(point.mPosition), ground - 1e-3f) << seed << ' ' << ground;
            }
    }

    /// Rolling land with a sea at zero.
    float rollingLand(float x, float y)
    {
        const float land
            = 400.f * std::sin(x / 3000.f) * std::cos(y / 5200.f) + 250.f * std::sin((x + 2.f * y) / 1900.f);
        return std::max(land, 0.f);
    }

    /// The land's silhouette along one heading, sampled finely.
    float silhouette(const Clockwork::BoltGround& ground, const osg::Vec3f& eye, float heading, float reach)
    {
        float highest = -1.5f;
        for (int step = 1; static_cast<float>(step) * 16.f <= reach; ++step)
        {
            const float distance = static_cast<float>(step) * 16.f;
            const float x = eye.x() + std::sin(heading) * distance;
            const float y = eye.y() + std::cos(heading) * distance;
            highest = std::max(highest, std::atan2(ground(x, y) - eye.z(), distance));
        }
        return highest;
    }

    TEST(MWRenderLightningBolt, finds_the_lowest_land_horizon)
    {
        const osg::Vec3f eye(0.f, 0.f, 100.f);
        const Clockwork::BoltGround flat = [](float, float) { return 0.f; };
        const float open = std::atan2(-100.f, 1000.f);
        EXPECT_NEAR(Clockwork::boltHorizon(flat, eye, 0.f, 0.5f, 1000.f), open, 1e-3f);
        // A ridge to the north hides the horizon there alone.
        const Clockwork::BoltGround ridge
            = [](float x, float y) { return y > 400.f && std::abs(x) < 300.f ? 300.f : 0.f; };
        EXPECT_NEAR(Clockwork::boltHorizon(ridge, eye, 0.f, 0.f, 1000.f), std::atan2(200.f, 400.f), 0.05f);
        EXPECT_NEAR(Clockwork::boltHorizon(ridge, eye, 0.f, 1.5f, 1000.f), open, 1e-3f);
        EXPECT_NEAR(Clockwork::boltHorizon(ridge, eye, -1.5f, 0.f, 1000.f), open, 1e-3f);
    }

    TEST(MWRenderLightningBolt, lands_behind_the_land_in_view)
    {
        constexpr float reach = 45000.f;
        const Clockwork::BoltGround land = rollingLand;
        for (const auto& [seed, light] : sampleStrikes())
        {
            // Eyes on ridges, in valleys and by the sea.
            osg::Vec3f eye(static_cast<float>(seed % 9000) - 4500.f, static_cast<float>(seed % 7000) - 3500.f, 0.f);
            eye.z() = land(eye.x(), eye.y()) + 120.f;
            const Clockwork::BoltShape shape = Clockwork::landBolt(seed, light, land, eye, reach);
            const Clockwork::BoltChannel& trunk = shape.mChannels[0];
            const osg::Vec3f& end = shape.mPoints[trunk.mFirst + trunk.mCount - 1].mPosition;
            // The lower end sits under the land where it points.
            const float heading = std::atan2(end.x(), end.y());
            EXPECT_LT(elevationOf(end), silhouette(land, eye, heading, reach) - 0.01f) << seed;
            EXPECT_LT(elevationOf(end), -0.01f) << seed;
            // The top still stands over the light.
            EXPECT_LT(headingGap(shape.mTop, light), 1e-4f) << seed;
        }
    }

    TEST(MWRenderLightningBolt, stands_at_the_land_it_lands_behind)
    {
        const Clockwork::BoltShape shape = Clockwork::makeBolt(1701, flashFrom(0.4f, 0.5f), -0.05f);
        const osg::ref_ptr<osg::Geometry> near = Clockwork::boltGeometry(shape);
        const osg::ref_ptr<osg::Geometry> far = Clockwork::boltGeometry(shape, 11000.f);
        const auto& nearVertices = static_cast<const osg::Vec3Array&>(*near->getVertexArray());
        const auto& farVertices = static_cast<const osg::Vec3Array&>(*far->getVertexArray());
        ASSERT_EQ(nearVertices.size(), farVertices.size());
        // Farther away for depth, the same shape on screen.
        for (std::size_t vertex = 0; vertex < farVertices.size(); ++vertex)
        {
            EXPECT_NEAR(farVertices[vertex].length(), 11000.f, 11000.f * 0.05f) << vertex;
            EXPECT_NEAR((farVertices[vertex] * (Clockwork::sBoltDistance / 11000.f) - nearVertices[vertex]).length(),
                0.f, 1e-2f)
                << vertex;
        }
    }

    TEST(MWRenderLightningBolt, thins_and_dims_the_deeper_branches)
    {
        for (const auto& [seed, light] : sampleStrikes())
        {
            const Clockwork::BoltShape shape = Clockwork::makeBolt(seed, light);
            const Clockwork::BoltChannel& trunk = shape.mChannels[0];
            float widest = 0.f;
            for (std::uint32_t index = trunk.mFirst; index < trunk.mFirst + trunk.mCount; ++index)
                widest = std::max(widest, shape.mPoints[index].mWidth);
            // The trunk narrows into the cloud.
            EXPECT_LT(shape.mPoints[trunk.mFirst].mWidth, 0.75f * widest) << seed;
            EXPECT_LT(shape.mPoints[trunk.mFirst].mGlow, 0.75f) << seed;
            for (std::size_t channel = 1; channel < shape.mChannels.size(); ++channel)
            {
                const Clockwork::BoltChannel& twig = shape.mChannels[channel];
                const Clockwork::BoltPoint& root = shape.mPoints[twig.mFirst];
                // It forks from a channel one level up.
                const Clockwork::BoltPoint* parent = nullptr;
                for (const Clockwork::BoltChannel& other : shape.mChannels)
                    if (other.mDepth + 1 == twig.mDepth)
                        for (std::uint32_t index = other.mFirst; index < other.mFirst + other.mCount; ++index)
                            if (shape.mPoints[index].mPosition == root.mPosition)
                                parent = &shape.mPoints[index];
                ASSERT_NE(parent, nullptr) << seed << ' ' << channel;
                EXPECT_LE(root.mWidth, 0.6f * parent->mWidth + 1e-6f) << seed << ' ' << channel;
                EXPECT_LE(root.mGlow, 0.6f * parent->mGlow + 1e-6f) << seed << ' ' << channel;
                // Thinner and dimmer to a dark tip.
                for (std::uint32_t index = twig.mFirst + 1; index < twig.mFirst + twig.mCount; ++index)
                {
                    EXPECT_LE(shape.mPoints[index].mWidth, shape.mPoints[index - 1].mWidth) << seed;
                    EXPECT_LT(shape.mPoints[index].mGlow, shape.mPoints[index - 1].mGlow) << seed;
                }
                EXPECT_EQ(shape.mPoints[twig.mFirst + twig.mCount - 1].mGlow, 0.f) << seed;
            }
        }
    }

    TEST(MWRenderWeatherLight, leaves_the_sun_whole_at_night_indoors_and_at_zero)
    {
        const osg::ref_ptr<osg::Image> image = halfCover();
        const Clockwork::WeatherSky day = coveredSky(image.get(), 0.f);
        const Clockwork::WeatherLightState lit = lightState({ 1.f }, day);
        // Full cover takes 40 percent at 1; this covers half.
        EXPECT_NEAR(lit.mCloudShade.x(), 0.2f, 1e-3f);
        EXPECT_FLOAT_EQ(lit.mCloudShade.y(), 0.f);
        Clockwork::WeatherSky night = day;
        night.mDay = 0.f;
        EXPECT_FLOAT_EQ(lightState({ 1.f }, night).mCloudShade.x(), 0.f);
        Clockwork::WeatherSky inside = day;
        inside.mExterior = false;
        EXPECT_FLOAT_EQ(lightState({ 1.f }, inside).mCloudShade.x(), 0.f);
        EXPECT_FLOAT_EQ(lightState({ 0.f }, day).mCloudShade.x(), 0.f);
    }

    TEST(MWRenderWeatherLight, softens_the_sun_with_cover_and_fog)
    {
        using Clockwork::sunSoftness;
        // Zero keeps the base width in every weather.
        for (const float cover : { 0.f, 0.74f, 1.f })
            EXPECT_EQ(sunSoftness(2.f, 0.f, cover, 2.8f), osg::Vec4f(2.f, Clockwork::sSunSoftest, 0.f, 2.f));
        for (const float weather : { 0.5f, 1.f, Clockwork::sSunWeatherTop })
        {
            osg::Vec4f last = sunSoftness(2.f, weather, 0.f, 0.7f);
            for (int step = 1; step <= 20; ++step)
            {
                const osg::Vec4f next = sunSoftness(2.f, weather, step / 20.f, 0.7f);
                EXPECT_GE(next.x(), last.x());
                EXPECT_GE(next.z(), last.z());
                EXPECT_LE(next.y(), last.y());
                last = next;
            }
            last = sunSoftness(2.f, weather, 0.25f, 0.5f);
            for (int step = 1; step <= 25; ++step)
            {
                const osg::Vec4f next = sunSoftness(2.f, weather, 0.25f, 0.5f + step * 0.1f);
                EXPECT_GE(next.x(), last.x());
                EXPECT_LE(next.x(), 2.f * (1.f + 3.f * weather));
                EXPECT_GE(next.y(), Clockwork::sSunWidest);
                EXPECT_EQ(next.w(), 2.f);
                last = next;
            }
        }
        // Vanilla's clear, foggy and overcast at the top.
        const float top = Clockwork::sSunWeatherTop;
        EXPECT_NEAR(sunSoftness(2.f, top, 0.254f, 0.69f).x(), 2.f, 0.01f);
        const osg::Vec4f foggy = sunSoftness(2.f, top, 0.788f, 1.f);
        EXPECT_NEAR(foggy.y(), Clockwork::sSunWidest, 0.01f);
        EXPECT_EQ(foggy.z(), 0.f);
    }

    TEST(MWRenderWeatherLight, keeps_a_soft_sun_shadow_under_overcast)
    {
        using Clockwork::sunSoftness;
        // Overcast keeps at least 60 percent of the shadow.
        for (const float weather : { 0.25f, 0.5f, 1.f, Clockwork::sSunWeatherTop })
            for (int step = 0; step <= 20; ++step)
                EXPECT_LE(sunSoftness(2.f, weather, step / 20.f, 1.f).z(), 0.4f);
        EXPECT_FLOAT_EQ(sunSoftness(2.f, 1.f, 1.f, 0.7f).z(), 0.4f);
        // Below one the setting scales the fade.
        EXPECT_FLOAT_EQ(sunSoftness(2.f, 0.5f, 1.f, 0.7f).z(), 0.2f);
        // A hidden sun spreads to the widest the setting allows.
        for (const float weather : { 0.5f, 1.f, Clockwork::sSunWeatherTop })
        {
            const osg::Vec4f hidden = sunSoftness(2.f, weather, 1.f, 0.7f);
            EXPECT_GT(hidden.x(), sunSoftness(2.f, weather, 0.85f, 0.7f).x());
            EXPECT_FLOAT_EQ(hidden.x(), 2.f * (1.f + 3.f * weather));
            const float narrowing = std::min(weather / Clockwork::sSunWeatherTop, 1.f);
            EXPECT_FLOAT_EQ(
                hidden.y(), Clockwork::sSunSoftest - (Clockwork::sSunSoftest - Clockwork::sSunWidest) * narrowing);
        }
        // Vanilla's clear, cloudy and foggy at the default.
        struct Sky
        {
            float mCover;
            float mFogDepth;
            osg::Vec4f mSoft;
        };
        const std::array<Sky, 3> unchanged{ {
            { 0.253f, 0.69f, { 2.000267f, 7.999941f, 0.f, 2.f } },
            { 0.738f, 0.72f, { 5.101279f, 7.310827f, 0.f, 2.f } },
            { 0.787f, 1.f, { 8.f, 6.666667f, 0.f, 2.f } },
        } };
        for (const Sky& sky : unchanged)
            EXPECT_NEAR((sunSoftness(2.f, 1.f, sky.mCover, sky.mFogDepth) - sky.mSoft).length(), 0.f, 1e-5f);
    }

    TEST(MWRenderWeatherLight, flashLiftsStormFade)
    {
        // Vanilla's storm cloud is opaque throughout.
        constexpr std::size_t side = 16;
        const osg::ref_ptr<osg::Image> storm = makePixels(
            static_cast<int>(side), static_cast<int>(side), GL_RGBA, std::vector<unsigned char>(side * side * 4, 255));
        Clockwork::WeatherSky sky = coveredSky(storm.get(), 0.f);
        Clockwork::WeatherAmounts amounts;
        amounts.mSunSoftness = 2.f;
        amounts.mSunWeather = 1.f;
        const osg::Vec4f hidden = lightState(amounts, sky).mSunSoft;
        EXPECT_FLOAT_EQ(hidden.z(), 0.4f);
        EXPECT_GT(hidden.x(), 2.f);
        const osg::Vec4f clear(2.f, Clockwork::sSunSoftest, 0.f, 2.f);
        sky.mFlash = 1.f;
        EXPECT_EQ(lightState(amounts, sky).mSunSoft, clear);
        sky.mFlash = 0.25f;
        const osg::Vec4f fading = lightState(amounts, sky).mSunSoft;
        EXPECT_NEAR((fading - (hidden * 0.75f + clear * 0.25f)).length(), 0.f, 1e-5f);
    }

    const osg::Vec3f sLuminance(0.2126f, 0.7152f, 0.0722f);

    /// Level ground under a night storm's opaque cloud.
    class StormGround
    {
    public:
        StormGround()
        {
            // Morrowind.ini's thunderstorm night sky.
            mSky.mSkyColour = osg::Vec4f(19.f, 20.f, 22.f, 255.f) / 255.f;
            mAmounts.mSkyLight = 1.f;
            mAmounts.mSunSoftness = 2.f;
            mAmounts.mSunWeather = 1.f;
        }

        /// The shadow's fade under a flash's hold.
        float fade(float flash) { return state(flash).mSunSoft.z(); }

        /// Luminance lit, then in the light's shadow.
        std::pair<float, float> luminance(const Clockwork::LightningLight& light)
        {
            const Clockwork::WeatherLightState weather = state(light.mStrength);
            const osg::Vec3f above
                = osg::componentMultiply(osg::Vec3f(light.mAmbient.x(), light.mAmbient.y(), light.mAmbient.z()),
                    osg::Vec3f(1.f, 1.f, 1.f) + weather.mSkyLight);
            const osg::Vec3f direct = osg::Vec3f(light.mDiffuse.x(), light.mDiffuse.y(), light.mDiffuse.z())
                * std::max(lightDirection(light).z(), 0.f);
            return { (above + direct) * sLuminance, (above + direct * weather.mSunSoft.z()) * sLuminance };
        }

    private:
        Clockwork::WeatherLightState state(float flash)
        {
            mSky.mFlash = flash;
            mWeather.advance(mAmounts, mSky, 0.f);
            Clockwork::WeatherLightState result;
            mWeather.write(result);
            return result;
        }

        osg::ref_ptr<osg::Image> mCloud
            = makePixels(16, 16, GL_RGBA, std::vector<unsigned char>(std::size_t{ 16 } * 16 * 4, 255));
        Clockwork::WeatherSky mSky = coveredSky(mCloud.get(), 0.f);
        Clockwork::WeatherAmounts mAmounts;
        Clockwork::WeatherLight mWeather;
    };

    TEST(MWRenderWeatherLight, casts_contrasted_flash_shadows)
    {
        StormGround ground;
        // Level ground's luminance, lit over shadowed.
        const auto contrast = [&](const Clockwork::LightningLight& light) {
            const auto [lit, shadowed] = ground.luminance(light);
            return lit / shadowed;
        };
        const osg::Vec4f sun(0.f, -0.2f, 1.f, 0.f);
        // The middle of a strike's rise, 0.35 to 0.8.
        const osg::Vec3f bolt = flashFrom(1.f, std::asin(0.575f));
        // A full strike's peak leaves shadow a quarter of lit.
        EXPECT_GE(contrast(strikeLight(sun, bolt, 1.f, 0.f)), 4.f);
        // The fading tail outlasts the channel.
        const float tail = stormLight(sun, strikePulse(bolt, 1.f, 0.5f, {})).mBolt;
        EXPECT_GT(tail, 0.f);
        EXPECT_LT(tail, 0.2f);
        // After the pulse the storm's light returns unchanged.
        const Clockwork::LightningLight after = strikeLight(sun, bolt, 1.f, 2.f);
        EXPECT_EQ(after.mPosition, sun);
        EXPECT_EQ(after.mAmbient, osg::Vec4f(0.19f, 0.2f, 0.21f, 1.f));
        EXPECT_EQ(after.mDiffuse, osg::Vec4f(0.22f, 0.3f, 0.43f, 1.f));
        EXPECT_FLOAT_EQ(after.mStrength, 0.f);
        EXPECT_FLOAT_EQ(after.mBolt, 0.f);
        EXPECT_FLOAT_EQ(ground.fade(0.f), 0.4f);
    }

    /// Strike seeds as the weather rolls them.
    std::array<std::uint32_t, 16> strikeSeeds()
    {
        Misc::Rng::Generator rolls(24681357);
        std::array<std::uint32_t, 16> seeds;
        for (std::uint32_t& seed : seeds)
        {
            seed = MWWorld::lightningSeed(rolls);
            rolls.discard(3);
        }
        return seeds;
    }

    /// The direct light's luminance.
    float directOf(const Clockwork::LightningLight& light)
    {
        return osg::Vec3f(light.mDiffuse.x(), light.mDiffuse.y(), light.mDiffuse.z()) * sLuminance;
    }

    TEST(MWRenderWeatherLight, turns_shadows_back_unseen)
    {
        StormGround ground;
        const osg::Vec4f sun(0.f, -0.2f, 1.f, 0.f);
        const Clockwork::LightningLight rest = stormLight(sun, Lightning{});
        const osg::Vec3f sunward = lightDirection(rest);
        const osg::Vec3f bolt = flashFrom(1.f, std::asin(0.575f));
        const float restDirect = directOf(rest);
        // A shadow this deep, a degree off both, shows turning.
        constexpr float faint = 0.02f;
        const float degree = osg::DegreesToRadians(1.f);
        for (const float strength : { 1.f, 2.f })
            for (const float strike : { 1.f, 0.25f })
                for (const std::uint32_t seed : strikeSeeds())
                {
                    SCOPED_TRACE(testing::Message() << strength << ' ' << strike << ' ' << seed);
                    float channelEnd = 0.f;
                    float flashEnd = 0.f;
                    float darkStart = -1.f;
                    float darkEnd = -1.f;
                    float previous = 0.f;
                    int turning = 0;
                    int ambientChanged = 0;
                    int risingWrong = 0;
                    Clockwork::LightningLight light;
                    for (int step = 0; step <= 2000; ++step)
                    {
                        const float seconds = static_cast<float>(step) / 1000.f;
                        // The weather stops the strokes with the pulse.
                        const bool pulsing = MWWorld::decayFlash(MWWorld::sLightningPulse, 4.f, seconds) > 0.f;
                        const Lightning pulse = strikePulse(bolt, strike, seconds,
                            pulsing ? MWWorld::lightningStrokes(seed, seconds) : MWWorld::LightningStrokes{});
                        light = stormLight(sun, pulse, strength);
                        const auto [lit, shadowed] = ground.luminance(light);
                        const float fromBolt = angleBetween(lightDirection(light), bolt);
                        const float fromSun = angleBetween(lightDirection(light), sunward);
                        turning += 1.f - shadowed / lit > faint && std::min(fromBolt, fromSun) > degree ? 1 : 0;
                        const float direct = directOf(light);
                        channelEnd = pulse.mChannel > 0.f ? seconds : channelEnd;
                        flashEnd = fromBolt < degree && direct > 0.f ? seconds : flashEnd;
                        if (direct <= 0.f)
                        {
                            darkStart = darkStart < 0.f ? seconds : darkStart;
                            darkEnd = seconds;
                        }
                        // Past vanilla's flash the ambient is the storm's.
                        ambientChanged += pulse.mBrightness <= 0.f && light.mAmbient != rest.mAmbient ? 1 : 0;
                        // After the dark the sun's light only fades in.
                        if (darkEnd >= 0.f && darkEnd < seconds)
                            risingWrong += fromSun > degree || direct < previous || direct > restDirect ? 1 : 0;
                        previous = direct;
                    }
                    EXPECT_EQ(turning, 0);
                    // The flash outlasts the drawn bolt, a little.
                    EXPECT_GT(flashEnd, channelEnd);
                    EXPECT_LE(flashEnd - channelEnd, 0.5f);
                    // Then no direct light for three frames at 60 fps.
                    EXPECT_GT(darkStart, flashEnd);
                    EXPECT_GE(darkEnd - darkStart, 0.05f);
                    EXPECT_EQ(ambientChanged, 0);
                    EXPECT_EQ(risingWrong, 0);
                    // The pulse ends in the storm's own light.
                    EXPECT_EQ(light.mPosition, rest.mPosition);
                    EXPECT_EQ(light.mAmbient, rest.mAmbient);
                    EXPECT_EQ(light.mDiffuse, rest.mDiffuse);
                    EXPECT_FLOAT_EQ(light.mStrength, 0.f);
                }
    }

    TEST(MWRenderWeatherLight, decaysAfterChannel)
    {
        StormGround ground;
        const osg::Vec4f sun(0.f, -0.2f, 1.f, 0.f);
        const osg::Vec3f bolt = flashFrom(1.f, std::asin(0.575f));
        for (const float strength : { 1.f, 2.f })
            for (const float strike : { 0.25f, 1.f })
                for (const std::uint32_t seed : strikeSeeds())
                {
                    SCOPED_TRACE(testing::Message() << strength << ' ' << strike << ' ' << seed);
                    float previous = 0.f;
                    for (int frame = 39; frame <= 45; ++frame)
                    {
                        const float seconds = static_cast<float>(frame) / 60.f;
                        const Lightning pulse
                            = strikePulse(bolt, strike, seconds, MWWorld::lightningStrokes(seed, seconds));
                        ASSERT_FLOAT_EQ(pulse.mChannel, 0.f);
                        const auto [lit, shadowed] = ground.luminance(stormLight(sun, pulse, strength));
                        EXPECT_GT(lit, shadowed);
                        if (frame > 39)
                        {
                            EXPECT_LT(lit, previous - 1e-4f) << seconds;
                        }
                        previous = lit;
                    }
                }
    }

    TEST(MWRenderWeatherLight, readsBc7CloudAlpha)
    {
        // Mode six: transparent white, then opaque white.
        constexpr std::array<unsigned char, 32> blocks{
            0xc0,
            0xff,
            0xff,
            0xff,
            0xff,
            0xff,
            0x01,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0xc0,
            0xff,
            0xff,
            0xff,
            0xff,
            0xff,
            0xff,
            0xff,
            0x01,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
        };
        for (const unsigned int format : { GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM })
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            // Stock OSG 3.6.5 does not know BC7's block size. Supply the
            // encoded bytes explicitly, as the DDS reader does for real data.
            image->setImage(4, 8, 1, format, format, GL_UNSIGNED_BYTE,
                new unsigned char[blocks.size()], osg::Image::USE_NEW_DELETE);
            std::copy(blocks.begin(), blocks.end(), image->data());
            const Clockwork::CloudCover cover = Clockwork::makeCloudCover(*image, 4);
            EXPECT_FLOAT_EQ(cover.mMean, 0.5f);
            ASSERT_EQ(cover.mAlpha.size(), 16u);
            for (std::size_t pixel = 0; pixel < cover.mAlpha.size(); ++pixel)
                EXPECT_EQ(cover.mAlpha[pixel], pixel < 8 ? 0 : 255);

            Clockwork::WeatherAmounts amounts;
            amounts.mSunSoftness = 2.f;
            amounts.mSunWeather = 1.f;
            EXPECT_FLOAT_EQ(lightState(amounts, coveredSky(image, 0.f)).mSunSoft.z(), 0.f);
        }
    }

    TEST(MWRenderWeatherLight, packs_both_layers_with_every_level)
    {
        const osg::ref_ptr<osg::Image> image = halfCover();
        const Clockwork::CloudCover cover = Clockwork::makeCloudCover(*image, Clockwork::sCloudSide);
        EXPECT_NEAR(cover.mMean, 0.5f, 1e-3f);
        const Clockwork::CloudTexels texels
            = Clockwork::packCloudTexels(cover, Clockwork::CloudCover{}, Clockwork::sCloudSide);
        EXPECT_EQ(texels.mLevels, Clockwork::sCloudLevels);
        std::size_t bytes = 0;
        for (std::uint32_t side = Clockwork::sCloudSide; side > 0; side /= 2)
            bytes += std::size_t{ side } * side * 2;
        ASSERT_EQ(texels.mBytes.size(), bytes);
        // Rows follow the image's: covered first, then clear.
        EXPECT_EQ(texels.mBytes[0], 255);
        EXPECT_EQ(texels.mBytes[1], 0);
        EXPECT_EQ(texels.mBytes[(std::size_t{ Clockwork::sCloudSide } * (Clockwork::sCloudSide - 1)) * 2], 0);
        // The last level holds the mean.
        EXPECT_NEAR(texels.mBytes[bytes - 2], 128, 1);
    }

    TEST(MWRenderWeatherLight, hides_the_sky_most_under_overcast)
    {
        std::vector<unsigned char> pixels(std::size_t{ 16 } * 16 * 4, 255);
        const osg::ref_ptr<osg::Image> overcast = makePixels(16, 16, GL_RGBA, pixels);
        const osg::ref_ptr<osg::Image> half = halfCover();
        EXPECT_FLOAT_EQ(lightState({ 0.f, 0.f, 0.f, 1.f }, coveredSky(overcast.get(), 0.f)).mSkyVisibility, 1.f);
        EXPECT_NEAR(lightState({ 0.f, 0.f, 0.f, 1.f }, coveredSky(half.get(), 0.f)).mSkyVisibility, 0.25f, 1e-3f);
        // Clear skies' quarter cover skips the reads.
        std::vector<unsigned char> clear(std::size_t{ 16 } * 16 * 4, 255);
        for (std::size_t texel = 0; texel < std::size_t{ 16 } * 16; ++texel)
            clear[texel * 4 + 3] = texel % 4 == 0 ? 255 : 0;
        const osg::ref_ptr<osg::Image> wisps = makePixels(16, 16, GL_RGBA, clear);
        EXPECT_FLOAT_EQ(lightState({ 0.f, 0.f, 0.f, 1.f }, coveredSky(wisps.get(), 0.f)).mSkyVisibility, 0.f);
        EXPECT_NEAR(lightState({ 0.f, 0.f, 0.f, 2.f }, coveredSky(wisps.get(), 0.f)).mSkyVisibility, 0.125f, 1e-3f);
        EXPECT_FLOAT_EQ(lightState({ 0.f, 0.f, 0.f, 0.f }, coveredSky(overcast.get(), 0.f)).mSkyVisibility, 0.f);
        Clockwork::WeatherSky inside = coveredSky(overcast.get(), 0.f);
        inside.mExterior = false;
        EXPECT_FLOAT_EQ(lightState({ 0.f, 0.f, 0.f, 1.f }, inside).mSkyVisibility, 0.f);
    }

    TEST(MWRenderWeatherLight, bends_a_bow_only_as_the_rain_clears)
    {
        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        sky.mDay = 1.f;
        sky.mSkySun = { 0.f, -3.f, 1.f };
        const Clockwork::WeatherAmounts amounts{ 0.f, 0.f, 0.f, 0.f, 1.f };
        Clockwork::WeatherLight light;
        const auto bow = [&](float rain, float glare, float seconds) {
            sky.mRain = rain;
            sky.mGlare = glare;
            light.advance(amounts, sky, seconds);
            Clockwork::WeatherLightState state;
            light.write(state);
            return state.mRainbow;
        };
        // Rain under a hidden sun draws none.
        EXPECT_FLOAT_EQ(bow(1.f, 0.f, 1.f).w(), 0.f);
        // The sun comes out; the last second's rain is remembered.
        const osg::Vec4f clearing = bow(0.2f, 0.1f, 1.f);
        EXPECT_NEAR(clearing.w(), 4.f * std::exp(-1.f / 120.f) * 0.1f, 1e-4f);
        osg::Vec3f away(0.f, 3.f, -1.f);
        away.normalize();
        EXPECT_NEAR((osg::Vec3f(clearing.x(), clearing.y(), clearing.z()) - away).length(), 0.f, 1e-5f);
        // It fades within minutes of the rain's end.
        EXPECT_GT(bow(0.f, 1.f, 60.f).w(), 0.5f);
        EXPECT_LT(bow(0.f, 1.f, 600.f).w(), 0.05f);
        sky.mDay = 0.f;
        EXPECT_FLOAT_EQ(bow(1.f, 1.f, 1.f).w(), 0.f);
    }

    TEST(MWRenderWeatherLight, leans_the_ambient_above_toward_the_sky)
    {
        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        // Vanilla's clear day sky.
        sky.mSkyColour = osg::Vec4f(95.f, 135.f, 203.f, 255.f) / 255.f;
        const Clockwork::WeatherLightState state = lightState({ 0.f, 1.f }, sky);
        const osg::Vec3f above = osg::Vec3f(1.f, 1.f, 1.f) + state.mSkyLight;
        const osg::Vec3f below = osg::Vec3f(1.f, 1.f, 1.f) - state.mSkyLight;
        // Brighter and bluer above, warmer below.
        EXPECT_GT(above.z(), above.x());
        EXPECT_GT(below.x(), below.z());
        EXPECT_GT(above * osg::Vec3f(0.2126f, 0.7152f, 0.0722f), below * osg::Vec3f(0.2126f, 0.7152f, 0.0722f));
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_GT(below[channel], 0.f);
        Clockwork::WeatherSky inside = sky;
        inside.mExterior = false;
        EXPECT_EQ(lightState({ 0.f, 1.f }, inside).mSkyLight, osg::Vec3f());
        EXPECT_EQ(lightState({ 0.f, 0.f }, sky).mSkyLight, osg::Vec3f());
    }

    TEST_F(MWRenderGpuSceneVk, averages_the_sky_light_to_the_ambient)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        sky.mSkyColour = osg::Vec4f(95.f, 135.f, 203.f, 255.f) / 255.f;
        const Clockwork::WeatherLightState weather = lightState({ 0.f, 2.f }, sky);
        for (const bool perPixel : { false, true })
        {
            // Ambient alone: the sun's diffuse is zero.
            Scene plain(value);
            FloorFixture plainFloor = makeFloor(plain, perPixel);
            const ShadowRender reference = renderFloor(value, plain, plainFloor, weather, 0.f);
            std::array<ShadowRender, 3> faces;
            const std::array<osg::Vec3f, 3> normals{ osg::Vec3f(0.f, 0.f, 1.f), osg::Vec3f(0.f, 0.f, -1.f),
                osg::Vec3f(1.f, 0.f, 0.f) };
            for (std::size_t face = 0; face < faces.size(); ++face)
            {
                Scene lit(value, { { "skyLight", "1" } });
                FloorFixture floor = makeFloor(lit, perPixel, normals[face]);
                faces[face] = renderFloor(value, lit, floor, weather, 0.f);
            }
            // A level normal keeps vanilla's ambient exactly.
            EXPECT_EQ(faces[2].mPixels, reference.mPixels) << perPixel;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const auto at = [&](const ShadowRender& frame) {
                    return std::to_integer<int>(frame.mPixels[(std::size_t{ 32 } * sFloorWidth + 32) * 4 + channel]);
                };
                // Opposite faces average vanilla's ambient.
                EXPECT_NEAR(0.5 * (at(faces[0]) + at(faces[1])), at(reference), 1.0) << perPixel << ' ' << channel;
                EXPECT_NE(at(faces[0]), at(faces[1])) << perPixel << ' ' << channel;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, lets_the_sun_through_backlit_leaves_alone)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        const Clockwork::WeatherLightState weather = lightState({ 0.f, 0.f, 1.f }, sky);
        ASSERT_FLOAT_EQ(weather.mFoliage, 0.5f);
        Scene plain(value);
        FloorFixture plainFloor = makeFloor(plain);
        Scene lit(value, { { "backlitFoliage", "1" } });
        FloorFixture leaf = makeFloor(lit, false, { 0.f, 0.f, 1.f }, true);
        Scene unmarked(value, { { "backlitFoliage", "1" } });
        FloorFixture board = makeFloor(unmarked);
        for (const float sun : { 1.f, -1.f })
        {
            const ShadowRender reference = renderFloor(value, plain, plainFloor, weather, 0.6f, sun);
            // State without the mark stays out: hair, fences, banners.
            EXPECT_EQ(renderFloor(value, unmarked, board, weather, 0.6f, sun).mPixels, reference.mPixels) << sun;
            const ShadowRender leaves = renderFloor(value, lit, leaf, weather, 0.6f, sun);
            if (sun > 0.f)
            {
                // The sun in front of the leaf adds nothing.
                EXPECT_EQ(leaves.mPixels, reference.mPixels);
                continue;
            }
            // The centre pixel's ray meets the sun at cosine 0.9839.
            const float lobe = std::pow(1000.f / std::sqrt(2.f * 128.f * 128.f + 1000.f * 1000.f), 4.f);
            const float added = shade(leaves, 0.5f, 0.5f) - shade(reference, 0.5f, 0.5f);
            EXPECT_NEAR(added, 0.5f * 0.6f * lobe, 2.f / 255.f);
            // Never more than the setting's share of the sun.
            for (const float x : { 0.1f, 0.5f, 0.9f })
                EXPECT_LE(shade(leaves, x, x) - shade(reference, x, x), 0.5f * 0.6f + 1.f / 255.f) << x;
        }
    }

    TEST_F(MWRenderGpuSceneVk, passes_a_lamp_through_a_leaf_toward_the_eye)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        const Clockwork::WeatherLightState weather = lightState({}, sky);
        // One unfaded lamp 100 units from the centre, and none.
        const auto lamp = [](float x, float z) {
            GpuSceneVkFixture::Cluster cluster = lampCluster({ x, 0.f, z });
            cluster.mLights.front().mRadius = 20000.f;
            cluster.mFar = 1.e6f;
            return cluster;
        };
        GpuSceneVkFixture::Cluster dark = lamp(0.f, 100.f);
        dark.mLights.clear();
        // A lamp's added light at the centre, seen from above.
        const auto added = [&](const osg::Vec3f& normal, bool foliage, const GpuSceneVkFixture::Cluster& cluster) {
            Scene scene(value, { { "backlitFoliage", "1" } });
            scene.mScene->setMaterialValues({ 4.f, 0.f, 1.f });
            FloorFixture floor = makeFloor(scene, true, normal, foliage, 0.f, 64.f);
            const float unlit
                = shade(renderFloor(value, scene, floor, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &dark), 0.5f, 0.5f);
            const float lit = shade(
                renderFloor(value, scene, floor, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &cluster), 0.5f, 0.5f);
            return lit - unlit;
        };
        const osg::Vec3f up(0.f, 0.f, 1.f);
        for (const float cosine : { 1.f, 0.6f })
        {
            SCOPED_TRACE(cosine);
            const float x = 100.f * std::sqrt(1.f - cosine * cosine);
            const float direct = added(up, false, lamp(x, 100.f * cosine));
            ASSERT_GT(direct, 0.3f);
            // Behind the leaf: half, scaled by the sun's lobe.
            EXPECT_NEAR(added(up, true, lamp(x, -100.f * cosine)), 0.5f * direct * std::pow(cosine, 4.f), 2.f / 255.f);
        }
        // A steep leaf's back, the lamp on the eye's side.
        EXPECT_NEAR(added(osg::Vec3f(-1.f, 0.f, -0.05f), true, lamp(60.f, -80.f)), 0.f, 1.f / 255.f);
    }

    TEST_F(MWRenderGpuSceneVk, lets_the_bolt_light_past_white)
    {
        Device& value = shared();

        Scene scene(value);
        FloorFixture floor = makeRampFloor(scene, false);
        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        // Twice the light a face takes, from straight above.
        const ShadowRender clamped = renderFloor(value, scene, floor, lightState({}, sky), 2.f);
        sky.mBolt = 0.5f;
        const ShadowRender lifted = renderFloor(value, scene, floor, lightState({}, sky), 2.f);
        for (const float x : { 0.1f, 0.5f })
        {
            ASSERT_GT(shade(clamped, x, 0.5f), 0.2f) << x;
            EXPECT_NEAR(shade(lifted, x, 0.5f), 1.5f * shade(clamped, x, 0.5f), 2.f / 255.f) << x;
        }
    }

    TEST_F(MWRenderGpuSceneVk, lights_a_drop_from_any_side)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        const Clockwork::WeatherLightState rest = lightState({}, sky);
        sky.mBolt = 0.8f;
        const Clockwork::WeatherLightState flash = lightState({}, sky);
        Scene drops(value, { { "particle", "1" }, { "simpleLighting", "1" } });
        // A sun of 0.5 overhead lights the up face only.
        std::array<float, 2> before{};
        for (std::size_t face = 0; face < before.size(); ++face)
        {
            FloorFixture drop = makeFloor(drops, false, { 0.f, 0.f, face == 0 ? 1.f : -1.f });
            before[face] = shade(renderFloor(value, drops, drop, rest, 0.5f), 0.5f, 0.5f);
            const float after = shade(renderFloor(value, drops, drop, flash, 0.5f), 0.5f, 0.5f);
            EXPECT_NEAR(after - before[face], 0.25f * 0.8f, 2.f / 255.f) << face;
        }
        EXPECT_NEAR(before[0] - before[1], 0.5f, 2.f / 255.f);
    }

    TEST_F(MWRenderGpuSceneVk, glows_a_flake_by_half_a_lamp)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        Clockwork::WeatherLightState weather = lightState({}, sky);
        weather.mSurfaceStrength = 0.5f;
        // A lamp of 0.8 reaching every corner unfaded, and none.
        GpuSceneVkFixture::Cluster lamp = lampCluster({ 0.f, 0.f, 100.f });
        lamp.mLights.front().mRadius = 20000.f;
        lamp.mFar = 1.e6f;
        GpuSceneVkFixture::Cluster dark = lamp;
        dark.mLights.clear();
        for (const bool pointLighting : { true, false })
        {
            SCOPED_TRACE(pointLighting);
            Scene flakes(value,
                { { "particle", "1" }, { "simpleLighting", "1" }, { "surfaceWeather", "1" },
                    { "particlePointLighting", pointLighting ? "1" : "0" } });
            FloorFixture flake = makeFloor(flakes);
            const float unlit = shade(
                renderFloor(value, flakes, flake, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &dark), 0.5f, 0.5f);
            const float lit = shade(
                renderFloor(value, flakes, flake, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &lamp), 0.5f, 0.5f);
            // Glow 0.75 of the lamp at surface strength 0.5.
            EXPECT_NEAR(lit - unlit, pointLighting ? 0.75f * 0.8f * 0.5f : 0.f, 2.f / 255.f);
        }
    }

    /// The centre pixel's colour.
    std::array<float, 3> centreColour(const ShadowRender& frame)
    {
        const std::size_t index = (std::size_t{ frame.mHeight } / 2 * frame.mWidth + frame.mWidth / 2) * 4;
        return { std::to_integer<int>(frame.mPixels[index]) / 255.f,
            std::to_integer<int>(frame.mPixels[index + 1]) / 255.f,
            std::to_integer<int>(frame.mPixels[index + 2]) / 255.f };
    }

    TEST_F(MWRenderGpuSceneVk, negative_lights_take_a_drops_ambient)
    {
        Device& value = shared();

        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        Clockwork::WeatherLightState weather = lightState({}, sky);
        weather.mSurfaceStrength = 0.5f;
        // A warm lamp lighting every corner unfaded, and none.
        GpuSceneVkFixture::Cluster warm = lampCluster({ 0.f, 0.f, 100.f });
        warm.mLights.front().mRadius = 20000.f;
        warm.mLights.front().mDiffuse = osg::Vec4f(0.65f, 0.37f, 0.11f, 1.f);
        warm.mFar = 1.e6f;
        GpuSceneVkFixture::Cluster dark = warm;
        dark.mLights.clear();
        Scene drops(value,
            { { "particle", "1" }, { "simpleLighting", "1" }, { "surfaceWeather", "1" },
                { "particlePointLighting", "1" } });
        FloorFixture drop = makeFloor(drops);
        // Grey ambient fully taken, then a cool one partly.
        const std::array<std::pair<osg::Vec4f, float>, 2> cases{ {
            { osg::Vec4f(0.2f, 0.2f, 0.2f, 1.f), 1.f },
            { osg::Vec4f(0.1f, 0.2f, 0.3f, 1.f), 0.2f },
        } };
        for (const auto& [ambient, strength] : cases)
        {
            SCOPED_TRACE(strength);
            GpuSceneVkFixture::Cluster both = warm;
            SceneUtil::PointLight negative = warm.mLights.front();
            negative.mDiffuse = osg::Vec4f(-strength, -strength, -strength, 1.f);
            both.mLights.push_back(negative);
            const std::array<float, 3> unlit = centreColour(
                renderFloor(value, drops, drop, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &dark, nullptr, &ambient));
            const std::array<float, 3> lit = centreColour(
                renderFloor(value, drops, drop, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &warm, nullptr, &ambient));
            const std::array<float, 3> pixel = centreColour(
                renderFloor(value, drops, drop, weather, 0.f, 1.f, 0.f, 0.f, std::nullopt, &both, nullptr, &ambient));
            // A negative lamp takes the glow its mirror would give.
            const float take = 0.75f * 0.5f * strength;
            const float luminance = 0.2126f * ambient.r() + 0.7152f * ambient.g() + 0.0722f * ambient.b();
            const float left = std::clamp(1.f - take / luminance, 0.f, 1.f);
            for (unsigned channel = 0; channel < 3; ++channel)
            {
                EXPECT_NEAR(unlit[channel], ambient[channel], 2.f / 255.f) << channel;
                // The warm glow remains; the ambient keeps its hue.
                EXPECT_NEAR(pixel[channel], lit[channel] - unlit[channel] * (1.f - left), 2.f / 255.f) << channel;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, lights_smoke_consistently)
    {
        Device& value = shared();

        const std::array directions{ osg::Vec3f(1.f, 0.f, 0.f), osg::Vec3f(-1.f, 0.f, 0.f), osg::Vec3f(0.f, 1.f, 0.f),
            osg::Vec3f(0.f, -1.f, 0.f), osg::Vec3f(0.f, 0.f, 1.f), osg::Vec3f(0.f, 0.f, -1.f) };
        for (const int mode : { 0, 1, 2 })
        {
            SCOPED_TRACE(mode);
            const bool mapped = mode == 2;
            Scene scene(value, { { "particle", "1" }, { "particlePointLighting", "1" } });
            FloorFixture card = mapped ? makeRampFloor(scene, true)
                                       : makeFloor(scene, mode != 0, { 0.3f, 0.3f, 0.3f }, false, 0.f, 4.f);
            const float ambient = shade(renderFloor(value, scene, card, {}, 0.f), 0.5f, 0.5f);
            float previous = 0.f;
            for (std::size_t index = 0; index < directions.size(); ++index)
            {
                SCOPED_TRACE(index);
                GpuSceneVkFixture::Cluster lamp = lampCluster(directions[index] * 100.f);
                lamp.mLights.front().mRadius = 1000.f;
                lamp.mLights.front().mLinear = 0.01f;
                lamp.mFar = 1.e6f;
                const float lit
                    = shade(renderFloor(value, scene, card, {}, 0.f, 1.f, 0.f, 0.f, std::nullopt, &lamp), 0.5f, 0.5f)
                    - ambient;
                if (mapped)
                {
                    if (index == 4)
                    {
                        EXPECT_GT(lit, 0.15f);
                    }
                    if (index == 5)
                    {
                        EXPECT_LT(lit, 1.f / 255.f);
                    }
                }
                else
                {
                    EXPECT_GT(lit, 0.3f);
                    if (index != 0)
                    {
                        EXPECT_NEAR(lit, previous, 3.f / 255.f);
                    }
                    previous = lit;
                }
            }
            if (!mapped)
            {
                GpuSceneVkFixture::Cluster lamp = lampCluster({ 0.f, 0.f, -200.f });
                lamp.mLights.front().mRadius = 1000.f;
                lamp.mLights.front().mLinear = 0.01f;
                lamp.mFar = 1.e6f;
                const float far
                    = shade(renderFloor(value, scene, card, {}, 0.f, 1.f, 0.f, 0.f, std::nullopt, &lamp), 0.5f, 0.5f)
                    - ambient;
                EXPECT_GT(far, 0.2f);
                EXPECT_LT(far, previous * 0.8f);
                for (const float side : { -1.f, 1.f })
                    EXPECT_NEAR(shade(renderFloor(value, scene, card, {}, 0.4f, side), 0.5f, 0.5f) - ambient, 0.4f,
                        3.f / 255.f);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, bends_an_unmapped_normal_up_the_luminance_ramp)
    {
        Device& value = shared();

        const Shader::ShaderManager::DefineMap relief{ { "surfaceRelief", "1" } };
        for (const bool normalMapped : { false, true })
        {
            Scene plain(value);
            Scene bent(value, relief);
            bent.mScene->setMaterialValues({ 4.f, 64.f, 0.f });
            FloorFixture plainFloor = makeRampFloor(plain, normalMapped);
            FloorFixture bentFloor = makeRampFloor(bent, normalMapped);
            // Height rises along x; the normal leans toward -x.
            for (const float sunX : { -1.f, 1.f })
            {
                const ShadowRender off = renderFloor(value, plain, plainFloor, {}, 1.f, 1.f, 0.f, sunX);
                const ShadowRender on = renderFloor(value, bent, bentFloor, {}, 1.f, 1.f, 0.f, sunX);
                ASSERT_GT(shade(off, 0.5f, 0.5f), 0.1f) << normalMapped;
                if (normalMapped)
                {
                    // A normal map keeps its own normal.
                    for (std::size_t index = 0; index < off.mPixels.size(); ++index)
                        EXPECT_NEAR(
                            std::to_integer<int>(on.mPixels[index]), std::to_integer<int>(off.mPixels[index]), 1)
                            << index;
                    continue;
                }
                for (const float x : { 0.3f, 0.5f, 0.7f })
                {
                    const float ratio = shade(on, x, 0.5f) / shade(off, x, 0.5f);
                    if (sunX < 0.f)
                    {
                        EXPECT_GT(ratio, 1.05f) << x;
                    }
                    else
                    {
                        EXPECT_LT(ratio, 0.95f) << x;
                    }
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, bends_averaged_corner_normals_onto_the_face)
    {
        Device& value = shared();

        // Each quad has a scene; equal positions share a mesh.
        const Shader::ShaderManager::DefineMap correction{ { "faceNormalCorrection", "1" } };
        Scene flatPlain(value);
        Scene averagedPlain(value);
        Scene flatCorrected(value, correction);
        Scene averagedCorrected(value, correction);
        FloorFixture flatPlainFloor = makeCornerFloor(flatPlain, false);
        FloorFixture averagedPlainFloor = makeCornerFloor(averagedPlain, true);
        FloorFixture flatCorrectedFloor = makeCornerFloor(flatCorrected, false);
        FloorFixture averagedCorrectedFloor = makeCornerFloor(averagedCorrected, true);
        // A low light from -x.
        const ShadowRender flat = renderFloor(value, flatPlain, flatPlainFloor, {}, 1.f, 1.f, 0.f, -1.f);
        const ShadowRender off = renderFloor(value, averagedPlain, averagedPlainFloor, {}, 1.f, 1.f, 0.f, -1.f);
        const ShadowRender flatOn = renderFloor(value, flatCorrected, flatCorrectedFloor, {}, 1.f, 1.f, 0.f, -1.f);
        const ShadowRender on = renderFloor(value, averagedCorrected, averagedCorrectedFloor, {}, 1.f, 1.f, 0.f, -1.f);
        ASSERT_GT(shade(flat, 0.5f, 0.5f), 0.5f);

        // A face that agrees with its normals is untouched.
        for (std::size_t index = 0; index < flat.mPixels.size(); ++index)
            EXPECT_NEAR(std::to_integer<int>(flatOn.mPixels[index]), std::to_integer<int>(flat.mPixels[index]), 1)
                << index;
        // Off, the corners' normals shade the face unevenly.
        const float before = meanDistance(off, flat);
        EXPECT_GT(before, 0.05f);
        EXPECT_LT(meanDistance(on, flat), 0.5f * before);
        // Near corners, both triangles read as the face.
        const float face = shade(flat, 0.5f, 0.5f);
        for (const auto& [u, v] :
            { std::pair(0.12f, 0.19f), std::pair(0.19f, 0.12f), std::pair(0.81f, 0.88f), std::pair(0.88f, 0.81f) })
        {
            EXPECT_GT(std::abs(shade(off, u, v) - face), 0.03f) << u << ' ' << v;
            EXPECT_NEAR(shade(on, u, v), face, 2.f / 255.f) << u << ' ' << v;
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_low_poly_curves_smooth_beside_a_lamp)
    {
        Device& value = shared();

        // A close lamp is the only direct light.
        const GpuSceneVkFixture::Cluster lamp = lampCluster({ 40.f, 20.f, 90.f });
        const Shader::ShaderManager::DefineMap correction{ { "faceNormalCorrection", "1" } };
        const auto render = [&](Scene& scene, FloorFixture& fixture) {
            return renderFloor(value, scene, fixture, {}, 0.f, 1.f, 0.f, 0.f, std::nullopt, &lamp);
        };
        for (const bool mound : { true, false })
        {
            Scene plain(value);
            Scene corrected(value, correction);
            FloorFixture plainSurface = mound ? makeMound(plain) : makeBarrel(plain);
            FloorFixture correctedSurface = mound ? makeMound(corrected) : makeBarrel(corrected);
            const ShadowRender off = render(plain, plainSurface);
            const ShadowRender on = render(corrected, correctedSurface);
            ASSERT_GT(shade(off, 0.6f, 0.4f), 0.3f) << mound;
            // Shared edges stay as smooth as the plain surface.
            EXPECT_LE(largestStep(on), largestStep(off) + 2) << mound;
            EXPECT_LT(meanDistance(on, off), 1.f / 255.f) << mound;
        }

        // A block's flat face still reads as the face.
        Scene flatPlain(value);
        Scene averagedPlain(value);
        Scene averagedCorrected(value, correction);
        FloorFixture flatFloor = makeCornerFloor(flatPlain, false);
        FloorFixture averagedFloor = makeCornerFloor(averagedPlain, true);
        FloorFixture correctedFloor = makeCornerFloor(averagedCorrected, true);
        const ShadowRender flat = render(flatPlain, flatFloor);
        const ShadowRender off = render(averagedPlain, averagedFloor);
        const ShadowRender on = render(averagedCorrected, correctedFloor);
        for (const auto& [u, v] :
            { std::pair(0.12f, 0.19f), std::pair(0.19f, 0.12f), std::pair(0.81f, 0.88f), std::pair(0.88f, 0.81f) })
        {
            EXPECT_GT(std::abs(shade(off, u, v) - shade(flat, u, v)), 0.03f) << u << ' ' << v;
            EXPECT_NEAR(shade(on, u, v), shade(flat, u, v), 2.f / 255.f) << u << ' ' << v;
        }
    }

    TEST_F(MWRenderGpuSceneVk, widens_the_highlight_where_normals_swing)
    {
        Device& value = shared();

        for (const float lean : { 0.f, 1.f })
        {
            Scene plain(value);
            Scene filtered(value, { { "specularAntialiasing", "1" } });
            FloorFixture plainFloor = makeRippledFloor(plain, lean);
            FloorFixture filteredFloor = makeRippledFloor(filtered, lean);
            const ShadowRender off = renderFloor(value, plain, plainFloor, {}, 0.f, 1.f, 0.5f);
            const ShadowRender on = renderFloor(value, filtered, filteredFloor, {}, 0.f, 1.f, 0.5f);
            if (lean == 0.f)
            {
                // A flat floor keeps its highlight.
                ASSERT_GT(shade(off, 0.5f, 0.5f), 0.5f);
                for (std::size_t index = 0; index < off.mPixels.size(); ++index)
                    EXPECT_NEAR(std::to_integer<int>(on.mPixels[index]), std::to_integer<int>(off.mPixels[index]), 1)
                        << index;
                continue;
            }
            // Pixels lean 26.6 degrees; neighbours differ by 0.894 in x.
            const float variance = 0.31830989f * 0.8f;
            const float roughness2 = 2.f / 66.f;
            const float widened = roughness2 + std::min(variance, 0.18f);
            const float cosine = 1.f / std::sqrt(1.25f);
            const float expected
                = 0.5f * (roughness2 / widened * std::pow(cosine, 2.f / widened - 2.f) - std::pow(cosine, 64.f));
            for (const float x : { 0.4f, 0.45f, 0.5f, 0.55f, 0.6f })
                EXPECT_NEAR(shade(on, x, 0.5f) - shade(off, x, 0.5f), expected, 3.f / 255.f) << x;
        }
    }

    TEST_F(MWRenderGpuSceneVk, shades_the_land_under_the_drifting_cloud_cover)
    {
        Device& value = shared();

        const osg::ref_ptr<osg::Image> image = halfCover();
        Scene plain(value);
        FloorFixture plainFloor = makeFloor(plain);
        const ShadowRender reference = renderFloor(value, plain, plainFloor, {}, 0.6f);
        const ShadowRender ambient = renderFloor(value, plain, plainFloor, {}, 0.f);

        Scene clouds(value, { { "cloudShadows", "1" } });
        FloorFixture floor = makeFloor(clouds);
        // No shade compiles to the plain frame.
        EXPECT_EQ(renderFloor(value, clouds, floor, lightState({ 0.f }, coveredSky(image.get(), 0.f)), 0.6f).mPixels,
            reference.mPixels);

        // At 2 half cover takes 40 percent of the sun.
        for (const float scroll : { 0.f, 0.5f })
        {
            const ShadowRender shaded
                = renderFloor(value, clouds, floor, lightState({ 2.f }, coveredSky(image.get(), scroll)), 0.6f);
            // Half a tile's scroll moves cover 8,192 units north.
            const float covered = scroll == 0.f ? 0.75f : 0.25f;
            const float clear = 1.f - covered;
            for (const float x : { 0.2f, 0.5f, 0.8f })
            {
                const float sun = shade(reference, x, covered) - shade(ambient, x, covered);
                ASSERT_GT(sun, 0.1f);
                EXPECT_NEAR(shade(shaded, x, covered), shade(ambient, x, covered) + 0.6f * sun, 2.f / 255.f)
                    << scroll << ' ' << x;
                EXPECT_NEAR(shade(shaded, x, clear), shade(reference, x, clear), 1.f / 255.f) << scroll << ' ' << x;
            }
        }
    }

    Clockwork::WeatherLightState sunlitWater(float caustics, float glare = 1.f, float day = 1.f)
    {
        Clockwork::WeatherSky sky;
        sky.mExterior = true;
        sky.mGlare = glare;
        sky.mDay = day;
        Clockwork::WeatherAmounts amounts;
        amounts.mCaustics = caustics;
        return lightState(amounts, sky);
    }

    TEST(MWRenderWeatherLight, casts_caustics_only_in_sunlit_daylight)
    {
        EXPECT_FLOAT_EQ(sunlitWater(1.5f).mWater.x(), 1.5f);
        EXPECT_FLOAT_EQ(sunlitWater(1.f, 0.5f).mWater.x(), 0.5f);
        // Night, overcast and zero cast none.
        EXPECT_FLOAT_EQ(sunlitWater(1.f, 1.f, 0.f).mWater.x(), 0.f);
        EXPECT_FLOAT_EQ(sunlitWater(1.f, 0.f).mWater.x(), 0.f);
        EXPECT_FLOAT_EQ(sunlitWater(0.f).mWater.x(), 0.f);
        Clockwork::WeatherSky inside;
        inside.mGlare = 1.f;
        inside.mDay = 1.f;
        Clockwork::WeatherAmounts amounts;
        amounts.mCaustics = 1.f;
        EXPECT_FLOAT_EQ(lightState(amounts, inside).mWater.x(), 0.f);
    }

    TEST_F(MWRenderGpuSceneVk, draws_caustics_only_under_sunlit_water)
    {
        Device& value = shared();

        // Sixteen units a pixel: about nine pixels a cell.
        constexpr double half = 512.;
        Scene plain(value);
        FloorFixture plainFloor = makeFloor(plain);
        plainFloor.mView->setProjectionMatrixAsOrtho(-half, half, -half, half, 1., 4000.);
        const auto plainAt = [&](std::optional<float> water) {
            return renderFloor(value, plain, plainFloor, {}, 0.4f, 1.f, 0.f, 0.f, water).mPixels;
        };
        const ShadowRender reference = renderFloor(value, plain, plainFloor, {}, 0.4f, 1.f, 0.f, 0.f, 100.f);

        Scene caustics(value, { { "waterCaustics", "1" } });
        FloorFixture floor = makeFloor(caustics);
        floor.mView->setProjectionMatrixAsOrtho(-half, half, -half, half, 1., 4000.);
        const auto render = [&](const Clockwork::WeatherLightState& weather, std::optional<float> water) {
            return renderFloor(value, caustics, floor, weather, 0.4f, 1.f, 0.f, 0.f, water);
        };
        // Above water, at night and at zero: the plain floor.
        EXPECT_EQ(render(sunlitWater(1.f), -10.f).mPixels, plainAt(-10.f));
        EXPECT_EQ(render(sunlitWater(1.f), std::nullopt).mPixels, plainAt(std::nullopt));
        EXPECT_EQ(render(sunlitWater(1.f, 1.f, 0.f), 100.f).mPixels, reference.mPixels);
        EXPECT_EQ(render(sunlitWater(0.f), 100.f).mPixels, reference.mPixels);

        // A hundred units down: lines and darker cells.
        const ShadowRender lit = render(sunlitWater(1.f), 100.f);
        int brighter = 0;
        int darker = 0;
        float sum = 0.f;
        float plainSum = 0.f;
        for (std::size_t index = 0; index < lit.mPixels.size(); index += 4)
        {
            const int now = std::to_integer<int>(lit.mPixels[index]);
            const int was = std::to_integer<int>(reference.mPixels[index]);
            brighter += now > was + 8 ? 1 : 0;
            darker += now < was - 2 ? 1 : 0;
            sum += static_cast<float>(now);
            plainSum += static_cast<float>(was);
        }
        const int pixels = static_cast<int>(lit.mPixels.size() / 4);
        EXPECT_GT(brighter, pixels / 20);
        EXPECT_GT(darker, pixels / 2);
        // The lines keep the sunlight's mean.
        EXPECT_NEAR(sum / plainSum, 1.f, 0.05f);
    }

    /// Game hours in one minute.

    constexpr double sMinute = 1.0 / 60.0;

    Clockwork::Precipitation rainOf(float intensity)
    {
        Clockwork::Precipitation result;
        result.mRain = intensity;
        return result;
    }

    TEST(MWRenderSurfaceWeather, wets_the_ground_in_rain_and_dries_after)
    {
        Clockwork::SurfaceWeather storm;
        storm.advance(rainOf(0.f), true, 100.0, 120.f);
        EXPECT_FLOAT_EQ(storm.cover().mWet, 0.f);
        // A thunderstorm soaks within a quarter hour.
        storm.advance(rainOf(1.f), true, 100.0 + 5.0 * sMinute, 120.f);
        EXPECT_NEAR(storm.cover().mWet, 1.f - std::exp(-1.f), 1e-4f);
        storm.advance(rainOf(1.f), true, 100.0 + 20.0 * sMinute, 120.f);
        EXPECT_GT(storm.cover().mWet, 0.95f);
        // Half the drops wet at half the rate.
        Clockwork::SurfaceWeather rain;
        rain.advance(rainOf(0.f), true, 100.0, 120.f);
        rain.advance(rainOf(0.5f), true, 100.0 + 5.0 * sMinute, 120.f);
        EXPECT_NEAR(rain.cover().mWet, 1.f - std::exp(-0.5f), 1e-4f);

        // Soaked ground dries evenly over the drying time.
        storm.advance(rainOf(1.f), true, 102.0, 120.f);
        const float soaked = storm.cover().mWet;
        EXPECT_GT(soaked, 0.999f);
        storm.advance(rainOf(0.f), true, 103.0, 120.f);
        EXPECT_NEAR(storm.cover().mWet, soaked - 0.5f, 1e-4f);
        // A paused or rewound clock keeps it.
        storm.advance(rainOf(0.f), true, 103.0, 120.f);
        storm.advance(rainOf(0.f), true, 102.5, 120.f);
        EXPECT_NEAR(storm.cover().mWet, soaked - 0.5f, 1e-4f);
        // A shorter drying time dries the rest sooner.
        storm.advance(rainOf(0.f), true, 102.5 + 15.0 * sMinute, 60.f);
        EXPECT_NEAR(storm.cover().mWet, soaked - 0.75f, 1e-4f);
        storm.advance(rainOf(0.f), true, 110.0, 60.f);
        EXPECT_FLOAT_EQ(storm.cover().mWet, 0.f);
    }

    Clockwork::Precipitation stormOf(float ash, float blight, float wind)
    {
        Clockwork::Precipitation result;
        result.mAsh = ash;
        result.mBlight = blight;
        result.mWind = wind;
        return result;
    }

    TEST(MWRenderSurfaceWeather, gathers_storm_dust_and_washes_it_off)
    {
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance(rainOf(0.f), true, 10.0, 120.f);
        // Half an hour of ash storm, thinned by its wind.
        surfaces.advance(stormOf(1.f, 0.f, 0.8f), true, 10.5, 120.f);
        const double thin = (1.0 + 3.0 * 0.8) / (4.0 * 120.0);
        // It eases toward where settling and thinning balance.
        const double balance = 0.1 / (0.1 + thin);
        EXPECT_NEAR(surfaces.cover().mAsh, balance * (1.0 - std::exp(-(0.1 + thin) * 30.0)), 1e-4);
        EXPECT_FLOAT_EQ(surfaces.cover().mBlight, 0.f);
        // Blight settles over the ash share by share.
        surfaces.advance(stormOf(0.f, 1.f, 0.f), true, 10.5 + 10.0 * sMinute, 120.f);
        EXPECT_GT(surfaces.cover().mBlight, 0.6f);
        EXPECT_LT(surfaces.cover().mAsh, 0.35f);
        const float dust = surfaces.cover().mAsh + surfaces.cover().mBlight;
        // Clear weather thins it over hours; wind faster.
        Clockwork::SurfaceWeather windy = surfaces;
        surfaces.advance(stormOf(0.f, 0.f, 0.1f), true, 11.5, 120.f);
        windy.advance(stormOf(0.f, 0.f, 0.9f), true, 11.5, 120.f);
        EXPECT_NEAR(
            surfaces.cover().mAsh + surfaces.cover().mBlight, dust * std::exp(-(1.0 + 0.3) / 480.0 * 50.0), 1e-4);
        EXPECT_LT(windy.cover().mAsh + windy.cover().mBlight, surfaces.cover().mAsh + surfaces.cover().mBlight);
        // Rain washes it off in minutes and wets instead.
        surfaces.advance(rainOf(1.f), true, 11.5 + 15.0 * sMinute, 120.f);
        EXPECT_LT(surfaces.cover().mAsh + surfaces.cover().mBlight, 0.05f);
        EXPECT_GT(surfaces.cover().mWet, 0.9f);
        EXPECT_FALSE(Clockwork::SurfaceCover{}.any());
        // A load inside a storm starts dusty.
        surfaces.reset();
        surfaces.advance(stormOf(0.f, 1.f, 0.9f), true, 30.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mBlight, 1.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mAsh, 0.f);
    }

    TEST(MWRenderSurfaceWeather, settles_dust_alike_in_any_step)
    {
        // Two storm hours in one step, or minute by minute.
        Clockwork::SurfaceWeather jumped;
        Clockwork::SurfaceWeather played;
        jumped.advance(rainOf(0.f), true, 10.0, 120.f);
        played.advance(rainOf(0.f), true, 10.0, 120.f);
        jumped.advance(stormOf(0.7f, 0.3f, 0.8f), true, 12.0, 120.f);
        for (int minute = 1; minute <= 120; ++minute)
            played.advance(stormOf(0.7f, 0.3f, 0.8f), true, 10.0 + minute * sMinute, 120.f);
        EXPECT_NEAR(jumped.cover().mAsh, played.cover().mAsh, 1e-4);
        EXPECT_NEAR(jumped.cover().mBlight, played.cover().mBlight, 1e-4);
        // A long storm leaves dust deep enough to close.
        EXPECT_GT(jumped.cover().mAsh + jumped.cover().mBlight, 0.9f);
    }

    Clockwork::Precipitation snowOf(float snow)
    {
        Clockwork::Precipitation result;
        result.mSnow = snow;
        return result;
    }

    TEST(MWRenderSurfaceWeather, settles_snow_and_melts_it_after)
    {
        Clockwork::SurfaceWeather blizzard;
        blizzard.advance(snowOf(0.f), true, 40.0, 120.f);
        blizzard.advance(snowOf(1.f), true, 41.0, 120.f);
        EXPECT_NEAR(blizzard.cover().mSnow, 1.0 - std::exp(-0.05 * 60.0), 1e-4);
        // Snow settles half as fast.
        Clockwork::SurfaceWeather snow;
        snow.advance(snowOf(0.f), true, 40.0, 120.f);
        snow.advance(snowOf(0.5f), true, 41.0, 120.f);
        EXPECT_NEAR(snow.cover().mSnow, 1.0 - std::exp(-0.025 * 60.0), 1e-4);
        // It melts over three drying times, leaving the ground wet.
        blizzard.advance(snowOf(1.f), true, 45.0, 120.f);
        const float deep = blizzard.cover().mSnow;
        blizzard.advance(snowOf(0.f), true, 47.0, 120.f);
        EXPECT_NEAR(blizzard.cover().mSnow, deep - 120.0 / 360.0, 1e-4);
        EXPECT_NEAR(blizzard.cover().mWet, blizzard.cover().mSnow, 1e-6);
        // Rain melts it four times faster.
        Clockwork::SurfaceWeather rained = blizzard;
        rained.advance(rainOf(1.f), true, 48.0, 120.f);
        blizzard.advance(snowOf(0.f), true, 48.0, 120.f);
        EXPECT_NEAR(rained.cover().mSnow, std::max(deep - 120.0 / 360.0 - 240.0 / 360.0, 0.0), 1e-4);
        EXPECT_NEAR(blizzard.cover().mSnow, deep - 180.0 / 360.0, 1e-4);
        // A load in a snowfall starts white.
        snow.reset();
        snow.advance(snowOf(0.5f), true, 60.0, 120.f);
        EXPECT_FLOAT_EQ(snow.cover().mSnow, 1.f);
    }

    TEST(MWRenderSurfaceWeather, keeps_the_last_outdoor_weather_indoors)
    {
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance(rainOf(0.f), true, 10.0, 120.f);
        surfaces.advance(rainOf(1.f), true, 10.0 + 5.0 * sMinute, 120.f);
        const float outside = surfaces.cover().mWet;
        // Indoors the sky reports nothing; the rain goes on.
        surfaces.advance(rainOf(0.f), false, 10.0 + 10.0 * sMinute, 120.f);
        EXPECT_NEAR(surfaces.cover().mWet, 1.f - (1.f - outside) * std::exp(-1.f), 1e-4f);
    }

    TEST(MWRenderSurfaceWeather, rebuilds_from_the_weather_after_a_load)
    {
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance(rainOf(1.f), true, 50.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mWet, 1.f);
        surfaces.advance(rainOf(0.f), true, 50.5, 120.f);
        EXPECT_NEAR(surfaces.cover().mWet, 0.75f, 1e-4f);
        // A load mid-drying starts from the clear weather: dry.
        surfaces.reset();
        EXPECT_FLOAT_EQ(surfaces.cover().mWet, 0.f);
        surfaces.advance(rainOf(0.f), true, 20.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mWet, 0.f);
        // A load in rain starts soaked, once outdoors.
        surfaces.reset();
        surfaces.advance(rainOf(0.f), false, 30.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mWet, 0.f);
        surfaces.advance(rainOf(0.5f), true, 31.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mWet, 1.f);
    }

    TEST(MWRenderSurfaceWeather, resettles_cover_after_a_teleport)
    {
        // Two hours of blizzard, then an ash storm at once.
        Clockwork::SurfaceWeather moved;
        moved.advance(snowOf(0.f), true, 70.0, 120.f);
        moved.advance(snowOf(1.f), true, 72.0, 120.f);
        const float deep = moved.cover().mSnow;
        EXPECT_GT(deep, 0.99f);
        Clockwork::SurfaceWeather stayed = moved;
        // A teleport into another region resettles like a load.
        moved.reset();
        const Clockwork::Precipitation storm = stormOf(1.f, 0.f, 0.8f);
        for (Clockwork::SurfaceWeather* surfaces : { &moved, &stayed })
        {
            surfaces->advance(storm, true, 72.0, 120.f);
            surfaces->advance(storm, true, 72.0 + 10.0 * sMinute, 120.f);
        }
        const double thin = (1.0 + 3.0 * 0.8) / (4.0 * 120.0);
        const double balance = 0.1 / (0.1 + thin);
        const double left = std::exp(-(0.1 + thin) * 10.0);
        EXPECT_FLOAT_EQ(moved.cover().mSnow, 0.f);
        EXPECT_FLOAT_EQ(moved.cover().mWet, 0.f);
        EXPECT_NEAR(moved.cover().mAsh, balance + (1.0 - balance) * left, 1e-4);
        // Without a teleport the snow melts over hours.
        EXPECT_NEAR(stayed.cover().mSnow, deep - 10.0 / 360.0, 1e-4);
        EXPECT_NEAR(stayed.cover().mAsh, balance * (1.0 - left), 1e-4);
    }

    TEST(MWRenderSurfaceWeather, writes_nothing_indoors_or_at_zero)
    {
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance(rainOf(1.f), true, 1.0, 120.f);
        Clockwork::WeatherLightState state;
        surfaces.write(state, 1.f);
        EXPECT_FLOAT_EQ(state.mSurface.mWet, 1.f);
        EXPECT_FLOAT_EQ(state.mSurfaceStrength, 1.f);
        EXPECT_FLOAT_EQ(state.mRainNow, 1.f);
        Clockwork::WeatherLightState zero;
        surfaces.write(zero, 0.f);
        EXPECT_FLOAT_EQ(zero.mSurface.mWet, 0.f);
        EXPECT_FLOAT_EQ(zero.mSurfaceStrength, 0.f);
        surfaces.advance(rainOf(1.f), false, 1.5, 120.f);
        Clockwork::WeatherLightState inside;
        surfaces.write(inside, 1.f);
        EXPECT_FLOAT_EQ(inside.mSurface.mWet, 0.f);
    }

    TEST(MWRenderSurfaceWeather, preserves_independent_region_histories)
    {
        const ESM::RefId snow = ESM::RefId::stringRefId("snow region");
        const ESM::RefId dry = ESM::RefId::stringRefId("dry region");
        Clockwork::SurfaceWeather surfaces;
        surfaces.select(snow);
        surfaces.advance(snowOf(1.f), true, 10.0, 120.f);
        surfaces.select(dry);
        surfaces.advance({}, true, 10.0, 120.f);
        EXPECT_FLOAT_EQ(surfaces.cover().mSnow, 0.f);
        surfaces.select(snow);
        EXPECT_FLOAT_EQ(surfaces.cover().mSnow, 1.f);
        surfaces.advance({}, true, 11.0, 120.f);
        const float remaining = surfaces.cover().mSnow;
        EXPECT_NEAR(remaining, 5.f / 6.f, 1e-5f);
        surfaces.select(dry);
        surfaces.advance(stormOf(1.f, 0.f, 0.f), true, 11.0, 120.f);
        EXPECT_GT(surfaces.cover().mAsh, 0.9f);
        EXPECT_FLOAT_EQ(surfaces.cover().mSnow, 0.f);
        surfaces.select(snow);
        EXPECT_FLOAT_EQ(surfaces.cover().mSnow, remaining);
        EXPECT_FLOAT_EQ(surfaces.cover().mAsh, 0.f);

        auto grid = std::make_shared<Clockwork::SurfaceGrid>();
        grid->mBounds = { -1, -1, 1, 2 };
        grid->mRegions = { snow, dry };
        grid->mCells = { 0, 1 };
        surfaces.setGrid(grid);
        surfaces.refresh();
        EXPECT_FLOAT_EQ(surfaces.cover({ -1.f, -1.f, 0.f }).mSnow, remaining);
        EXPECT_FLOAT_EQ(surfaces.cover({ -1.f, 0.f, 0.f }).mSnow, 0.f);
        EXPECT_GT(surfaces.cover({ -1.f, 0.f, 0.f }).mAsh, 0.9f);
        surfaces.reset();
        EXPECT_TRUE(surfaces.regions().empty());
        EXPECT_EQ(surfaces.grid(), nullptr);
    }

    TEST(MWRenderSurfaceWeather, waits_for_the_game_to_roll_a_region)
    {
        const ESM::RefId home = ESM::RefId::stringRefId("home region");
        const ESM::RefId far = ESM::RefId::stringRefId("far region");
        // The far region draws bare until the game rolls it.
        Clockwork::SurfaceWeather unknown;
        unknown.select(home);
        unknown.advance({}, true, 10.0, 120.f);
        unknown.regions()[far].hold();
        Clockwork::SurfaceWeather walked = unknown;
        walked.select(far);
        walked.advance(snowOf(1.f), true, 34.0, 120.f);
        EXPECT_FLOAT_EQ(walked.cover().mSnow, 0.f);
        walked.advance(snowOf(1.f), true, 34.0 + 10.0 * sMinute, 120.f);
        EXPECT_NEAR(walked.cover().mSnow, 1.0 - std::exp(-0.05 * 10.0), 1e-4);
        // A teleport settles it like a load.
        Clockwork::SurfaceWeather jumped = unknown;
        jumped.arrive();
        jumped.select(far);
        jumped.advance(snowOf(1.f), true, 34.0, 120.f);
        EXPECT_FLOAT_EQ(jumped.cover().mSnow, 1.f);

        // Snow left behind, then a day of unknown weather.
        Clockwork::SurfaceWeather left;
        left.select(far);
        left.advance(snowOf(1.f), true, 10.0, 120.f);
        left.select(home);
        left.advance({}, true, 10.0, 120.f);
        left.regions()[far].hold();
        Clockwork::SurfaceWeather returned = left;
        returned.select(far);
        returned.advance({}, true, 34.0, 120.f);
        EXPECT_FLOAT_EQ(returned.cover().mSnow, 1.f);
        // Behind a loading screen the clear day melts it.
        left.arrive();
        left.select(far);
        left.advance({}, true, 34.0, 120.f);
        EXPECT_FLOAT_EQ(left.cover().mSnow, 0.f);
    }

    TEST(MWRenderSurfaceWeather, stores_grounded_cover_imprints)
    {
        const Clockwork::Footprint mark{ { -64.f, 64.f, 0.f, 90.f }, { 0.125f, 0.f, 0.f, 0.0625f } };
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance({}, true, 0.0, 120.f);
        surfaces.imprint(mark);
        const auto populated = [&] {
            return std::count_if(surfaces.footprints().begin(), surfaces.footprints().end(),
                [](const Clockwork::Footprint& value) { return value.mCentre.w() != 0.f; });
        };
        EXPECT_EQ(populated(), 0);
        Clockwork::Precipitation snow;
        snow.mSnow = 1.f;
        surfaces.reset();
        surfaces.advance(snow, true, 0.0, 120.f);
        surfaces.imprint(mark);
        EXPECT_EQ(populated(), 4);
        for (int y : { 0, 1 })
        {
            for (int x : { -2, -1 })
            {
                const auto first = surfaces.footprints().begin()
                    + Clockwork::SurfaceWeather::footprintBucket(x, y) * Clockwork::sFootprintWays;
                EXPECT_EQ(std::count_if(first, first + Clockwork::sFootprintWays,
                              [&](const Clockwork::Footprint& value) { return value.mCentre == mark.mCentre; }),
                    1);
            }
        }
        for (int i = 1; i < 100; ++i)
        {
            Clockwork::Footprint later = mark;
            later.mCentre.w() += i;
            surfaces.imprint(later);
        }
        EXPECT_EQ(populated(), 4 * Clockwork::sFootprintWays);
        const auto first = surfaces.footprints().begin()
            + Clockwork::SurfaceWeather::footprintBucket(-1, 1) * Clockwork::sFootprintWays;
        for (auto it = first; it != first + Clockwork::sFootprintWays; ++it)
            EXPECT_GE(it->mCentre.w(), 186.f);
        surfaces.reset();
        EXPECT_EQ(populated(), 0);
        Clockwork::WeatherLightState state;
        surfaces.write(state, 1.f);
        EXPECT_EQ(state.mFootprintEnd, 0.f);
    }

    TEST(MWRenderSurfaceWeather, maps_the_roof_relative_to_the_eye)
    {
        const osg::Vec3d centre(-22528., -14336., 700.);
        const osg::Matrixd view
            = osg::Matrixd::lookAt(centre + osg::Vec3d(0., 0., 9000.), centre, osg::Vec3d(0., 1., 0.));
        const osg::Matrixd projection
            = SceneUtil::getReversedZProjectionMatrixAsOrtho(-4096., 4096., -4096., 4096., 0., 18000.);
        const osg::Matrixf space(view * projection * osg::Matrixd::scale(1., -1., 1.));
        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        const osg::Vec3d eye(-22000., -14800., 900.);
        const Clockwork::WeatherBlock block = Clockwork::weatherBlock(state, eye, &space);
        EXPECT_FLOAT_EQ(block.mRoofScale[3], 1.f);
        for (const osg::Vec3d& point : { osg::Vec3d(-22500., -14000., 650.), osg::Vec3d(-19000., -17500., 1400.) })
        {
            const osg::Vec3d expected = point * osg::Matrixd(space);
            const osg::Vec3d away = point - eye;
            for (int axis = 0; axis < 3; ++axis)
                EXPECT_NEAR(away[axis] * block.mRoofScale[axis] + block.mRoofOffset[axis], expected[axis], 1e-5)
                    << axis;
        }
        // No map, or no setting, marks nothing.
        EXPECT_FLOAT_EQ(Clockwork::weatherBlock(state, eye).mRoofScale[3], 0.f);
        state.mSurfaceStrength = 0.f;
        EXPECT_FLOAT_EQ(Clockwork::weatherBlock(state, eye, &space).mRoofScale[3], 0.f);
    }

    /// A floor, a roof over half, the map above.
    struct RoofFixture
    {
        FloorFixture mFloor;
        osg::ref_ptr<osg::Camera> mMap;
    };

    /// @param mapTop The map's top; its floor lies 3000 below.
    /// @param emission The floor material's grey emission.
    /// @param leaves The roof carries the flora mark.
    RoofFixture makeRoofFixture(
        Scene& scene, bool perPixel, double mapTop = 2000., float emission = 0.f, bool leaves = false)
    {
        RoofFixture result;
        result.mFloor = makeFloor(scene, perPixel, { 0.f, 0.f, 1.f }, false, emission);
        osg::Group* const shared = scene.mScene->getNode();
        osg::ref_ptr<osg::Program> program = makeReceiverProgram(scene, false, perPixel);
        EXPECT_NE(program, nullptr);
        // Only the precipitation map sees objects here.
        osg::ref_ptr<osg::Group> roof = makeQuadNode(*program, osg::Vec3f(-sFloorExtent, -sFloorExtent, 500.f),
            osg::Vec3f(sFloorExtent, 0.f, 0.f), osg::Vec3f(0.f, 2.f * sFloorExtent, 0.f), nullptr, Mask_Object);
        if (leaves)
            roof->getChild(0)->getOrCreateStateSet()->setUserValue(Misc::OsgUserValues::sFoliage, true);
        scene.mScene->capture(*roof, GpuProducer::Animation, Mask_Object);
        shared->addChild(roof);

        osg::ref_ptr<osg::Texture2D> depth = new osg::Texture2D;
        depth->setTextureSize(256, 256);
        depth->setInternalFormat(GL_DEPTH_COMPONENT24);
        result.mMap = new osg::Camera;
        result.mMap->setUserValue("clockworkPrecipitation", true);
        result.mMap->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        result.mMap->setRenderOrder(osg::Camera::PRE_RENDER);
        result.mMap->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        result.mMap->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        result.mMap->setNodeMask(Mask_RenderToTexture);
        result.mMap->setCullMask(Mask_Scene | Mask_Object | Mask_Static);
        result.mMap->setViewport(0, 0, 256, 256);
        const double extent = sFloorExtent;
        result.mMap->setProjectionMatrix(SceneUtil::AutoDepth::isReversed()
                ? SceneUtil::getReversedZProjectionMatrixAsOrtho(-extent, extent, -extent, extent, 0., 3000.)
                : osg::Matrix::ortho(-extent, extent, -extent, extent, 0., 3000.));
        result.mMap->setViewMatrixAsLookAt(osg::Vec3d(0., 0., mapTop), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.));
        result.mMap->setCullingMode(result.mMap->getCullingMode() & ~osg::CullSettings::SMALL_FEATURE_CULLING);
        result.mMap->attach(osg::Camera::DEPTH_BUFFER, depth);
        result.mMap->addChild(shared);
        result.mFloor.mRoot->addChild(result.mMap);
        result.mFloor.mView->setCullMask(Mask_Scene | Mask_Static | Mask_RenderToTexture);
        return result;
    }

    /// A square of floor from above: centre, half side, pixels.
    struct FloorWindow
    {
        osg::Vec2f mCentre;
        float mHalf = sFloorExtent;
        std::uint32_t mWidth = sFloorWidth;
    };

    /// The floor from above with the roof map bound.
    ShadowRender renderRoofed(Device& value, Scene& scene, RoofFixture& fixture,
        const Clockwork::WeatherLightState& weather, const FloorWindow& window = {}, double time = 0.0,
        std::optional<float> water = std::nullopt, const osg::Vec4f& sun = osg::Vec4f(0.f, 0.f, 1.f, 0.f),
        VkFormat colourFormat = VK_FORMAT_R8G8B8A8_UNORM)
    {
        static unsigned int frames = 1000;
        const unsigned int frame = frames += 2;
        constexpr std::size_t slot = 1;
        const std::uint32_t width = window.mWidth;
        FloorFixture& floor = fixture.mFloor;
        const osg::Vec2f& centre = window.mCentre;
        floor.mView->setViewport(0, 0, width, width);
        floor.mView->setProjectionMatrixAsOrtho(centre.x() - window.mHalf, centre.x() + window.mHalf,
            centre.y() - window.mHalf, centre.y() + window.mHalf, 1.f, 4000.f);
        cullFrame(*floor.mRoot, *floor.mView, frame - 1);
        cullFrame(*floor.mRoot, *floor.mView, frame);
        std::optional<Clockwork::ViewDesc> map;
        for (const auto& [order, stage] : floor.mView->getRenderStage()->getPreRenderList())
            if (stage->getCamera() == fixture.mMap.get())
                map = Clockwork::describeView(*stage, fixture.mMap->getProjectionMatrix(), floor.mView->getCamera());
        EXPECT_TRUE(map.has_value());
        scene.mScene->sealFrame(frame);
        const DepthTargets targets = makeTargets(value, width, width, VK_FORMAT_D32_SFLOAT, colourFormat);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_D32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = 256;
        options.mHeight = 256;
        const Vulkan::ImageHandle ortho = Vulkan::createTarget(*value.mDevice, options, "roof test depth");
        scene.mScene->setPrepassCamera(floor.mView->getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();

        Clockwork::DrawPass depth = makeShadowPass(256, 256);
        depth.mDepthFormat = ortho.mFormat;
        depth.mCamera = fixture.mMap.get();
        depth.mProjectionCorrected = map.has_value() && map->mProjectionCorrected;
        depth.mPrecipitation = true;
        Clockwork::drawDepthPass(value.mDevice->commands(), commands, scene.mScene.get(), ortho, depth, false, 0.f);

        Clockwork::DrawPass main = makeShadowPass(width, width);
        main.mSimulationTime = time;
        main.mScene.mSunPosition = sun;
        main.mScene.mSunDiffuse = { 0.6f, 0.6f, 0.6f, 1.f };
        main.mScene.mFar = 4000.f;
        main.mScene.mFogStart = 1.e6f;
        main.mScene.mFogEnd = 2.e6f;
        main.mScene.mWeather = weather;
        main.mScene.mWaterEnabled = water.has_value();
        main.mScene.mWaterHeight = water.value_or(0.f);
        main.mColourFormat = targets.mColour.mFormat;
        main.mDepthFormat = targets.mDepth.mFormat;
        main.mCamera = floor.mView->getCamera();
        main.mOrthoDepth = ortho.mView;
        main.mOrthoDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (map.has_value())
            main.mDepthSpace = map->mDepthSpace;
        main.mHasDepthSpace = map.has_value();
        VkClearColorValue clear{};
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, { width, width }, clear, main, false, false);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ShadowRender result;
        result.mWidth = width;
        result.mHeight = width;
        const std::size_t next = (slot + 1) % Vulkan::sFramesInFlight;
        const std::uint32_t texelBytes = colourFormat == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        result.mPixels = readLevel(value, next, targets.mColour, 0, width * width * texelBytes);
        dropTargets(value, targets);
        Vulkan::destroyTarget(*value.mDevice, ortho);
        return result;
    }

    Clockwork::WeatherLightState soaked(float strength)
    {
        Clockwork::SurfaceWeather surfaces;
        surfaces.advance(rainOf(1.f), true, 1.0, 120.f);
        Clockwork::WeatherLightState state;
        surfaces.write(state, strength);
        return state;
    }

    TEST_F(MWRenderGpuSceneVk, keepsUndersidesDry)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        const Clockwork::WeatherLightState wet = soaked(1.f);
        for (const bool below : { false, true })
        {
            SCOPED_TRACE(below);
            fixture.mFloor.mView->setViewMatrix(osg::Matrixd::lookAt(
                osg::Vec3d(0., 0., below ? -1000. : 1000.), osg::Vec3d(0., 0., 0.), osg::Vec3d(0., 1., 0.)));
            const osg::Vec4f sun(0.f, 0.f, below ? -1.f : 1.f, 0.f);
            const ShadowRender dry = renderRoofed(value, scene, fixture, {}, {}, 0.0, std::nullopt, sun);
            const ShadowRender covered = renderRoofed(value, scene, fixture, wet, {}, 0.0, std::nullopt, sun);
            EXPECT_GT(shade(dry, 0.9f, 0.5f), 0.1f);
            if (below)
            {
                EXPECT_EQ(covered.mPixels, dry.mPixels);
            }
            else
            {
                EXPECT_LT(shade(covered, 0.9f, 0.5f), 0.8f * shade(dry, 0.9f, 0.5f));
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_wet_puddle_marks)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        for (const bool wet : { false, true, false })
        {
            SCOPED_TRACE(wet);
            const ShadowRender rendered = renderRoofed(value, scene, fixture, soaked(wet ? 3.f : 0.f), {}, 0.0,
                std::nullopt, { 0.f, 0.f, 1.f, 0.f }, VK_FORMAT_R16G16B16A16_SFLOAT);
            unsigned int marked = 0;
            for (std::size_t row = 8; row < 56; ++row)
                for (std::size_t column = 8; column < 56; ++column)
                {
                    std::uint16_t bits;
                    std::memcpy(
                        &bits, rendered.mPixels.data() + ((row * rendered.mWidth + column) * 4 + 3) * 2, sizeof(bits));
                    const float alpha = halfToFloat(bits);
                    EXPECT_GE(alpha, 1.f);
                    EXPECT_LE(alpha, 3.f);
                    marked += alpha > 2.f;
                }
            if (wet)
            {
                EXPECT_GT(marked, 0u);
            }
            else
            {
                EXPECT_EQ(marked, 0u);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_the_ground_under_a_roof_dry)
    {
        Device& value = shared();

        for (const bool perPixel : { false, true })
        {
            Scene plain(value);
            RoofFixture plainFixture = makeRoofFixture(plain, perPixel);
            const ShadowRender reference = renderRoofed(value, plain, plainFixture, soaked(1.f));
            Scene wet(value, { { "surfaceWeather", "1" } });
            RoofFixture wetFixture = makeRoofFixture(wet, perPixel);
            // Zero strength, or dry ground, leaves the frame unchanged.
            EXPECT_EQ(renderRoofed(value, wet, wetFixture, soaked(0.f)).mPixels, reference.mPixels) << perPixel;
            EXPECT_EQ(renderRoofed(value, wet, wetFixture, {}).mPixels, reference.mPixels) << perPixel;

            const ShadowRender rained = renderRoofed(value, wet, wetFixture, soaked(1.f));
            for (const float y : { 0.2f, 0.5f, 0.8f })
            {
                // The west half lies under the roof.
                for (const float x : { 0.1f, 0.3f })
                    EXPECT_EQ(shade(rained, x, y), shade(reference, x, y)) << perPixel << ' ' << x << ' ' << y;
                // Open ground darkens; puddles more.
                for (const float x : { 0.7f, 0.9f })
                {
                    const float ratio = shade(rained, x, y) / shade(reference, x, y);
                    EXPECT_GT(ratio, 0.4f) << perPixel << ' ' << x << ' ' << y;
                    EXPECT_LT(ratio, 0.7f) << perPixel << ' ' << x << ' ' << y;
                }
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, shelters_partly_under_leaves)
    {
        Device& value = shared();

        for (const bool perPixel : { false, true })
        {
            Scene plain(value);
            RoofFixture plainFixture = makeRoofFixture(plain, perPixel, 2000., 0.f, true);
            const ShadowRender reference = renderRoofed(value, plain, plainFixture, soaked(1.f));
            Scene wet(value, { { "surfaceWeather", "1" } });
            RoofFixture wetFixture = makeRoofFixture(wet, perPixel, 2000., 0.f, true);
            const ShadowRender rained = renderRoofed(value, wet, wetFixture, soaked(1.f));
            for (const float y : { 0.2f, 0.5f, 0.8f })
            {
                const float open = shade(rained, 0.9f, y) / shade(reference, 0.9f, y);
                // Rain drips through leaves: darker than dry, lighter than open.
                for (const float x : { 0.1f, 0.3f })
                {
                    const float ratio = shade(rained, x, y) / shade(reference, x, y);
                    EXPECT_LT(ratio, 0.95f) << perPixel << ' ' << x << ' ' << y;
                    EXPECT_GT(ratio, open + 0.05f) << perPixel << ' ' << x << ' ' << y;
                }
            }
        }
    }

    Clockwork::WeatherLightState raining(float rain, float wet = 0.f)
    {
        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        state.mRainNow = rain;
        state.mSurface.mWet = wet;
        return state;
    }

    std::size_t countChanged(const ShadowRender& frame, const ShadowRender& reference)
    {
        std::size_t result = 0;
        for (std::size_t index = 0; index < frame.mPixels.size(); index += 4)
            result += frame.mPixels[index] != reference.mPixels[index] ? 1 : 0;
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, regional_surface_cover)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        FloorWindow window;
        window.mCentre = { 512.f, 0.f };
        window.mHalf = 256.f;
        window.mWidth = 128;
        Clockwork::WeatherLightState local;
        local.mSurfaceStrength = 1.f;
        local.mSurface.mSnow = 1.f;
        auto grid = std::make_shared<Clockwork::SurfaceGrid>();
        grid->mBounds = { -1, -1, 2, 2 };
        grid->mCells = { 0, 0, 1, 1 };
        const std::vector<Clockwork::SurfaceCover> covers{ {}, { 0.f, 0.f, 0.f, 1.f } };
        local.mSurfaceGrid = grid;
        local.mSurfaceCovers = &covers;
        const ShadowRender regional = renderRoofed(value, scene, fixture, local, window);
        local.mSurface.mSnow = 0.f;
        EXPECT_EQ(renderRoofed(value, scene, fixture, local, window).mPixels, regional.mPixels);
        const ShadowRender underwater = renderRoofed(value, scene, fixture, local, window, 0.0, 100.f);
        local.mSurfaceGrid.reset();
        EXPECT_EQ(underwater.mPixels, renderRoofed(value, scene, fixture, local, window, 0.0, 100.f).mPixels);
        local.mSurfaceGrid = grid;
        window.mCentre.x() = -512.f;
        const ShadowRender sheltered = renderRoofed(value, scene, fixture, local, window);
        local.mSurfaceGrid.reset();
        EXPECT_EQ(sheltered.mPixels, renderRoofed(value, scene, fixture, local, window).mPixels);
    }

    TEST_F(MWRenderGpuSceneVk, blendsRegionalCover)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        FloorWindow window;
        window.mCentre = { 1024.f, 0.f };
        window.mHalf = 1024.f;
        window.mWidth = 256;
        Clockwork::WeatherLightState local;
        local.mSurfaceStrength = 1.f;
        const ShadowRender dry = renderRoofed(value, scene, fixture, local, window);
        for (const bool snow : { false, true })
        {
            SCOPED_TRACE(snow);
            local.mSurfaceGrid.reset();
            local.mSurface = { snow ? 0.f : 1.f, 0.f, 0.f, snow ? 1.f : 0.f };
            const Clockwork::SurfaceCover full = local.mSurface;
            const ShadowRender covered = renderRoofed(value, scene, fixture, local, window);
            local.mSurface.mWet *= 0.5f;
            local.mSurface.mSnow *= 0.5f;
            const ShadowRender half = renderRoofed(value, scene, fixture, local, window);
            auto grid = std::make_shared<Clockwork::SurfaceGrid>();
            grid->mBounds = { -1, -1, 2, 2 };
            grid->mCells = { 0, 0, 1, 1 };
            std::vector<Clockwork::SurfaceCover> covers{ {}, full };
            local.mSurfaceGrid = grid;
            local.mSurfaceCovers = &covers;
            const ShadowRender regional = renderRoofed(value, scene, fixture, local, window);
            for (const float x : { 0.2f, 0.5f, 0.8f })
            {
                EXPECT_EQ(shade(regional, x, 0.1f), shade(covered, x, 0.1f));
                EXPECT_EQ(shade(regional, x, 0.9f), shade(dry, x, 0.9f));
                for (const float y : { 0.499f, 0.501f })
                {
                    EXPECT_NEAR(shade(regional, x, y), shade(half, x, y), 0.04f);
                    EXPECT_GT(std::abs(shade(covered, x, y) - shade(dry, x, y)), 0.1f);
                }
            }
            covers = { local.mSurface, local.mSurface };
            EXPECT_EQ(renderRoofed(value, scene, fixture, local, window).mPixels, half.mPixels);
            covers = { {}, full };
            auto paged = std::make_shared<Clockwork::SurfaceGrid>();
            paged->mBounds = { -2, -2, 4, 4 };
            paged->mCells = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1 };
            local.mSurfaceGrid = paged;
            EXPECT_EQ(renderRoofed(value, scene, fixture, local, window).mPixels, regional.mPixels);
            auto edge = std::make_shared<Clockwork::SurfaceGrid>();
            edge->mBounds = { 0, -1, 1, 2 };
            edge->mCells = { 0, 1 };
            local.mSurfaceGrid = edge;
            EXPECT_EQ(renderRoofed(value, scene, fixture, local, window).mPixels, regional.mPixels);
            auto outside = std::make_shared<Clockwork::SurfaceGrid>(*grid);
            outside->mBounds = { 1, 1, 2, 2 };
            local.mSurfaceGrid = outside;
            EXPECT_EQ(renderRoofed(value, scene, fixture, local, window).mPixels, dry.mPixels);
            FloorWindow corner;
            corner.mCentre = { 8.f, 8.f };
            corner.mHalf = 8.f;
            corner.mWidth = 32;
            local.mSurfaceGrid.reset();
            local.mSurface.mWet *= 0.5f;
            local.mSurface.mSnow *= 0.5f;
            const ShadowRender quarter = renderRoofed(value, scene, fixture, local, corner);
            for (const auto& cells :
                { std::vector<std::uint32_t>{ 0, 1, 0, 0 }, std::vector<std::uint32_t>{ 0, 0, 1, 0 } })
            {
                auto crossed = std::make_shared<Clockwork::SurfaceGrid>(*grid);
                crossed->mCells = cells;
                local.mSurfaceGrid = crossed;
                const ShadowRender blended = renderRoofed(value, scene, fixture, local, corner);
                for (const float x : { 0.2f, 0.5f, 0.8f })
                    EXPECT_NEAR(shade(blended, x, 0.5f), shade(quarter, x, 0.5f), 0.04f);
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, imprints_all_deposited_covers)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        FloorWindow window;
        window.mCentre = { 512.f, 128.f };
        window.mHalf = 64.f;
        window.mWidth = 256;
        const Clockwork::Footprint mark{ { 512.f, 128.f, 0.f, 90.f }, { 1.f / 7.f, 0.f, 0.f, 1.f / 15.f } };
        for (int material = 0; material < 3; ++material)
        {
            Clockwork::SurfaceWeather surfaces;
            Clockwork::Precipitation falling;
            falling.mSnow = material == 0 ? 1.f : 0.f;
            falling.mAsh = material == 1 ? 1.f : 0.f;
            falling.mBlight = material == 2 ? 1.f : 0.f;
            surfaces.advance(falling, true, 0.0, 120.f);
            Clockwork::WeatherLightState clean;
            surfaces.write(clean, 1.f);
            const ShadowRender reference = renderRoofed(value, scene, fixture, clean, window);
            surfaces.imprint(mark);
            Clockwork::WeatherLightState tracked;
            surfaces.write(tracked, 1.f);
            const ShadowRender changed = renderRoofed(value, scene, fixture, tracked, window);
            EXPECT_GT(countChanged(changed, reference), 400) << material;
            EXPECT_GT(shade(changed, 0.5f, 0.5f), shade(reference, 0.5f, 0.5f)) << material;
            EXPECT_EQ(shade(changed, 0.25f, 0.5f), shade(reference, 0.25f, 0.5f)) << material;
            EXPECT_EQ(shade(changed, 0.5f, 0.25f), shade(reference, 0.5f, 0.25f)) << material;
            EXPECT_EQ(renderRoofed(value, scene, fixture, tracked, window, 90.0).mPixels, reference.mPixels);
            Clockwork::WeatherLightState airborne = tracked;
            Clockwork::Footprints raised = *tracked.mFootprints;
            for (auto& print : raised)
                print.mCentre.z() += 50.f;
            airborne.mFootprints = &raised;
            EXPECT_EQ(renderRoofed(value, scene, fixture, airborne, window).mPixels, reference.mPixels);
            tracked.mSurface = {};
            clean.mSurface = {};
            EXPECT_EQ(renderRoofed(value, scene, fixture, tracked, window).mPixels,
                renderRoofed(value, scene, fixture, clean, window).mPixels);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_overlapping_imprints_whole)
    {
        Device& value = shared();
        Scene scene(value, { { "surfaceWeather", "1" } });
        RoofFixture fixture = makeRoofFixture(scene, true);
        FloorWindow window;
        window.mCentre = { 544.f, 128.f };
        window.mHalf = 96.f;
        window.mWidth = 256;
        Clockwork::Precipitation snow;
        snow.mSnow = 1.f;
        Clockwork::SurfaceWeather crowded;
        Clockwork::SurfaceWeather surviving;
        crowded.advance(snow, true, 0.0, 120.f);
        surviving.advance(snow, true, 0.0, 120.f);
        Clockwork::Footprint mark{ { 512.f, 128.f, 0.f, 90.f }, { 1.f / 15.f, 0.f, 0.f, 1.f / 7.f } };
        crowded.imprint(mark);
        for (int i = 0; i < 4; ++i)
        {
            mark.mCentre.x() = 526.f + 16.f * i;
            mark.mCentre.w() = 91.f + i;
            crowded.imprint(mark);
            surviving.imprint(mark);
        }
        Clockwork::WeatherLightState actual;
        Clockwork::WeatherLightState expected;
        crowded.write(actual, 1.f);
        surviving.write(expected, 1.f);
        const ShadowRender older = renderRoofed(value, scene, fixture, actual, window);
        const ShadowRender whole = renderRoofed(value, scene, fixture, expected, window);
        EXPECT_EQ(older.mPixels, whole.mPixels);
        expected.mFootprintEnd = 0.f;
        const ShadowRender untouched = renderRoofed(value, scene, fixture, expected, window);
        EXPECT_GT(countChanged(whole, untouched), 1000);
        for (int i = 0; i < 4; ++i)
        {
            const float x = 0.5f + (526.f + 16.f * i - window.mCentre.x()) / (2.f * window.mHalf);
            EXPECT_GT(shade(whole, x, 0.5f), shade(untouched, x, 0.5f));
        }
    }

    TEST_F(MWRenderGpuSceneVk, dusts_open_ground_after_a_storm)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene dusty(value, { { "surfaceWeather", "1" } });
        RoofFixture dustyFixture = makeRoofFixture(dusty, true);
        const ShadowRender reference = renderRoofed(value, plain, plainFixture, {});
        std::array<float, 2> ratio{};
        for (const bool blight : { false, true })
        {
            Clockwork::WeatherLightState state;
            state.mSurfaceStrength = 1.f;
            (blight ? state.mSurface.mBlight : state.mSurface.mAsh) = 1.f;
            const ShadowRender dust = renderRoofed(value, dusty, dustyFixture, state);
            const auto channel = [&](const ShadowRender& frame, float x, float y, std::size_t index) {
                const std::size_t column = static_cast<std::size_t>(x * frame.mWidth);
                const std::size_t row = static_cast<std::size_t>(y * frame.mHeight);
                return std::to_integer<int>(frame.mPixels[(row * frame.mWidth + column) * 4 + index]);
            };
            // Roofed ground stays clean.
            for (const float y : { 0.2f, 0.5f, 0.8f })
                EXPECT_EQ(channel(dust, 0.2f, y, 0), channel(reference, 0.2f, y, 0)) << blight;
            // Open ground darkens under its patches, red against blue.
            std::array<int, 2> darkening{};
            for (int row = 1; row < 20; ++row)
                for (int column = 12; column < 20; ++column)
                    for (const std::size_t index : { std::size_t{ 0 }, std::size_t{ 2 } })
                        darkening[index / 2] += channel(reference, column / 20.f, row / 20.f, index)
                            - channel(dust, column / 20.f, row / 20.f, index);
            EXPECT_GT(darkening[1], 19 * 8 * 10) << blight;
            ratio[blight ? 1 : 0] = static_cast<float>(darkening[0]) / static_cast<float>(darkening[1]);
        }
        // Red against blue loss: ash grey, blight ruddy.
        EXPECT_NEAR(ratio[0], (1.f - 0.214f) / (1.f - 0.185f), 0.01f);
        EXPECT_NEAR(ratio[1], (1.f - 0.279f) / (1.f - 0.158f), 0.01f);
    }

    FloorFixture makeSnowFloor(Scene& scene, bool terrain, bool perPixel, bool tinted)
    {
        TestingOpenMW::ShaderTemplate object = TestingOpenMW::shaderTemplates().front();
        object.mDefines["alphaToCoverage"] = "0";
        object.mDefines["diffuseMap"] = "1";
        object.mDefines["blendMap"] = "0";
        object.mDefines["exponentialFog"] = "0";
        object.mDefines["radialFog"] = "0";
        object.mDefines["skyBlending"] = "0";
        object.mDefines["useTreeAnim"] = "0";
        object.mDefines["forcePPL"] = perPixel ? "1" : "0";
        const auto capability = Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial;
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram(terrain ? "terrain" : "objects", object.mDefines, nullptr, {}, capability);
        EXPECT_NE(program, nullptr);
        const auto texture = makeTexture(makePixels(1, 1, GL_RGBA, { 192, 192, 192, 255 }));
        osg::ref_ptr<osg::Group> floor = makeShadowQuad(*program, 0.f, 64.f, texture, Mask_Static);
        osg::Geometry& geometry = *floor->getChild(0)->asGeometry();
        osg::ref_ptr<osg::Vec4Array> colours = new osg::Vec4Array(4);
        std::fill(colours->begin(), colours->end(), osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        if (tinted)
        {
            (*colours)[0] = { 0.f, 0.f, 0.f, 1.f };
            (*colours)[1] = { 0.1f, 0.2f, 0.4f, 1.f };
            (*colours)[2] = { 0.5f, 0.1f, 0.2f, 1.f };
        }
        geometry.setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        osg::StateSet* state = geometry.getStateSet();
        auto& material = static_cast<SceneUtil::Material&>(*state->getAttribute(osg::StateAttribute::MATERIAL));
        material.setVertexColorMode(SceneUtil::VertexColorModes::AmbientAndDiffuse);
        material.setStateSet(state);
        osg::Group* shared = scene.mScene->getNode();
        scene.mScene->capture(*floor, GpuProducer::Animation, Mask_Static);
        shared->addChild(floor);
        FloorFixture result;
        result.mRoot = new osg::Group;
        result.mRoot->addChild(shared);
        result.mView = makeCullView(*result.mRoot);
        result.mView->setViewport(0, 0, sFloorWidth, sFloorWidth);
        result.mView->setProjectionMatrixAsOrtho(-64., 64., -64., 64., 1., 4000.);
        result.mView->setViewMatrixAsLookAt(osg::Vec3d(0., 0., 1000.), osg::Vec3d(), osg::Vec3d(0., 1., 0.));
        result.mView->setCullMask(Mask_Scene | Mask_Static);
        result.mView->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        return result;
    }

    TEST_F(MWRenderGpuSceneVk, covers_snow_vertex_colours)
    {
        Device& value = shared();
        // The floor lies beyond the roof map's bounds.
        const osg::Matrixf roof = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
        for (const bool terrain : { false, true })
            for (const bool perPixel : { false, true })
            {
                SCOPED_TRACE(terrain);
                SCOPED_TRACE(perPixel);
                Scene white(value, { { "surfaceWeather", "1" } });
                Scene tinted(value, { { "surfaceWeather", "1" } });
                FloorFixture whiteFloor = makeSnowFloor(white, terrain, perPixel, false);
                FloorFixture tintedFloor = makeSnowFloor(tinted, terrain, perPixel, true);
                const auto bareWhite = renderFloor(value, white, whiteFloor, {}, 0.5f);
                const auto bareTinted = renderFloor(value, tinted, tintedFloor, {}, 0.5f);
                for (const float strength : { 0.f, 0.5f, 1.f })
                {
                    SCOPED_TRACE(strength);
                    Clockwork::WeatherLightState weather;
                    weather.mSurfaceStrength = strength;
                    weather.mSurface.mSnow = 1.f;
                    const auto coveredWhite = renderFloor(
                        value, white, whiteFloor, weather, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
                    const auto coveredTinted = renderFloor(
                        value, tinted, tintedFloor, weather, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
                    for (std::size_t y = 8; y < 56; y += 8)
                        for (std::size_t x = 8; x < 56; x += 8)
                            for (std::size_t channel = 0; channel < 3; ++channel)
                            {
                                const std::size_t index = (y * sFloorWidth + x) * 4 + channel;
                                const float base = static_cast<float>(std::to_integer<int>(bareWhite.mPixels[index]));
                                ASSERT_GT(base, 20.f);
                                const float ratio = std::to_integer<int>(bareTinted.mPixels[index]) / base;
                                const float expected = ratio + (1.f - ratio) * 0.9f * strength;
                                EXPECT_NEAR(std::to_integer<int>(coveredTinted.mPixels[index]),
                                    std::to_integer<int>(coveredWhite.mPixels[index]) * expected, 3.f);
                            }
                }
                Clockwork::WeatherLightState weather;
                weather.mSurfaceStrength = 1.f;
                weather.mSurface.mSnow = 1.f;
                const auto upWhite
                    = renderFloor(value, white, whiteFloor, weather, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
                const auto downWhite = renderFloor(
                    value, white, whiteFloor, weather, 0.5f, -1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
                EXPECT_LT(shade(downWhite, 0.5f, 0.5f), shade(upWhite, 0.5f, 0.5f) * 0.5f);
            }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_actor_parts_bare)
    {
        Device& value = shared();
        // The floor lies beyond the roof map's bounds.
        const osg::Matrixf roof = osg::Matrixf::translate(100000.f, 100000.f, 0.f);
        Scene scene(value, { { "surfaceWeather", "1" } });
        FloorFixture floor = makeSnowFloor(scene, false, true, false);
        Clockwork::WeatherLightState weather;
        weather.mSurfaceStrength = 1.f;
        weather.mSurface.mSnow = 1.f;
        const auto bare = renderFloor(value, scene, floor, {}, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
        const auto covered
            = renderFloor(value, scene, floor, weather, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);

        // The actor's part reuses geometry a prop captured first.
        osg::Group& sceneNode = *scene.mScene->getNode();
        osg::ref_ptr<osg::Group> prop;
        for (unsigned int i = 0; i < sceneNode.getNumChildren(); ++i)
            if (sceneNode.getChild(i)->getNodeMask() == Mask_Static)
                prop = sceneNode.getChild(i)->asGroup();
        ASSERT_NE(prop, nullptr);
        osg::ref_ptr<osg::Group> actor = new osg::Group;
        actor->setNodeMask(Mask_Actor);
        actor->addChild(prop->getChild(0));
        sceneNode.removeChild(prop);
        scene.mScene->capture(*actor, GpuProducer::Actor);
        sceneNode.addChild(actor);
        floor.mView->setCullMask(floor.mView->getCullMask() | Mask_Actor);
        const auto worn = renderFloor(value, scene, floor, weather, 0.5f, 1.f, 0.f, 0.f, std::nullopt, nullptr, &roof);
        for (const float y : { 0.2f, 0.5f, 0.8f })
        {
            EXPECT_GT(std::abs(shade(covered, 0.5f, y) - shade(bare, 0.5f, y)), 0.01f) << y;
            EXPECT_EQ(shade(worn, 0.5f, y), shade(bare, 0.5f, y)) << y;
        }
    }

    TEST_F(MWRenderGpuSceneVk, settles_snow_on_open_ground_only)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene snowy(value, { { "surfaceWeather", "1" } });
        RoofFixture snowyFixture = makeRoofFixture(snowy, true);
        // Deep snow on the white floor: the snow's albedo.
        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        state.mSurface.mSnow = 1.f;
        const ShadowRender reference = renderRoofed(value, plain, plainFixture, {});
        const ShadowRender snow = renderRoofed(value, snowy, snowyFixture, state);
        for (const float y : { 0.2f, 0.5f, 0.8f })
        {
            EXPECT_EQ(shade(snow, 0.2f, y), shade(reference, 0.2f, y)) << y;
            // Deep snow on level ground takes the snow's albedo.
            EXPECT_NEAR(shade(snow, 0.8f, y), shade(reference, 0.8f, y) * (1.f - 0.9f * (1.f - 0.8f)), 3.f / 255.f)
                << y;
        }
    }

    TEST_F(MWRenderGpuSceneVk, closes_deep_snow_on_level_ground)
    {
        Device& value = shared();

        Scene snowy(value, { { "surfaceWeather", "1" } });
        RoofFixture snowyFixture = makeRoofFixture(snowy, true);
        // Eight units a pixel over open ground, past patch peaks.
        const FloorWindow window{ osg::Vec2f(6144.f, 0.f), 1024.f, 256 };
        // Two hours of snow, then a full cover.
        for (const float depth : { 0.95f, 1.f })
        {
            Clockwork::WeatherLightState state;
            state.mSurfaceStrength = 1.f;
            state.mSurface.mSnow = depth;
            const ShadowRender snow = renderRoofed(value, snowy, snowyFixture, state, window);
            // No patch stays bare: one shade over the whole window.
            int low = 255;
            int high = 0;
            for (std::size_t index = 0; index < snow.mPixels.size(); index += 4)
            {
                low = std::min(low, std::to_integer<int>(snow.mPixels[index]));
                high = std::max(high, std::to_integer<int>(snow.mPixels[index]));
            }
            EXPECT_LE(high - low, 1) << depth;
        }
    }

    int redAt(const ShadowRender& frame, std::size_t column, std::size_t row)
    {
        return std::to_integer<int>(frame.mPixels[(row * frame.mWidth + column) * 4]);
    }

    /// The red channel's spread over its mean.
    float redVariation(const ShadowRender& frame)
    {
        double sum = 0.;
        double squares = 0.;
        const double count = static_cast<double>(frame.mPixels.size() / 4);
        for (std::size_t index = 0; index < frame.mPixels.size(); index += 4)
        {
            const double red = std::to_integer<int>(frame.mPixels[index]);
            sum += red;
            squares += red * red;
        }
        const double mean = sum / count;
        return static_cast<float>(std::sqrt(std::max(squares / count - mean * mean, 0.)) / std::max(mean, 1.));
    }

    TEST_F(MWRenderGpuSceneVk, gives_settled_snow_grain_and_relief)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene snowy(value, { { "surfaceWeather", "1" } });
        RoofFixture snowyFixture = makeRoofFixture(snowy, true);
        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        state.mSurface.mSnow = 1.f;
        Clockwork::WeatherLightState bare;
        bare.mSurfaceStrength = 1.f;
        // A unit a pixel, inside each roof half.
        const FloorWindow open{ osg::Vec2f(2000.f, 0.f), 128.f, 256 };
        const FloorWindow roofed{ osg::Vec2f(-2000.f, 0.f), 128.f, 256 };
        const osg::Vec4f low(0.8f, 0.f, 0.6f, 0.f);

        // Grain under a high sun, relief under a low one.
        const ShadowRender high = renderRoofed(value, snowy, snowyFixture, state, open);
        const ShadowRender grazed = renderRoofed(value, snowy, snowyFixture, state, open, 0.0, std::nullopt, low);
        EXPECT_GT(redVariation(high), 0.005f);
        EXPECT_GT(redVariation(grazed), 2.f * redVariation(high));

        // The detail stays fixed to the world, not the frame.
        EXPECT_EQ(renderRoofed(value, snowy, snowyFixture, state, open, 7.5).mPixels, high.mPixels);
        const FloorWindow shifted{ osg::Vec2f(2001.f, 0.f), 128.f, 256 };
        const ShadowRender moved = renderRoofed(value, snowy, snowyFixture, state, shifted);
        int largest = 0;
        for (std::size_t row = 0; row < open.mWidth; ++row)
            for (std::size_t column = 0; column + 1 < open.mWidth; ++column)
                largest = std::max(largest, std::abs(redAt(moved, column, row) - redAt(high, column + 1, row)));
        EXPECT_LE(largest, 1);

        // Without snow, or under the roof, the floor is plain.
        EXPECT_EQ(renderRoofed(value, snowy, snowyFixture, bare, open).mPixels,
            renderRoofed(value, plain, plainFixture, {}, open).mPixels);
        EXPECT_EQ(renderRoofed(value, snowy, snowyFixture, state, roofed, 0.0, std::nullopt, low).mPixels,
            renderRoofed(value, plain, plainFixture, state, roofed, 0.0, std::nullopt, low).mPixels);
    }

    /// Correlation of two frames' red channels.
    float redCorrelation(const ShadowRender& first, const ShadowRender& second)
    {
        double sumFirst = 0.;
        double sumSecond = 0.;
        double squaresFirst = 0.;
        double squaresSecond = 0.;
        double products = 0.;
        const double count = static_cast<double>(first.mPixels.size() / 4);
        for (std::size_t index = 0; index < first.mPixels.size(); index += 4)
        {
            const double a = std::to_integer<int>(first.mPixels[index]);
            const double b = std::to_integer<int>(second.mPixels[index]);
            sumFirst += a;
            sumSecond += b;
            squaresFirst += a * a;
            squaresSecond += b * b;
            products += a * b;
        }
        const double meanFirst = sumFirst / count;
        const double meanSecond = sumSecond / count;
        const double spread
            = (squaresFirst / count - meanFirst * meanFirst) * (squaresSecond / count - meanSecond * meanSecond);
        return static_cast<float>((products / count - meanFirst * meanSecond) / std::sqrt(std::max(spread, 1e-12)));
    }

    TEST_F(MWRenderGpuSceneVk, settles_ash_like_snow)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene covered(value, { { "surfaceWeather", "1" } });
        RoofFixture coveredFixture = makeRoofFixture(covered, true);
        Clockwork::WeatherLightState snow;
        snow.mSurfaceStrength = 1.f;
        snow.mSurface.mSnow = 1.f;
        // Dust lies as snow at 0.65 of its depth.
        Clockwork::WeatherLightState shallow = snow;
        shallow.mSurface.mSnow = 0.65f;
        Clockwork::WeatherLightState ash;
        ash.mSurfaceStrength = 1.f;
        ash.mSurface.mAsh = 1.f;
        Clockwork::WeatherLightState blight;
        blight.mSurfaceStrength = 1.f;
        blight.mSurface.mBlight = 1.f;
        const ShadowRender reference = renderRoofed(value, plain, plainFixture, {});
        const ShadowRender snowy = renderRoofed(value, covered, coveredFixture, snow);
        const ShadowRender ashen = renderRoofed(value, covered, coveredFixture, ash);
        const ShadowRender blighted = renderRoofed(value, covered, coveredFixture, blight);
        std::array<float, 2> loss{};
        for (const float y : { 0.2f, 0.5f, 0.8f })
        {
            // The roof shelters all; open ground takes snow's share.
            EXPECT_EQ(shade(ashen, 0.2f, y), shade(reference, 0.2f, y)) << y;
            EXPECT_EQ(shade(blighted, 0.2f, y), shade(reference, 0.2f, y)) << y;
            const float open = shade(reference, 0.8f, y);
            EXPECT_NEAR(shade(snowy, 0.8f, y), open * (1.f - 0.9f * (1.f - 0.8f)), 3.f / 255.f) << y;
            // Dust takes at most 0.6, in its own colour.
            for (const auto& [frame, colour] : { std::pair{ &ashen, 0.214f }, std::pair{ &blighted, 0.279f } })
            {
                EXPECT_LE(shade(*frame, 0.8f, y), open + 1.f / 255.f) << y;
                EXPECT_GE(shade(*frame, 0.8f, y), open * (1.f - 0.6f * (1.f - colour)) - 3.f / 255.f) << y;
            }
            loss[0] += open - shade(ashen, 0.8f, y);
            loss[1] += open - shade(blighted, 0.8f, y);
        }
        // Both share one patch field; red loss follows each colour.
        EXPECT_GT(loss[1], 10.f / 255.f);
        EXPECT_NEAR(loss[0] / loss[1], (1.f - 0.214f) / (1.f - 0.279f), 0.03f);
        // Under a low sun, ash shows shallow snow's grain.
        const FloorWindow window{ osg::Vec2f(2000.f, 0.f), 128.f, 256 };
        const osg::Vec4f low(0.8f, 0.f, 0.6f, 0.f);
        const ShadowRender snowDetail
            = renderRoofed(value, covered, coveredFixture, shallow, window, 0.0, std::nullopt, low);
        const ShadowRender ashDetail
            = renderRoofed(value, covered, coveredFixture, ash, window, 0.0, std::nullopt, low);
        EXPECT_GT(redVariation(ashDetail), 0.5f * redVariation(snowDetail));
        EXPECT_GT(redCorrelation(ashDetail, snowDetail), 0.6f);
    }

    TEST_F(MWRenderGpuSceneVk, lets_drops_splash_and_ring_only_where_rain_reaches)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene wet(value, { { "surfaceWeather", "1" }, { "rainRippleDetail", "1" } });
        RoofFixture wetFixture = makeRoofFixture(wet, true);
        // A unit a pixel, well inside each roof half.
        for (const float x : { -2000.f, 2000.f })
        {
            const FloorWindow window{ osg::Vec2f(x, 0.f), 128.f, 256 };
            const std::size_t pixels = std::size_t{ window.mWidth } * window.mWidth;
            const ShadowRender reference = renderRoofed(value, plain, plainFixture, raining(1.f), window, 3.25);
            // Without falling rain, no drops, even on open ground.
            EXPECT_EQ(renderRoofed(value, wet, wetFixture, raining(0.f), window, 3.25).mPixels, reference.mPixels) << x;
            const ShadowRender crowns = renderRoofed(value, wet, wetFixture, raining(1.f), window, 3.25);
            const ShadowRender still = renderRoofed(value, wet, wetFixture, raining(0.f, 1.f), window, 3.25);
            const ShadowRender rings = renderRoofed(value, wet, wetFixture, raining(1.f, 1.f), window, 3.25);
            if (x < 0.f)
            {
                EXPECT_EQ(crowns.mPixels, reference.mPixels);
                EXPECT_EQ(rings.mPixels, reference.mPixels);
                continue;
            }
            // Crowns dot open ground: a few per thousand pixels.
            EXPECT_GT(countChanged(crowns, reference), pixels / 1000);
            EXPECT_LT(countChanged(crowns, reference), pixels / 20);
            // The puddles' rings move their sheen.
            EXPECT_GT(countChanged(rings, still), pixels / 1000);
        }
    }

    TEST_F(MWRenderGpuSceneVk, stops_surface_water_underwater)
    {
        Device& value = shared();

        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene wet(value, { { "surfaceWeather", "1" }, { "rainRippleDetail", "1" } });
        RoofFixture wetFixture = makeRoofFixture(wet, true);
        const FloorWindow window{ osg::Vec2f(2000.f, 0.f), 128.f, 256 };
        const std::size_t pixels = std::size_t{ window.mWidth } * window.mWidth;
        const Clockwork::WeatherLightState state = raining(1.f, 1.f);
        const ShadowRender reference = renderRoofed(value, plain, plainFixture, state, window, 3.25);
        const ShadowRender exposed = renderRoofed(value, wet, wetFixture, state, window, 3.25);
        EXPECT_GT(countChanged(exposed, reference), pixels / 1000);
        EXPECT_EQ(renderRoofed(value, wet, wetFixture, state, window, 3.25, -1.f).mPixels, exposed.mPixels);
        for (const float water : { 0.f, 64.f })
        {
            const ShadowRender submerged = renderRoofed(value, plain, plainFixture, state, window, 3.25, water);
            EXPECT_EQ(renderRoofed(value, wet, wetFixture, state, window, 3.25, water).mPixels, submerged.mPixels)
                << water;
        }
    }

    /// Settled cover on open floor, then with water around it.
    void expectCoverAboveWater(Device& value, const Clockwork::WeatherLightState& state)
    {
        Scene plain(value);
        RoofFixture plainFixture = makeRoofFixture(plain, true);
        Scene covered(value, { { "surfaceWeather", "1" } });
        RoofFixture coveredFixture = makeRoofFixture(covered, true);
        const FloorWindow window{ osg::Vec2f(2000.f, 0.f), 128.f, 256 };
        const std::size_t pixels = std::size_t{ window.mWidth } * window.mWidth;
        const ShadowRender reference = renderRoofed(value, plain, plainFixture, state, window);
        const ShadowRender exposed = renderRoofed(value, covered, coveredFixture, state, window);
        EXPECT_GT(countChanged(exposed, reference), pixels / 2);
        // Water below the floor leaves the cover whole.
        EXPECT_EQ(renderRoofed(value, covered, coveredFixture, state, window, 0.0, -1.f).mPixels, exposed.mPixels);
        for (const float water : { 0.f, 64.f })
        {
            const ShadowRender submerged = renderRoofed(value, plain, plainFixture, state, window, 0.0, water);
            EXPECT_EQ(
                renderRoofed(value, covered, coveredFixture, state, window, 0.0, water).mPixels, submerged.mPixels)
                << water;
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_snow_above_water)
    {
        Device& value = shared();

        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        state.mSurface.mSnow = 1.f;
        expectCoverAboveWater(value, state);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_dust_above_water)
    {
        Device& value = shared();

        Clockwork::WeatherLightState state;
        state.mSurfaceStrength = 1.f;
        state.mSurface.mAsh = 1.f;
        expectCoverAboveWater(value, state);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_cover_under_a_raised_map)
    {
        Device& value = shared();

        Scene grounded(value, { { "surfaceWeather", "1" } });
        RoofFixture groundedFixture = makeRoofFixture(grounded, true);
        // A high eye lifts the map's floor above the ground.
        Scene raised(value, { { "surfaceWeather", "1" } });
        RoofFixture raisedFixture = makeRoofFixture(raised, true, 3250.);
        Clockwork::WeatherLightState snow;
        snow.mSurfaceStrength = 1.f;
        snow.mSurface.mSnow = 1.f;
        Clockwork::WeatherLightState dust;
        dust.mSurfaceStrength = 1.f;
        dust.mSurface.mAsh = 1.f;
        for (const Clockwork::WeatherLightState& state : { snow, dust, soaked(1.f) })
        {
            const ShadowRender expected = renderRoofed(value, grounded, groundedFixture, state);
            const ShadowRender frame = renderRoofed(value, raised, raisedFixture, state);
            // Open ground keeps its cover; the roof still shelters.
            EXPECT_NE(shade(frame, 0.8f, 0.2f), shade(frame, 0.2f, 0.2f));
            EXPECT_EQ(frame.mPixels, expected.mPixels);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_cover_off_self_lit_surfaces)
    {
        Device& value = shared();

        Clockwork::WeatherLightState snow;
        snow.mSurfaceStrength = 1.f;
        snow.mSurface.mSnow = 1.f;
        Clockwork::WeatherLightState ash;
        ash.mSurfaceStrength = 1.f;
        ash.mSurface.mAsh = 1.f;
        // Snow, ash and rain at full strength together.
        Clockwork::WeatherLightState storm = raining(1.f, 1.f);
        storm.mSurface.mSnow = 1.f;
        storm.mSurface.mAsh = 1.f;
        // A unit a pixel on open ground, where drops land.
        const FloorWindow open{ osg::Vec2f(2000.f, 0.f), 128.f, 256 };
        const std::size_t pixels = std::size_t{ open.mWidth } * open.mWidth;
        for (const bool perPixel : { false, true })
        {
            // Unlit ground, then a lava plane's emission of one.
            for (const float emission : { 0.f, 1.f })
            {
                Scene plain(value);
                RoofFixture plainFixture = makeRoofFixture(plain, perPixel, 2000., emission);
                Scene covered(value, { { "surfaceWeather", "1" }, { "rainRippleDetail", "1" } });
                RoofFixture coveredFixture = makeRoofFixture(covered, perPixel, 2000., emission);
                for (const Clockwork::WeatherLightState& state : { snow, ash, raining(1.f, 1.f), storm })
                {
                    const ShadowRender reference = renderRoofed(value, plain, plainFixture, state, open, 3.25);
                    const ShadowRender frame = renderRoofed(value, covered, coveredFixture, state, open, 3.25);
                    const std::size_t changed = countChanged(frame, reference);
                    if (emission > 0.f)
                        EXPECT_EQ(frame.mPixels, reference.mPixels) << perPixel << " changed " << changed;
                    else
                        EXPECT_GT(changed, pixels / 2) << perPixel;
                }
            }
        }

        // Cover stays whole below 0.3 and halves at 0.55.
        for (const auto& [emission, kept] :
            { std::pair{ 0.f, 1.f }, std::pair{ 0.25f, 1.f }, std::pair{ 0.55f, 0.5f } })
        {
            Scene plain(value);
            RoofFixture plainFixture = makeRoofFixture(plain, true, 2000., emission);
            Scene covered(value, { { "surfaceWeather", "1" } });
            RoofFixture coveredFixture = makeRoofFixture(covered, true, 2000., emission);
            const ShadowRender reference = renderRoofed(value, plain, plainFixture, {});
            const ShadowRender frame = renderRoofed(value, covered, coveredFixture, snow);
            for (const float y : { 0.2f, 0.5f, 0.8f })
            {
                const float expected = shade(reference, 0.8f, y) * (1.f - kept * 0.9f * (1.f - 0.8f));
                EXPECT_NEAR(shade(frame, 0.8f, y), expected, 3.f / 255.f) << emission << ' ' << y;
            }
        }
    }
}
