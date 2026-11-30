#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_WEATHER_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_WEATHER_H

#include <components/settings/sanitizerimpl.hpp>
#include <components/settings/settingvalue.hpp>

#include <string>

namespace Settings
{
    struct WeatherCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mUpgrades{ mIndex, "Weather", "upgrades" };
        SettingValue<float> mRainbow{ mIndex, "Weather", "rainbow", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mLightningStrength{ mIndex, "Weather", "lightning strength",
            makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mSurfaceWeather{ mIndex, "Weather", "surface weather", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mSurfaceDryingTime{ mIndex, "Weather", "surface drying time",
            makeClampSanitizerFloat(10, 1440) };
        SettingValue<std::string> mPuddleReflections{ mIndex, "Weather", "puddle reflections",
            makeEnumSanitizerString({ "sky", "screen" }) };
    };
}

#endif
