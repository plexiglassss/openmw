#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADOWS_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADOWS_H

#include <components/settings/sanitizerimpl.hpp>
#include <components/settings/settingvalue.hpp>

#include <osg/Math>
#include <osg/Vec2f>
#include <osg/Vec3f>

#include <cstdint>
#include <string>
#include <string_view>

namespace Settings
{
    struct ShadowsCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mUpgrades{ mIndex, "Shadows", "upgrades" };
        SettingValue<float> mCloudShadows{ mIndex, "Shadows", "cloud shadows", makeClampSanitizerFloat(0, 2) };

        SettingValue<bool> mEnableShadows{ mIndex, "Shadows", "enable shadows" };
        SettingValue<int> mNumberOfShadowMaps{ mIndex, "Shadows", "number of shadow maps",
            makeClampSanitizerInt(1, 8) };
        SettingValue<float> mMaximumShadowMapDistance{ mIndex, "Shadows", "maximum shadow map distance" };
        SettingValue<float> mShadowFadeStart{ mIndex, "Shadows", "shadow fade start", makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mSplitPointUniformLogarithmicRatio{ mIndex, "Shadows",
            "split point uniform logarithmic ratio", makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mSplitPointBias{ mIndex, "Shadows", "split point bias" };
        SettingValue<bool> mEnableDebugHud{ mIndex, "Shadows", "enable debug hud" };
        SettingValue<bool> mEnableDebugOverlay{ mIndex, "Shadows", "enable debug overlay" };
        SettingValue<std::string> mComputeSceneBounds{ mIndex, "Shadows", "compute scene bounds",
            makeEnumSanitizerString({ "primitives", "bounds", "none" }) };
        SettingValue<int> mShadowMapResolution{ mIndex, "Shadows", "shadow map resolution" };
        SettingValue<float> mMinimumLispsmNearFarRatio{ mIndex, "Shadows", "minimum lispsm near far ratio",
            makeMaxStrictSanitizerFloat(0) };
        SettingValue<float> mPolygonOffsetFactor{ mIndex, "Shadows", "polygon offset factor" };
        SettingValue<float> mPolygonOffsetUnits{ mIndex, "Shadows", "polygon offset units" };
        SettingValue<float> mNormalOffsetDistance{ mIndex, "Shadows", "normal offset distance" };
        SettingValue<bool> mUseFrontFaceCulling{ mIndex, "Shadows", "use front face culling" };
        SettingValue<bool> mActorShadows{ mIndex, "Shadows", "actor shadows" };
        SettingValue<bool> mPlayerShadows{ mIndex, "Shadows", "player shadows" };
        SettingValue<bool> mTerrainShadows{ mIndex, "Shadows", "terrain shadows" };
        SettingValue<bool> mObjectShadows{ mIndex, "Shadows", "object shadows" };
        SettingValue<bool> mEnableIndoorShadows{ mIndex, "Shadows", "enable indoor shadows" };
        SettingValue<bool> mLocalActorShadows{ mIndex, "Shadows", "local actor shadows" };
        SettingValue<bool> mNightActorShadows{ mIndex, "Shadows", "night actor shadows" };
        SettingValue<int> mIndoorShadowCasters{ mIndex, "Shadows", "indoor shadow casters",
            makeClampSanitizerInt(1, 8) };
        SettingValue<int> mIndoorShadowMapSize{ mIndex, "Shadows", "indoor shadow map size",
            makeEnumSanitizerInt({ 128, 256, 512, 1024 }) };
        SettingValue<int> mIndoorShadowLights{ mIndex, "Shadows", "indoor shadow lights per actor",
            makeClampSanitizerInt(1, 2) };
        SettingValue<float> mIndoorShadowReach{ mIndex, "Shadows", "indoor shadow reach",
            makeClampSanitizerFloat(1.f, 4096.f) };
        SettingValue<float> mIndoorShadowFloorMargin{ mIndex, "Shadows", "indoor shadow floor margin",
            makeClampSanitizerFloat(0.f, 256.f) };
        SettingValue<bool> mIndoorShadowOccluderLayers{ mIndex, "Shadows", "indoor shadow occluder layers" };
        SettingValue<bool> mIndoorShadowExtendedReach{ mIndex, "Shadows", "indoor shadow extended reach" };
        SettingValue<float> mIndoorShadowReachMultiplier{ mIndex, "Shadows", "indoor shadow reach multiplier",
            makeClampSanitizerFloat(0.f, 8.f) };
        SettingValue<float> mLocalShadowSourceRadius{ mIndex, "Shadows", "local shadow source radius",
            makeMaxSanitizerFloat(0.f) };
        SettingValue<float> mCarriedLightShadowSourceRadius{ mIndex, "Shadows", "carried light shadow source radius",
            makeMaxSanitizerFloat(0.f) };
        SettingValue<bool> mLightFixtureShadows{ mIndex, "Shadows", "light fixture shadows" };
        SettingValue<float> mLocalShadowStrength{ mIndex, "Shadows", "local shadow strength",
            makeClampSanitizerFloat(0.f, 1.f) };
        SettingValue<float> mSunShadowSoftness{ mIndex, "Shadows", "sun shadow softness",
            makeClampSanitizerFloat(0.f, 4.f) };
        SettingValue<float> mSunShadowWeather{ mIndex, "Shadows", "sun shadow weather",
            makeClampSanitizerFloat(0.f, 2.f) };
        SettingValue<bool> mGroundcoverShadows{ mIndex, "Shadows", "groundcover shadows" };
        SettingValue<bool> mLocalWorldShadows{ mIndex, "Shadows", "local world shadows" };
        SettingValue<int> mLocalWorldShadowLights{ mIndex, "Shadows", "local world shadow lights",
            makeClampSanitizerInt(-1, 63) };
        SettingValue<int> mLocalWorldShadowMapSize{ mIndex, "Shadows", "local world shadow map size",
            makeEnumSanitizerInt({ 128, 256, 512, 1024 }) };
        SettingValue<int> mLocalWorldShadowMovingRate{ mIndex, "Shadows", "local world shadow moving rate",
            makeClampSanitizerInt(0, 60) };
        SettingValue<bool> mDistantTerrainShadows{ mIndex, "Shadows", "distant terrain shadows" };
        SettingValue<std::string> mDistantTerrainShadowQuality{ mIndex, "Shadows", "distant terrain shadow quality",
            makeEnumSanitizerString({ "auto", "low", "high" }) };
        SettingValue<bool> mDistantObjectShadows{ mIndex, "Shadows", "distant object shadows" };
    };
}

#endif
