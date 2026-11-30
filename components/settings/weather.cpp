#include "weather.hpp"

#include <components/diagnostics/identity.hpp>

#include "classic.hpp"
#include "values.hpp"

namespace Settings
{
    EffectiveWeather effectiveWeather(const Values& values, bool vulkan)
    {
        EffectiveWeather result;
        const ClassicGroups classic = classicGroups(values, vulkan);
        const auto& water = values.mWater;
        if (!classic.mWater)
        {
            result.mShaderWater = water.mShader;
            result.mRefraction = result.mShaderWater && water.mRefraction;
            result.mSunlightScattering = result.mShaderWater && water.mSunlightScattering;
            result.mWobblyShores = result.mShaderWater && water.mWobblyShores;
            result.mRainRippleDetail = water.mRainRippleDetail;
            if (vulkan)
                result.mCaustics = water.mCaustics;
        }
        result.mClassic = classic.mWeather;
        if (!vulkan || classic.mWeather)
            return result;
        const auto& fog = values.mFog;
        const auto& shaders = values.mShaders;
        const auto& weather = values.mWeather;
        result.mParticleFades = true;
        result.mAerialPerspective = fog.mAerialPerspective;
        result.mAerialStrength = result.mAerialPerspective ? fog.mAerialPerspectiveStrength.get() : 0.f;
        result.mVolumetricFog = result.mAerialPerspective && fog.mVolumetricFog;
        if (result.mVolumetricFog)
        {
            result.mFogGlowRadius = fog.mVolumetricFogGlowRadius;
            result.mFogHeight = fog.mVolumetricFogHeight;
            result.mFogWisps = fog.mVolumetricFogWisps;
            result.mFogSkyLight = fog.mVolumetricFogSkyLight;
            result.mFogStorms = fog.mVolumetricFogStorms;
        }
        result.mCloudShadows = values.mShadows.mCloudShadows;
        result.mSkyLight = shaders.mSkyLight;
        result.mBacklitFoliage = shaders.mBacklitFoliage;
        result.mSkyVisibility = shaders.mSkyVisibility;
        result.mRainbow = weather.mRainbow;
        result.mLightningStrength = weather.mLightningStrength;
        result.mSurfaceWeather = weather.mSurfaceWeather;
        result.mPuddleReflections = result.mSurfaceWeather > 0.f && weather.mPuddleReflections.get() == "screen";
        result.mSunShadowWeather = values.mShadows.mSunShadowWeather;
        result.mUnderwaterShafts = result.mVolumetricFog ? water.mUnderwaterShafts.get() : 0.f;
        return result;
    }

    EffectiveWeather effectiveWeather()
    {
        return effectiveWeather(values(), Diagnostics::runtime().mRendererEntry != "opengl");
    }
}
