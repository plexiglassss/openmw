#ifndef OPENMW_OBJECT_LIGHTING_GLSL
#define OPENMW_OBJECT_LIGHTING_GLSL

#include "lib/light/locationrenderingprofile.glsl"

// A profile may independently turn forced per-pixel lighting on or off at
// runtime, so both paths are present in a profile-capable object program.
#if __VERSION__ >= 450 || @gpuInstanced || @gpuMaterial
#define HAS_PIXEL_LIGHTING (!@particle || @forcePPL)
#define HAS_VERTEX_LIGHTING (!@particle || !@forcePPL)
bool hasMap(int map);
#else
#define HAS_PIXEL_LIGHTING 1
#define HAS_VERTEX_LIGHTING 1
#endif

bool useOrdinaryNormalMap()
{
#if @normalMap
#if __VERSION__ >= 450 || @gpuMaterial
    if (!hasMap(@normalMapIndex))
        return false;
#endif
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
#if __VERSION__ >= 450 || @gpuMaterial
    if (!hasMap(@fallbackNormalMapIndex))
        return false;
#endif
    return @autoNormalMap != 0 && !useLocationProfileAutomaticNormalMaps();
#else
    return false;
#endif
}

bool useOrdinarySpecularMap()
{
#if @specularMap
#if __VERSION__ >= 450 || @gpuMaterial
    if (!hasMap(@specularMapIndex))
        return false;
#endif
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
#if __VERSION__ >= 450 || @gpuMaterial
    if (!hasMap(@fallbackSpecularMapIndex))
        return false;
#endif
    return @autoSpecularMap != 0 && !useLocationProfileAutomaticSpecularMaps();
#else
    return false;
#endif
}

bool useObjectPerPixelLighting()
{
#if (__VERSION__ >= 450 || @gpuInstanced || @gpuMaterial) && @particle
    return @forcePPL != 0;
#else
    return useLocationProfileForcePerPixelLighting() || useOrdinaryNormalMap() || useFallbackNormalMap()
        || useOrdinarySpecularMap() || useFallbackSpecularMap();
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
