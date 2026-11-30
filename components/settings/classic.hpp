#ifndef OPENMW_COMPONENTS_SETTINGS_CLASSIC_H
#define OPENMW_COMPONENTS_SETTINGS_CLASSIC_H

namespace Settings
{
    struct Values;

    /// Groups with upgrades off; OpenGL ignores the switches.
    struct ClassicGroups
    {
        bool mWater = false;
        bool mWeather = false;
        bool mLighting = false;
        bool mShadows = false;
        bool mParticles = false;
    };

    ClassicGroups classicGroups(const Values& values, bool vulkan);

    ClassicGroups classicGroups();
}

#endif
