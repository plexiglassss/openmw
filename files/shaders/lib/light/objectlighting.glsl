#ifndef OPENMW_OBJECT_LIGHTING_GLSL
#define OPENMW_OBJECT_LIGHTING_GLSL

#include "lib/light/locationrenderingprofile.glsl"

// Omit per-pixel lighting only when no reachable material or profile can
// select it. A global force-PPL change already rebuilds shader definitions.
#if @forcePPL || @profileMayForcePPL || @normalMap || @specularMap || @fallbackNormalMap || @fallbackSpecularMap
#define HAS_PIXEL_LIGHTING 1
#else
#define HAS_PIXEL_LIGHTING 0
#endif
#define HAS_VERTEX_LIGHTING 1

bool useOrdinaryNormalMap()
{
#if @normalMap
    if (@autoNormalMap == 0)
        return true;
    return useLocationProfileAutomaticNormalMaps();
#else
    return false;
#endif
}

bool useFallbackNormalMap()
{
#if @fallbackNormalMap && @normalMap
    return @autoNormalMap != 0 && !useLocationProfileAutomaticNormalMaps();
#else
    return false;
#endif
}

bool useOrdinarySpecularMap()
{
#if @specularMap
    if (@autoSpecularMap == 0)
        return true;
    return useLocationProfileAutomaticSpecularMaps();
#else
    return false;
#endif
}

bool useFallbackSpecularMap()
{
#if @fallbackSpecularMap && @specularMap
    return @autoSpecularMap != 0 && !useLocationProfileAutomaticSpecularMaps();
#else
    return false;
#endif
}

bool useObjectPerPixelLighting()
{
#if HAS_PIXEL_LIGHTING
    return useLocationProfileForcePerPixelLighting() || useOrdinaryNormalMap() || useFallbackNormalMap()
        || useOrdinarySpecularMap() || useFallbackSpecularMap();
#else
    return false;
#endif
}

bool useObjectNormalMap()
{
    return useOrdinaryNormalMap() || useFallbackNormalMap();
}

bool useObjectSpecularMap()
{
    return useOrdinarySpecularMap() || useFallbackSpecularMap();
}

#endif
