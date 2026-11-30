#ifndef OPENMW_COMPONENTS_SETTINGS_WEATHER_H
#define OPENMW_COMPONENTS_SETTINGS_WEATHER_H

namespace Settings
{
    struct Values;

    struct EffectiveWeather
    {
        /// Vulkan with the weather group classic.
        bool mClassic = false;
        bool mAerialPerspective = false;
        bool mVolumetricFog = false;
        bool mShaderWater = false;
        bool mRefraction = false;
        bool mSunlightScattering = false;
        bool mWobblyShores = false;
        bool mParticleFades = false;
        bool mPuddleReflections = false;
        int mRainRippleDetail = 0;
        float mAerialStrength = 0;
        float mFogGlowRadius = 0;
        float mFogHeight = 0;
        float mFogWisps = 0;
        float mFogSkyLight = 0;
        float mFogStorms = 0;
        float mCloudShadows = 0;
        float mSkyLight = 0;
        float mBacklitFoliage = 0;
        float mSkyVisibility = 0;
        float mRainbow = 0;
        float mLightningStrength = 0;
        float mSurfaceWeather = 0;
        float mSunShadowWeather = 0;
        float mCaustics = 0;
        float mUnderwaterShafts = 0;
    };

    EffectiveWeather effectiveWeather(const Values& values, bool vulkan);

    EffectiveWeather effectiveWeather();
}

#endif
