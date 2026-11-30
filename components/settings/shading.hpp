#ifndef OPENMW_COMPONENTS_SETTINGS_SHADING_H
#define OPENMW_COMPONENTS_SETTINGS_SHADING_H

#include <cstdint>

namespace Settings
{
    struct Values;

    /// Vulkan's lighting and shadow upgrades; zero means OpenGL's look.
    struct EffectiveShading
    {
        /// Particles' hard-coded touches read it.
        bool mClassicParticles = false;
        bool mAmbientOcclusion = false;
        float mAmbientOcclusionStrength = 0;
        bool mActorContactOcclusion = false;
        bool mSpecularAntialiasing = false;
        bool mPhysicalFalloff = false;
        bool mFaceNormalCorrection = false;
        float mSurfaceRelief = 0;
        float mIndirectLight = 0;
        float mInteriorFill = 1;
        /// Vulkan's light reach rules instead of OpenGL's.
        bool mVulkanLightReach = false;
        float mCarriedLightReachMultiplier = 1;
        bool mLocalActorShadows = false;
        bool mNightActorShadows = false;
        bool mLightFixtureShadows = false;
        /// Surfaces sample the world cubes.
        bool mLocalWorldShadows = false;
        /// Room maps and fog glow read cubes classic surfaces skip.
        bool mWorldCubes = false;
        bool mSunBlockers = false;
        bool mGroundcoverShadows = false;
        float mSunShadowSoftness = 0;
        bool mDistantTerrainShadows = false;
        bool mDistantObjectShadows = false;
        bool mToneMapping = false;
        /// Screen upgrade passes divide the resolution by this.
        std::uint32_t mUpgradeDivisor = 1;
    };

    /// Pass size under the coarser of two divisors.
    std::uint32_t upgradeExtent(std::uint32_t native, std::uint32_t own, std::uint32_t divisor);

    EffectiveShading effectiveShading(const Values& values, bool vulkan);

    EffectiveShading effectiveShading();

    /// For Vulkan-only code; device tests leave the entry unset.
    EffectiveShading vulkanShading();
}

#endif
