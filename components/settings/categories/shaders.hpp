#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADERS_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADERS_H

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
    struct ShadersCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mLightingUpgrades{ mIndex, "Shaders", "lighting upgrades" };
        SettingValue<bool> mParticleUpgrades{ mIndex, "Shaders", "particle upgrades" };
        SettingValue<bool> mForcePerPixelLighting{ mIndex, "Shaders", "force per pixel lighting" };
        SettingValue<bool> mClampLighting{ mIndex, "Shaders", "clamp lighting" };
        SettingValue<bool> mLocationRenderingProfiles{ mIndex, "Shaders", "location rendering profiles" };
        SettingValue<bool> mParticlePointLighting{ mIndex, "Shaders", "particle point lighting" };
        SettingValue<bool> mAutoUseObjectNormalMaps{ mIndex, "Shaders", "auto use object normal maps" };
        SettingValue<bool> mAutoUseObjectSpecularMaps{ mIndex, "Shaders", "auto use object specular maps" };
        SettingValue<bool> mAutoUseTerrainNormalMaps{ mIndex, "Shaders", "auto use terrain normal maps" };
        SettingValue<bool> mAutoUseTerrainSpecularMaps{ mIndex, "Shaders", "auto use terrain specular maps" };
        SettingValue<std::string> mNormalMapPattern{ mIndex, "Shaders", "normal map pattern" };
        SettingValue<std::string> mNormalHeightMapPattern{ mIndex, "Shaders", "normal height map pattern" };
        SettingValue<std::string> mSpecularMapPattern{ mIndex, "Shaders", "specular map pattern" };
        SettingValue<std::string> mTerrainSpecularMapPattern{ mIndex, "Shaders", "terrain specular map pattern" };
        SettingValue<bool> mApplyLightingToEnvironmentMaps{ mIndex, "Shaders", "apply lighting to environment maps" };
        SettingValue<bool> mClusteredLighting{ mIndex, "Shaders", "clustered lighting" };
        SettingValue<bool> mAmbientOcclusion{ mIndex, "Shaders", "ambient occlusion" };
        SettingValue<float> mAmbientOcclusionStrength{ mIndex, "Shaders", "ambient occlusion strength",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mActorContactOcclusion{ mIndex, "Shaders", "actor contact occlusion" };
        SettingValue<int> mUpgradeResolutionDivisor{ mIndex, "Shaders", "upgrade resolution divisor",
            makeClampSanitizerInt(1, 4) };
        SettingValue<bool> mSpecularAntialiasing{ mIndex, "Shaders", "specular antialiasing" };
        SettingValue<float> mSkyLight{ mIndex, "Shaders", "sky light", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mBacklitFoliage{ mIndex, "Shaders", "backlit foliage", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mSkyVisibility{ mIndex, "Shaders", "sky visibility", makeClampSanitizerFloat(0, 2) };
        SettingValue<bool> mClassicFalloff{ mIndex, "Shaders", "classic falloff" };
        SettingValue<bool> mPhysicalFalloff{ mIndex, "Shaders", "physical falloff" };
        SettingValue<float> mPhysicalFalloffCap{ mIndex, "Shaders", "physical falloff cap",
            makeClampSanitizerFloat(1, 8) };
        SettingValue<bool> mFaceNormalCorrection{ mIndex, "Shaders", "face normal correction" };
        SettingValue<float> mSurfaceRelief{ mIndex, "Shaders", "surface relief", makeClampSanitizerFloat(0, 4) };
        SettingValue<float> mIndirectLight{ mIndex, "Shaders", "indirect light", makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mMatchSunlightToSun{ mIndex, "Shaders", "match sunlight to sun" };
        SettingValue<float> mLightRadiusMultiplier{ mIndex, "Shaders", "light radius multiplier",
            makeClampSanitizerFloat(1, 100) };
        SettingValue<float> mCarriedLightReachMultiplier{ mIndex, "Shaders", "carried light reach multiplier",
            makeClampSanitizerFloat(1, 8) };
        SettingValue<float> mMaximumLightDistance{ mIndex, "Shaders", "maximum light distance",
            makeMaxSanitizerFloat(0) };
        SettingValue<float> mLightFadeStart{ mIndex, "Shaders", "light fade start", makeClampSanitizerFloat(0, 1) };
        SettingValue<int> mMaxLights{ mIndex, "Shaders", "max lights", makeClampSanitizerInt(2, 64) };
        SettingValue<float> mMinimumInteriorBrightness{ mIndex, "Shaders", "minimum interior brightness",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mInteriorFill{ mIndex, "Shaders", "interior fill", makeClampSanitizerFloat(0, 2) };
        SettingValue<bool> mAntialiasAlphaTest{ mIndex, "Shaders", "antialias alpha test" };
        SettingValue<bool> mAdjustCoverageForAlphaTest{ mIndex, "Shaders", "adjust coverage for alpha test" };
        SettingValue<bool> mSoftParticles{ mIndex, "Shaders", "soft particles" };
        SettingValue<bool> mWeatherParticleOcclusion{ mIndex, "Shaders", "weather particle occlusion" };
        SettingValue<float> mWeatherParticleOcclusionSmallFeatureCullingPixelSize{ mIndex, "Shaders",
            "weather particle occlusion small feature culling pixel size" };
    };
}

#endif
