#include "classic.hpp"

#include <components/diagnostics/identity.hpp>

#include "values.hpp"

namespace Settings
{
    ClassicGroups classicGroups(const Values& values, bool vulkan)
    {
        if (!vulkan)
            return {};
        // A group without its upgrades draws classic.
        return ClassicGroups{
            .mWater = !values.mWater.mUpgrades,
            .mWeather = !values.mWeather.mUpgrades,
            .mLighting = !values.mShaders.mLightingUpgrades,
            .mShadows = !values.mShadows.mUpgrades,
            .mParticles = !values.mShaders.mParticleUpgrades,
        };
    }

    ClassicGroups classicGroups()
    {
        return classicGroups(values(), Diagnostics::runtime().mRendererEntry != "opengl");
    }
}
