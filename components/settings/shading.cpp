#include "shading.hpp"

#include <algorithm>
#include <bit>

#include <components/diagnostics/identity.hpp>

#include "classic.hpp"
#include "values.hpp"

namespace Settings
{
    EffectiveShading effectiveShading(const Values& values, bool vulkan)
    {
        EffectiveShading result;
        if (!vulkan)
            return result;
        const ClassicGroups classic = classicGroups(values, vulkan);
        const auto& shaders = values.mShaders;
        const auto& shadows = values.mShadows;
        // Classic keeps walls stopping the interior sun.
        result.mSunBlockers = shadows.mIndoorShadowOccluderLayers;
        result.mClassicParticles = classic.mParticles;
        if (!classic.mLighting)
        {
            result.mAmbientOcclusion = shaders.mAmbientOcclusion;
            result.mAmbientOcclusionStrength = result.mAmbientOcclusion ? shaders.mAmbientOcclusionStrength.get() : 0.f;
            result.mActorContactOcclusion = result.mAmbientOcclusion && shaders.mActorContactOcclusion;
            result.mSpecularAntialiasing = shaders.mSpecularAntialiasing;
            result.mPhysicalFalloff = shaders.mPhysicalFalloff;
            result.mFaceNormalCorrection = shaders.mFaceNormalCorrection;
            result.mSurfaceRelief = shaders.mSurfaceRelief;
            result.mIndirectLight = shaders.mIndirectLight;
            result.mInteriorFill = shaders.mInteriorFill;
            result.mVulkanLightReach = true;
            result.mCarriedLightReachMultiplier = shaders.mCarriedLightReachMultiplier;
            result.mToneMapping = values.mPostProcessing.mToneMapping;
        }
        if (!classic.mShadows)
        {
            result.mLocalActorShadows = shadows.mLocalActorShadows;
            result.mNightActorShadows = result.mLocalActorShadows && shadows.mNightActorShadows;
            result.mLightFixtureShadows = shadows.mLightFixtureShadows;
            result.mLocalWorldShadows = shadows.mLocalWorldShadows;
            result.mGroundcoverShadows = shadows.mGroundcoverShadows;
            result.mSunShadowSoftness = shadows.mSunShadowSoftness;
            result.mDistantTerrainShadows = shadows.mDistantTerrainShadows;
            result.mDistantObjectShadows = result.mDistantTerrainShadows && shadows.mDistantObjectShadows;
        }
        // A divisor of three takes the finer stop.
        result.mUpgradeDivisor = std::bit_floor(static_cast<std::uint32_t>(shaders.mUpgradeResolutionDivisor.get()));
        // Modern lighting and fog still read the cubes.
        const bool rooms = result.mIndirectLight > 0.f;
        const bool fog = !classic.mWeather && values.mFog.mAerialPerspective && values.mFog.mVolumetricFog;
        result.mWorldCubes = shadows.mLocalWorldShadows && (result.mLocalWorldShadows || rooms || fog);
        return result;
    }

    std::uint32_t upgradeExtent(std::uint32_t native, std::uint32_t own, std::uint32_t divisor)
    {
        return std::max(native / std::max(own, divisor), 1u);
    }

    EffectiveShading effectiveShading()
    {
        return effectiveShading(values(), Diagnostics::runtime().mRendererEntry != "opengl");
    }

    EffectiveShading vulkanShading()
    {
        return effectiveShading(values(), true);
    }
}
