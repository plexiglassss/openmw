#ifndef OPENMW_LOCATION_RENDERING_PROFILE_GLSL
#define OPENMW_LOCATION_RENDERING_PROFILE_GLSL

// The shared location-rendering.yaml selects these temporary scene values.
// The user's saved global shader settings remain unchanged.
#if __VERSION__ >= 450
#include "lib/core/scene.glsl"
#define locationRenderingProfileActive ((locationProfileFlags & 1u) != 0u)
#define locationProfileClampLighting ((locationProfileFlags & 2u) != 0u)
#define locationProfileForcePerPixelLighting ((locationProfileFlags & 4u) != 0u)
#define locationProfileAutoUseObjectNormalMaps ((locationProfileFlags & 8u) != 0u)
#define locationProfileAutoUseObjectSpecularMaps ((locationProfileFlags & 16u) != 0u)
#define ordinaryAutoUseObjectNormalMaps ((locationProfileFlags & 32u) != 0u)
#define ordinaryAutoUseObjectSpecularMaps ((locationProfileFlags & 64u) != 0u)
#else
uniform bool locationRenderingProfileActive;
uniform bool locationProfileClampLighting;
uniform bool locationProfileForcePerPixelLighting;
uniform bool locationProfileAutoUseObjectNormalMaps;
uniform bool locationProfileAutoUseObjectSpecularMaps;
uniform bool ordinaryAutoUseObjectNormalMaps;
uniform bool ordinaryAutoUseObjectSpecularMaps;
#endif

// A material may opt out locally when retaining its explicit fallback map would
// exceed the available texture-unit limit. Other materials remain profiled.
#define LOCATION_RENDERING_PROFILE (locationRenderingProfileActive && @locationProfileAvailable != 0)

bool useLocationProfileClampLighting()
{
    return LOCATION_RENDERING_PROFILE ? locationProfileClampLighting : @clamp != 0;
}

bool useLocationProfileForcePerPixelLighting()
{
    return LOCATION_RENDERING_PROFILE ? locationProfileForcePerPixelLighting : @forcePPL != 0;
}

bool useLocationProfileAutomaticNormalMaps()
{
    return LOCATION_RENDERING_PROFILE ? locationProfileAutoUseObjectNormalMaps
                                      : ordinaryAutoUseObjectNormalMaps;
}

bool useLocationProfileAutomaticSpecularMaps()
{
    return LOCATION_RENDERING_PROFILE ? locationProfileAutoUseObjectSpecularMaps
                                      : ordinaryAutoUseObjectSpecularMaps;
}

#endif
