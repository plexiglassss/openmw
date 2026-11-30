#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_POSTPROCESSING_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_POSTPROCESSING_H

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
    struct PostProcessingCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mEnabled{ mIndex, "Post Processing", "enabled" };
        SettingValue<std::vector<std::string>> mChain{ mIndex, "Post Processing", "chain" };
        SettingValue<float> mAutoExposureSpeed{ mIndex, "Post Processing", "auto exposure speed",
            makeMaxStrictSanitizerFloat(0.0001f) };
        SettingValue<bool> mTransparentPostpass{ mIndex, "Post Processing", "transparent postpass" };
        SettingValue<bool> mToneMapping{ mIndex, "Post Processing", "tone mapping" };
        SettingValue<float> mToneMappingExposure{ mIndex, "Post Processing", "tone mapping exposure",
            makeClampSanitizerFloat(0.1f, 10.f) };
        SettingValue<float> mToneMappingThreshold{ mIndex, "Post Processing", "tone mapping desaturation threshold",
            makeClampSanitizerFloat(0.f, 2.f) };
        SettingValue<float> mToneMappingRate{ mIndex, "Post Processing", "tone mapping desaturation rate",
            makeClampSanitizerFloat(0.f, 1.f) };
        SettingValue<float> mToneMappingWhitePoint{ mIndex, "Post Processing", "tone mapping white point",
            makeClampSanitizerFloat(1.f, 16.f) };
    };
}

#endif
