#include <components/diagnostics/identity.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/sceneutil/shadow.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>

#include <gtest/gtest.h>

#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osgShadow/ShadowedScene>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgUtil/UpdateVisitor>

#include <cmath>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    struct ManagerFixture
    {
        Shader::ShaderManager mShaders;
        osg::ref_ptr<SceneUtil::LightManager> mScene = new SceneUtil::LightManager;
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        std::optional<SceneUtil::ShadowManager> mManager;

        ManagerFixture()
        {
            Diagnostics::runtime().mRendererEntry = "opengl";
            mShaders.setMaxTextureUnits(16);
            mManager.emplace(mScene, mRoot, ~0u, ~0u, ~0u, Settings::shadows(), mShaders);
        }
    };

    /// The manager singleton never clears.
    ManagerFixture& sharedFixture()
    {
        static ManagerFixture fixture;
        return fixture;
    }

    std::string cascadeList(int requested, const char* entry)
    {
        ManagerFixture& fixture = sharedFixture();
        const std::string previous = Diagnostics::runtime().mRendererEntry;
        const int before = Settings::shadows().mNumberOfShadowMaps;
        const bool enabled = Settings::shadows().mEnableShadows;
        Diagnostics::runtime().mRendererEntry = entry;
        Settings::shadows().mNumberOfShadowMaps.set(requested);
        Settings::shadows().mEnableShadows.set(true);
        fixture.mManager->setupShadowSettings(Settings::shadows(), fixture.mShaders);
        const std::string result = fixture.mManager->getShadowDefines(Settings::shadows())["shadow_texture_unit_list"];
        Settings::shadows().mNumberOfShadowMaps.set(before);
        Settings::shadows().mEnableShadows.set(enabled);
        Diagnostics::runtime().mRendererEntry = previous;
        return result;
    }

    std::size_t countText(const std::string& text, std::string_view needle)
    {
        std::size_t count = 0;
        for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
            ++count;
        return count;
    }

    TEST(SceneUtilShadowManager, keeps_the_classic_entry_clear)
    {
        EXPECT_EQ(sharedFixture().mManager->getLocalShadows(), nullptr);
    }

    TEST(SceneUtilShadowManager, clamps_the_vulkan_cascades)
    {
        std::ostringstream captured;
        std::streambuf* const previous = std::cout.rdbuf(captured.rdbuf());
        const std::string clamped = cascadeList(4, "vulkan 1.4");
        const std::string single = cascadeList(1, "vulkan 1.4");
        const std::string opengl = cascadeList(4, "opengl");
        std::cout.rdbuf(previous);

        EXPECT_EQ(clamped, "0,1,2");
        EXPECT_EQ(single, "0");
        EXPECT_EQ(opengl, "0,1,2,3");
        EXPECT_EQ(countText(captured.str(), "Vulkan draws at most"), 1u);
    }

    /// The strength defines at one setting on one entry.
    std::pair<std::string, std::string> strengthDefines(float strength, const char* entry)
    {
        ManagerFixture& fixture = sharedFixture();
        const std::string previous = Diagnostics::runtime().mRendererEntry;
        const float before = Settings::shadows().mLocalShadowStrength;
        const bool enabled = Settings::shadows().mEnableShadows;
        const bool upgrades = Settings::shadows().mUpgrades;
        Diagnostics::runtime().mRendererEntry = entry;
        Settings::shadows().mLocalShadowStrength.set(strength);
        Settings::shadows().mEnableShadows.set(true);
        Settings::shadows().mUpgrades.set(true);
        Shader::ShaderManager::DefineMap defines = fixture.mManager->getShadowDefines(Settings::shadows());
        Settings::shadows().mLocalShadowStrength.set(before);
        Settings::shadows().mEnableShadows.set(enabled);
        Settings::shadows().mUpgrades.set(upgrades);
        Diagnostics::runtime().mRendererEntry = previous;
        return { defines["localShadowStrength"], defines["localShadowStrengthValue"] };
    }

    TEST(SceneUtilShadowManager, compiles_the_strength_only_when_set)
    {
        const auto [on, value] = strengthDefines(0.75f, "vulkan 1.4");
        EXPECT_EQ(on, "1");
        EXPECT_FLOAT_EQ(std::stof(value), 0.75f);
        EXPECT_EQ(strengthDefines(0.f, "vulkan 1.4").first, "0");
        EXPECT_EQ(strengthDefines(0.75f, "opengl").first, "0");
        const auto disabled = SceneUtil::ShadowManager::getShadowsDisabledDefines();
        EXPECT_EQ(disabled.at("localShadowStrength"), "0");
    }

    constexpr unsigned int sActorMask = 1u << 3;
    constexpr unsigned int sStaticMask = 1u << 11;
    constexpr unsigned int sSceneMask = 1u << 14;
    constexpr unsigned int sSunMask = 1u << 30;

    osg::ref_ptr<osg::Geometry> makeBox(const osg::Vec3f& min, const osg::Vec3f& max)
    {
        osg::ref_ptr<osg::Vec3Array> corners = new osg::Vec3Array;
        for (int i = 0; i < 8; ++i)
            corners->push_back(
                osg::Vec3f(i & 1 ? max.x() : min.x(), i & 2 ? max.y() : min.y(), i & 4 ? max.z() : min.z()));
        osg::ref_ptr<osg::Geometry> box = new osg::Geometry;
        box->setVertexArray(corners);
        box->addPrimitiveSet(new osg::DrawArrays(osg::PrimitiveSet::POINTS, 0, 8));
        return box;
    }

    /// Each cascade's projection after two frames, the actor moved between.
    std::vector<osg::Matrixd> indoorCascades(const char* entry, float step)
    {
        const std::string previous = Diagnostics::runtime().mRendererEntry;
        Diagnostics::runtime().mRendererEntry = entry;

        osg::ref_ptr<osgShadow::ShadowedScene> shadowed = new osgShadow::ShadowedScene;
        osg::ref_ptr<SceneUtil::MWShadowTechnique> technique = new SceneUtil::MWShadowTechnique;
        shadowed->setShadowTechnique(technique);
        osgShadow::ShadowSettings& settings = *shadowed->getShadowSettings();
        settings.setNumShadowMapsPerLight(3);
        settings.setMultipleShadowMapHint(osgShadow::ShadowSettings::CASCADED);
        settings.setShadowMapProjectionHint(osgShadow::ShadowSettings::PERSPECTIVE_SHADOW_MAP);
        settings.setComputeNearFarModeOverride(osg::CullSettings::COMPUTE_NEAR_FAR_USING_BOUNDING_VOLUMES);
        settings.setTextureSize(osg::Vec2s(2048, 2048));
        // Indoors only actors cast.
        settings.setCastsShadowTraversalMask(sSceneMask | sActorMask);
        technique->setWorldMask(sStaticMask);
        technique->setMaximumShadowMapDistance(8192.f);
        technique->setSplitPointUniformLogarithmicRatio(0.95);
        technique->enableShadows();

        // The interior sun.
        osg::ref_ptr<SceneUtil::LightManager> lights = new SceneUtil::LightManager;
        auto sun = std::make_shared<SceneUtil::Light>();
        sun->setPosition(osg::Vec4f(-1.f, 0.785f, 0.785f, 0.f));
        lights->setSunlight(sun);
        lights->setNodeMask(sSunMask);
        shadowed->addChild(lights);

        osg::ref_ptr<osg::Geometry> floor = makeBox(osg::Vec3f(-500, -500, -8), osg::Vec3f(500, 500, 0));
        floor->setNodeMask(sStaticMask);
        shadowed->addChild(floor);
        osg::ref_ptr<osg::MatrixTransform> actor = new osg::MatrixTransform;
        actor->setNodeMask(sActorMask);
        actor->addChild(makeBox(osg::Vec3f(-20, -20, 0), osg::Vec3f(20, 20, 130)));
        shadowed->addChild(actor);

        osg::ref_ptr<osgUtil::SceneView> view = new osgUtil::SceneView;
        osg::ref_ptr<osg::State> state = new osg::State;
        state->setContextID(osg::GraphicsContext::createNewContextID());
        view->setDefaults(0);
        view->setState(state);
        view->setFrameStamp(new osg::FrameStamp);
        view->setViewport(0, 0, 640, 360);
        view->setCullMask(sSceneMask | sStaticMask | sActorMask);
        // The game's camera keeps its own near plane.
        view->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        view->setSceneData(shadowed);

        std::vector<osg::Matrixd> result;
        for (unsigned int frame = 0; frame < 2; ++frame)
        {
            actor->setMatrix(osg::Matrixd::translate(-105 + frame * step, 24, 0));
            view->setProjectionMatrixAsPerspective(80, 16.0 / 9.0, 1, 32000);
            view->setViewMatrixAsLookAt(osg::Vec3d(-6, -26, 138), osg::Vec3d(-110, 30, 0), osg::Vec3d(0, 0, 1));
            view->getFrameStamp()->setFrameNumber(frame);
            osgUtil::UpdateVisitor update;
            update.setFrameStamp(view->getFrameStamp());
            update.setTraversalNumber(frame);
            shadowed->accept(update);
            view->cull();
        }
        for (const auto& [order, stage] : view->getRenderStage()->getPreRenderList())
            result.push_back(stage->getCamera()->getProjectionMatrix());
        Diagnostics::runtime().mRendererEntry = previous;
        return result;
    }

    bool sameMatrices(const std::vector<osg::Matrixd>& left, const std::vector<osg::Matrixd>& right)
    {
        if (left.size() != right.size())
            return false;
        for (std::size_t i = 0; i < left.size(); ++i)
            for (int cell = 0; cell < 16; ++cell)
                if (std::abs(left[i].ptr()[cell] - right[i].ptr()[cell]) > 1e-9 * (1.0 + std::abs(left[i].ptr()[cell])))
                    return false;
        return true;
    }

    TEST(SceneUtilShadowTechnique, holds_indoor_cascades_still)
    {
        const std::vector<osg::Matrixd> still = indoorCascades("vulkan 1.3", 0.f);
        const std::vector<osg::Matrixd> moved = indoorCascades("vulkan 1.3", 7.f);
        ASSERT_EQ(still.size(), 3u);
        for (const osg::Matrixd& matrix : still)
            for (int cell = 0; cell < 16; ++cell)
                EXPECT_TRUE(std::isfinite(matrix.ptr()[cell]));
        // A moving actor leaves the Vulkan maps in place.
        EXPECT_TRUE(sameMatrices(still, moved));
        // The classic entry keeps fitting its maps to the casters.
        EXPECT_FALSE(sameMatrices(indoorCascades("opengl", 0.f), indoorCascades("opengl", 7.f)));
    }

    osg::Matrixd shadowProjection(const std::vector<osg::Vec3d>& corners)
    {
        osg::ref_ptr<osgShadow::ShadowedScene> scene = new osgShadow::ShadowedScene;
        osg::ref_ptr<SceneUtil::MWShadowTechnique> technique = new SceneUtil::MWShadowTechnique;
        scene->setShadowTechnique(technique);
        osg::ref_ptr<osgUtil::CullVisitor> cull = new osgUtil::CullVisitor;
        cull->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        cull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        cull->pushProjectionMatrix(new osg::RefMatrix);
        cull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        SceneUtil::MWShadowTechnique::Frustum frustum(cull, 0., 10.);
        frustum.corners = corners;
        frustum.eye.set(0., 0., 5.);
        frustum.center.set(0., 0., 0.);
        frustum.frustumCenterLine.set(0., 0., -1.);
        SceneUtil::MWShadowTechnique::LightData light(nullptr);
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        EXPECT_TRUE(technique->adjustPerspectiveShadowMapCameraSettings(nullptr, frustum, light, camera, 0., 10.));
        const osg::Matrixd projection = camera->getProjectionMatrix();
        for (int cell = 0; cell < 16; ++cell)
            EXPECT_TRUE(std::isfinite(projection.ptr()[cell]));
        return projection;
    }

    TEST(SceneUtilShadowTechnique, keeps_isolated_boundary_edges)
    {
        std::vector<osg::Vec3d> corners(8, osg::Vec3d(0., 0., 0.));
        // Removing the middle edge leaves only its extrusion.
        corners[1].set(1., 1., -0.75);
        corners[7].set(2., 2., 0.);
        const osg::Matrixd projection = shadowProjection(corners);
        EXPECT_DOUBLE_EQ(projection(0, 0), 1.);
        EXPECT_DOUBLE_EQ(projection(1, 1), 2.);
    }

    TEST(SceneUtilShadowTechnique, fits_degenerate_shadow_hulls)
    {
        for (const osg::Vec3d& middle : { osg::Vec3d(0., 0., 0.), osg::Vec3d(1., 1., 0.) })
        {
            SCOPED_TRACE(middle.x());
            std::vector<osg::Vec3d> corners(8, osg::Vec3d(0., 0., 0.));
            corners[1] = middle;
            corners[7].set(2., 2., 0.);
            const osg::Matrixd projection = shadowProjection(corners);
            EXPECT_DOUBLE_EQ(projection(0, 0), 1.);
            EXPECT_DOUBLE_EQ(projection(1, 1), 2.);
        }
    }

    TEST(SceneUtilShadowTechnique, fits_ordinary_shadow_hulls)
    {
        std::vector<osg::Vec3d> corners;
        for (const int corner : { 0, 1, 5, 4, 2, 3, 7, 6 })
            corners.emplace_back(corner & 1 ? 0.5 : -0.5, corner & 2 ? 0.5 : -0.5, corner & 4 ? 0.5 : -0.5);
        const osg::Matrixd projection = shadowProjection(corners);
        EXPECT_DOUBLE_EQ(projection(0, 0), 2.);
        EXPECT_DOUBLE_EQ(projection(1, 1), 2.);
    }
    TEST(SceneUtilShadowTechnique, keepsAlignedLightCoverage)
    {
        osg::ref_ptr<osgShadow::ShadowedScene> scene = new osgShadow::ShadowedScene;
        osg::ref_ptr<SceneUtil::MWShadowTechnique> technique = new SceneUtil::MWShadowTechnique;
        scene->setShadowTechnique(technique);
        scene->addChild(makeBox(osg::Vec3f(-10, -10, -10), osg::Vec3f(10, 10, 10)));
        osg::ref_ptr<osgUtil::CullVisitor> cull = new osgUtil::CullVisitor;
        cull->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        cull->pushViewport(new osg::Viewport(0, 0, 16, 16));
        cull->pushProjectionMatrix(new osg::RefMatrix);
        cull->pushModelViewMatrix(new osg::RefMatrix, osg::Transform::ABSOLUTE_RF);
        SceneUtil::MWShadowTechnique::Frustum frustum(cull, 1., 100.);
        frustum.center.set(0., 0., 0.);
        frustum.frustumCenterLine.set(1., 0.01, 0.01);
        frustum.frustumCenterLine.normalize();
        frustum.eye = -frustum.frustumCenterLine * 100.;
        frustum.modelViewMatrix.makeLookAt(frustum.eye, frustum.center, osg::Vec3d(0., 0., 1.));
        frustum.corners.clear();
        for (unsigned int corner = 0; corner < 8; ++corner)
            frustum.corners.emplace_back(corner & 1 ? 1. : -1., corner & 2 ? 1. : -1., corner & 4 ? 1. : -1.);
        SceneUtil::MWShadowTechnique::LightData light(nullptr);
        light.directionalLight = true;
        for (const double sign : { -1., 1. })
            for (const double offset : { 0., 0.001, 0.3 })
            {
                SCOPED_TRACE(testing::Message() << sign << ' ' << offset);
                light.lightDir = frustum.frustumCenterLine * sign + osg::Vec3d(0., offset, 0.);
                if (offset != 0.)
                    light.lightDir.normalize();
                osg::Matrixd projection, view;
                const bool valid = technique->computeShadowCameraSettings(frustum, light, projection, view);
                EXPECT_TRUE(valid);
                if (!valid)
                    continue;
                for (const osg::Vec3d& corner : frustum.corners)
                {
                    const osg::Vec3d clip = corner * view * projection;
                    for (unsigned int axis = 0; axis < 3; ++axis)
                        EXPECT_LE(std::abs(clip[axis]), 1. + 1e-8);
                }
            }
    }
}
