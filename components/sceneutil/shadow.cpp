#include "shadow.hpp"

#include <limits>
#include <numbers>

#include <osgShadow/ShadowSettings>
#include <osgShadow/ShadowedScene>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/settings/categories/shadows.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/stereo/stereomanager.hpp>
#include <components/terrain/horizon.hpp>
#include <components/vulkan/bindings.hpp>

#include "farshadow.hpp"
#include "localshadows.hpp"
#include "mwshadowtechnique.hpp"
#include "worldshadows.hpp"

namespace
{
    // Texels across the far sun map.
    constexpr int sFarMapSize = 4096;
    // The GI sun map: about six units a texel.
    constexpr int sGiSunSize = 2048;

    /// Low detail keeps the horizon term alone.
    bool farShadows(const Settings::ShadowsCategory& settings, const Settings::EffectiveShading& shading)
    {
        return shading.mDistantObjectShadows && settings.mMaximumShadowMapDistance > 0
            && Terrain::Horizon::highDetail(settings.mDistantTerrainShadowQuality.get());
    }
}

namespace SceneUtil
{
    using namespace osgShadow;

    static_assert(LocalShadowManager::sMaxSlots == Vulkan::Bindings::sShadowSlots);
    static_assert(LocalShadowManager::sColumns == Vulkan::Bindings::sShadowColumns);
    static_assert(LocalShadowManager::sPasses == Vulkan::Bindings::sShadowPasses);

    ShadowManager* ShadowManager::sInstance = nullptr;

    const ShadowManager& ShadowManager::instance()
    {
        if (sInstance)
            return *sInstance;
        else
            throw std::logic_error("No ShadowManager exists yet");
    }

    void ShadowManager::setupShadowSettings(
        const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager)
    {
        mEnableShadows = settings.mEnableShadows;

        if (mEnableShadows)
            mShadowTechnique->enableShadows();
        else
            mShadowTechnique->disableShadows();

        mShadowSettings->setReceivesShadowTraversalMask(~0u);

        int numberOfShadowMapsPerLight = settings.mNumberOfShadowMaps;
        const int cascadeLimit = static_cast<int>(Vulkan::Bindings::sShadowCascades);
        if (Diagnostics::runtime().mRendererEntry != "opengl" && numberOfShadowMapsPerLight > cascadeLimit)
        {
            Log(Debug::Warning) << "Vulkan draws at most " << cascadeLimit << " shadow cascades";
            numberOfShadowMapsPerLight = cascadeLimit;
        }

        mShadowSettings->setNumShadowMapsPerLight(numberOfShadowMapsPerLight);
        mShadowSettings->setBaseShadowTextureUnit(shaderManager.reserveGlobalTextureUnits(
            Shader::ShaderManager::Slot::ShadowMaps, numberOfShadowMapsPerLight));

        const Settings::EffectiveShading shading = Settings::effectiveShading();
        if (LocalShadowManager* const local = getLocalShadows())
            local->configure(LocalShadowManager::Settings{
                .mCasters = settings.mIndoorShadowCasters,
                .mMapSize = settings.mIndoorShadowMapSize,
                .mLights = settings.mIndoorShadowLights,
                .mReach = settings.mIndoorShadowReach,
                .mFloorMargin = settings.mIndoorShadowFloorMargin,
                .mDistance = settings.mMaximumShadowMapDistance > 0.f ? settings.mMaximumShadowMapDistance : 4096.f,
                .mBlockers = shading.mSunBlockers,
                .mExtendedReach = settings.mIndoorShadowExtendedReach,
                .mReachMultiplier = settings.mIndoorShadowReachMultiplier,
                .mSourceRadius = settings.mLocalShadowSourceRadius,
                .mCarriedSourceRadius = settings.mCarriedLightShadowSourceRadius,
            });

        if (WorldShadowManager* const world = getWorldShadows())
        {
            const Diagnostics::Runtime& device = Diagnostics::runtime();
            const int lights = worldShadowLights(
                settings.mLocalWorldShadowLights, device.mDeviceMemory, device.mDiscrete, device.mMaxArrayLayers);
            if (lights != settings.mLocalWorldShadowLights)
                Log(Debug::Info) << "World shadow lights sized from the device: " << lights;
            const int fine = worldFineSlots(settings.mLocalWorldShadowMapSize, device.mDeviceMemory, device.mDiscrete);
            Log(Debug::Info) << "World shadow cubes for moving lights: " << fine;
            const int cache = worldCacheLayers(
                settings.mLocalWorldShadowMapSize, device.mDeviceBudget, device.mDiscrete, device.mMaxArrayLayers);
            if (device.mRendererEntry != "opengl" && settings.mLocalWorldShadowMovingRate > 0)
            {
                if (cache == 0)
                    Log(Debug::Info) << "Moving objects cast no world shadows without a discrete GPU";
                else
                    Log(Debug::Info) << "World shadow cache faces for moving objects: " << cache;
            }
            world->configure(WorldShadowManager::Settings{
                .mEnabled = shading.mWorldCubes,
                .mLights = lights,
                .mMapSize = settings.mLocalWorldShadowMapSize,
                .mDistance = settings.mMaximumShadowMapDistance > 0.f ? settings.mMaximumShadowMapDistance : 4096.f,
                .mSourceRadius = settings.mLocalShadowSourceRadius,
                .mCarriedSourceRadius = settings.mCarriedLightShadowSourceRadius,
                .mFine = fine,
                .mMovingRate = settings.mLocalWorldShadowMovingRate,
                .mCacheLayers = cache,
                .mGrowth = worldAtlasStep(settings.mLocalWorldShadowMapSize, device.mDeviceBudget),
            });
        }

        if (FarShadowMap* const far = getFarShadows())
            far->configure({ .mMapSize = farShadows(settings, shading) ? sFarMapSize : 0,
                .mReach = Settings::camera().mViewingDistance,
                .mShadowDistance = settings.mMaximumShadowMapDistance });
        // Small sun steps keep each redraw's bounce change faint.
        if (FarShadowMap* const gi = getGiSun())
            gi->configure({ .mMapSize = sGiSunSize,
                .mReach = 0.f,
                .mSunStep = 0.125 * std::numbers::pi / 180.,
                .mRecentre = 1. / 8.,
                .mBelow = 3072.f,
                .mAbove = 6144.f,
                .mGap = 1. });

        const float maximumShadowMapDistance = settings.mMaximumShadowMapDistance;
        if (maximumShadowMapDistance > 0)
        {
            const float shadowFadeStart = settings.mShadowFadeStart;
            mShadowTechnique->setMaximumShadowMapDistance(maximumShadowMapDistance);
            mShadowTechnique->setShadowFadeStart(maximumShadowMapDistance * shadowFadeStart);
        }
        else
        {
            mShadowTechnique->setMaximumShadowMapDistance(std::numeric_limits<float>::max());
            mShadowTechnique->setShadowFadeStart(std::numeric_limits<float>::max());
        }

        mShadowSettings->setMinimumShadowMapNearFarRatio(settings.mMinimumLispsmNearFarRatio);

        const std::string& computeSceneBounds = settings.mComputeSceneBounds;
        if (Misc::StringUtils::ciEqual(computeSceneBounds, "primitives"))
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::COMPUTE_NEAR_FAR_USING_PRIMITIVES);
        else if (Misc::StringUtils::ciEqual(computeSceneBounds, "bounds"))
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::COMPUTE_NEAR_FAR_USING_BOUNDING_VOLUMES);
        else
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        const short mapres = static_cast<short>(settings.mShadowMapResolution);
        mShadowSettings->setTextureSize(osg::Vec2s(mapres, mapres));

        mShadowTechnique->setSplitPointUniformLogarithmicRatio(settings.mSplitPointUniformLogarithmicRatio);
        mShadowTechnique->setSplitPointDeltaBias(settings.mSplitPointBias);

        mShadowTechnique->setPolygonOffset(settings.mPolygonOffsetFactor, settings.mPolygonOffsetUnits);

        if (settings.mUseFrontFaceCulling)
            mShadowTechnique->enableFrontFaceCulling();
        else
            mShadowTechnique->disableFrontFaceCulling();

        mShadowSettings->setMultipleShadowMapHint(osgShadow::ShadowSettings::CASCADED);

        if (mEnableShadows && settings.mEnableDebugHud)
            mShadowTechnique->enableDebugHUD();
        else
            mShadowTechnique->disableDebugHUD();
    }

    void ShadowManager::setOutdoorShadowCastingMask(unsigned int mask)
    {
        mOutdoorShadowCastingMask = mask;
    }

    void ShadowManager::setIndoorShadowCastingMask(unsigned int mask)
    {
        mIndoorShadowCastingMask = mask;
    }

    void ShadowManager::setupShaders(Shader::ShaderManager& shaderManager) const
    {
        mShadowTechnique->setupCastingShader(shaderManager);
    }

    CasterPrograms ShadowManager::getCasterPrograms() const
    {
        return mShadowTechnique->getCasterPrograms();
    }

    void ShadowManager::disableShadowsForStateSet(osg::StateSet& stateset) const
    {
        osg::ref_ptr<osg::Image> fakeShadowMapImage = new osg::Image();
        fakeShadowMapImage->allocateImage(1, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT);
        *(float*)fakeShadowMapImage->data() = std::numeric_limits<float>::infinity();
        osg::ref_ptr<osg::Texture> fakeShadowMapTexture = new osg::Texture2D(fakeShadowMapImage);
        fakeShadowMapTexture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        fakeShadowMapTexture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        fakeShadowMapTexture->setShadowComparison(true);
        fakeShadowMapTexture->setShadowCompareFunc(osg::Texture::ShadowCompareFunc::ALWAYS);
        for (unsigned int i = mShadowSettings->getBaseShadowTextureUnit();
             i < mShadowSettings->getBaseShadowTextureUnit() + mShadowSettings->getNumShadowMapsPerLight(); ++i)
        {
            stateset.setTextureAttribute(i, fakeShadowMapTexture,
                osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
            stateset.addUniform(new osg::Uniform(
                ("shadowTexture" + std::to_string(i - mShadowSettings->getBaseShadowTextureUnit())).c_str(),
                static_cast<int>(i)));
        }
        stateset.addUniform(new osg::Uniform("maximumShadowMapDistance", 0.00001f));
        stateset.addUniform(new osg::Uniform("shadowFadeStart", 0.0f));
    }

    ShadowManager::ShadowManager(const osg::ref_ptr<LightManager>& sceneRoot, const osg::ref_ptr<osg::Group>& rootNode,
        unsigned int outdoorShadowCastingMask, unsigned int indoorShadowCastingMask, unsigned int worldMask,
        const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager)
        : mShadowedScene(new osgShadow::ShadowedScene)
        , mShadowTechnique(new MWShadowTechnique)
        , mOutdoorShadowCastingMask(outdoorShadowCastingMask)
        , mIndoorShadowCastingMask(indoorShadowCastingMask)
    {
        if (sInstance)
            throw std::logic_error("A ShadowManager already exists");

        mShadowedScene->setShadowTechnique(mShadowTechnique);

        if (Stereo::getStereo())
            Stereo::Manager::instance().setShadowTechnique(mShadowTechnique);

        mShadowedScene->addChild(sceneRoot);
        rootNode->addChild(mShadowedScene);
        mShadowedScene->setNodeMask(sceneRoot->getNodeMask());

        mShadowSettings = mShadowedScene->getShadowSettings();
        // The classic entry has no local shadows.
        if (Diagnostics::runtime().mRendererEntry != "opengl")
        {
            mShadowTechnique->setLocalShadows(std::make_unique<LocalShadowManager>(*sceneRoot, worldMask));
            mShadowTechnique->setWorldShadows(std::make_unique<WorldShadowManager>(*sceneRoot, worldMask));
            mShadowTechnique->setFarShadows(std::make_unique<FarShadowMap>());
            if (Settings::shaders().mIndirectLight > 0.f)
                mShadowTechnique->setGiSun(std::make_unique<FarShadowMap>(sGiSunTag));
        }
        setupShadowSettings(settings, shaderManager);

        mShadowTechnique->setWorldMask(worldMask);

        enableOutdoorMode();

        sInstance = this;
    }

    const osg::Vec3Array* ShadowManager::getDebugFrustum(unsigned int traversalNumber) const
    {
        return mShadowTechnique->getDebugFrustum(traversalNumber);
    }

    LocalShadowManager* ShadowManager::getLocalShadows()
    {
        return mShadowTechnique->getLocalShadows();
    }

    WorldShadowManager* ShadowManager::getWorldShadows()
    {
        return mShadowTechnique->getWorldShadows();
    }

    FarShadowMap* ShadowManager::getFarShadows()
    {
        return mShadowTechnique->getFarShadows();
    }

    FarShadowMap* ShadowManager::getGiSun()
    {
        return mShadowTechnique->getGiSun();
    }

    ShadowManager::~ShadowManager()
    {
        if (Stereo::getStereo())
            Stereo::Manager::instance().setShadowTechnique(nullptr);
    }

    Shader::ShaderManager::DefineMap ShadowManager::getShadowDefines(const Settings::ShadowsCategory& settings) const
    {
        if (!settings.mEnableShadows)
            return getShadowsDisabledDefines();

        Shader::ShaderManager::DefineMap definesWithShadows;

        definesWithShadows["shadows_enabled"] = "1";

        for (unsigned int i = 0; i < mShadowSettings->getNumShadowMapsPerLight(); ++i)
            definesWithShadows["shadow_texture_unit_list"] += std::to_string(i) + ",";
        // remove extra comma
        definesWithShadows["shadow_texture_unit_list"] = definesWithShadows["shadow_texture_unit_list"].substr(
            0, definesWithShadows["shadow_texture_unit_list"].length() - 1);

        definesWithShadows["useShadowDebugOverlay"] = settings.mEnableDebugOverlay ? "1" : "0";

        // switch this to reading settings if it's ever exposed to the user
        definesWithShadows["perspectiveShadowMaps"]
            = mShadowSettings->getShadowMapProjectionHint() == ShadowSettings::PERSPECTIVE_SHADOW_MAP ? "1" : "0";

        definesWithShadows["disableNormalOffsetShadows"] = settings.mNormalOffsetDistance == 0.0 ? "1" : "0";

        definesWithShadows["shadowNormalOffset"] = std::to_string(settings.mNormalOffsetDistance);

        definesWithShadows["limitShadowMapDistance"] = settings.mMaximumShadowMapDistance > 0 ? "1" : "0";

        const Settings::EffectiveShading shading = Settings::effectiveShading();
        const bool worldShadows = shading.mLocalWorldShadows;
        const bool localShadows = shading.mLocalActorShadows || shading.mLightFixtureShadows || worldShadows;
        definesWithShadows["localShadows"] = localShadows ? "1" : "0";
        definesWithShadows["localWorldShadows"] = worldShadows ? "1" : "0";
        const float strength = localShadows ? settings.mLocalShadowStrength.get() : 0.f;
        definesWithShadows["localShadowStrength"] = strength > 0.f ? "1" : "0";
        definesWithShadows["localShadowStrengthValue"] = std::to_string(strength);
        const int faceSize = settings.mLocalWorldShadowMapSize;
        definesWithShadows["localWorldFaceSize"] = std::to_string(faceSize);
        definesWithShadows["localWorldFaceTan"] = std::to_string(worldFaceTangent(faceSize));
        definesWithShadows["sunShadowSoftness"] = shading.mSunShadowSoftness > 0.f ? "1" : "0";
        const bool distant = shading.mDistantTerrainShadows && settings.mMaximumShadowMapDistance > 0;
        definesWithShadows["distantShadows"] = distant ? "1" : "0";
        definesWithShadows["farShadows"] = farShadows(settings, shading) ? "1" : "0";

        return definesWithShadows;
    }

    Shader::ShaderManager::DefineMap ShadowManager::getShadowsDisabledDefines()
    {
        Shader::ShaderManager::DefineMap definesWithoutShadows;

        definesWithoutShadows["shadows_enabled"] = "0";

        definesWithoutShadows["shadow_texture_unit_list"] = "";

        definesWithoutShadows["useShadowDebugOverlay"] = "0";

        definesWithoutShadows["perspectiveShadowMaps"] = "0";

        definesWithoutShadows["disableNormalOffsetShadows"] = "0";

        definesWithoutShadows["shadowNormalOffset"] = "0.0";

        definesWithoutShadows["limitShadowMapDistance"] = "0";

        definesWithoutShadows["localShadows"] = "0";

        definesWithoutShadows["localWorldShadows"] = "0";

        definesWithoutShadows["localShadowStrength"] = "0";
        definesWithoutShadows["localShadowStrengthValue"] = "0.0";

        definesWithoutShadows["localWorldFaceSize"] = "256";

        definesWithoutShadows["localWorldFaceTan"] = std::to_string(worldFaceTangent(256));

        definesWithoutShadows["sunShadowSoftness"] = "0";

        definesWithoutShadows["distantShadows"] = "0";
        definesWithoutShadows["farShadows"] = "0";

        return definesWithoutShadows;
    }

    void ShadowManager::enableIndoorMode(const Settings::ShadowsCategory& settings)
    {
        // Floors and walls stop the Vulkan interior sun.
        const LocalShadowManager* const local = getLocalShadows();
        mShadowTechnique->setSunBlockers(
            local != nullptr && Settings::effectiveShading().mSunBlockers ? local->getBlockerMask() : 0u);
        if (settings.mEnableIndoorShadows)
            mShadowSettings->setCastsShadowTraversalMask(mIndoorShadowCastingMask);
        else
            mShadowTechnique->disableShadows(true);
    }

    void ShadowManager::enableOutdoorMode()
    {
        mShadowTechnique->setSunBlockers(0u);
        if (mEnableShadows)
            mShadowTechnique->enableShadows();
        mShadowSettings->setCastsShadowTraversalMask(mOutdoorShadowCastingMask);
    }
}
