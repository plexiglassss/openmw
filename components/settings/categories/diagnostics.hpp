#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_DIAGNOSTICS_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_DIAGNOSTICS_H

#include <components/settings/sanitizerimpl.hpp>
#include <components/settings/settingvalue.hpp>

#include <string>

namespace Settings
{
    struct DiagnosticsCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<std::string> mCaptureDirectory{ mIndex, "Diagnostics", "capture directory" };
        SettingValue<int> mTraceSeconds{ mIndex, "Diagnostics", "trace seconds", makeClampSanitizerInt(3, 60) };
        SettingValue<bool> mWatermarkOnCapture{ mIndex, "Diagnostics", "watermark on capture" };
        SettingValue<bool> mTraceVideo{ mIndex, "Diagnostics", "trace video" };
    };
}

#endif
