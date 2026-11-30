#ifndef LIB_CORE_LAYER_LIGHT
#define LIB_CORE_LAYER_LIGHT

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
#include "lib/core/scene.glsl"
#include "lib/light/fogvolume.glsl"

// Sun and sky shares this frame, per main view cell.
layout(set = 0, binding = 57) uniform sampler3D layerLightVolume;

// Fog volume slices to its reach; the rest reach far.
const float LAYER_NEAR_SLICES = 64.0;

/// gpuscene_layerlight.comp's slice boundary at a view depth.
float layerSliceAt(float depth, float slices)
{
    float start = fogVolumeNear(near);
    float reach = fogVolumeFar(fog.end, start);
    if (depth <= reach)
        return fogSliceAt(depth, LAYER_NEAR_SLICES, start, reach);
    return LAYER_NEAR_SLICES + fogSliceAt(depth, slices - LAYER_NEAR_SLICES, reach, max(far, 2.0 * reach));
}

/// The cell shares at a point; without a volume, lit.
vec2 layerLightAt(vec3 viewPos)
{
    float slices = float(textureSize(layerLightVolume, 0).z);
    float at = layerSliceAt(-viewPos.z, slices);
    // Half a slice toward the eye keeps walls behind out.
    vec4 held = texture(layerLightVolume, vec3(gl_FragCoord.xy / screenRes, max(at - 0.5, 0.0) / slices));
    // The placeholder's negative alpha marks no volume.
    return held.a >= 0.0 ? held.rg : vec2(1.0);
}

#if @skyLight || @skyVisibility
/// weatherAmbient with the sky share the volume holds.
vec3 layerSkyAmbient(vec3 viewNormal, float visible)
{
    vec3 share = vec3(1.0);
#if @skyLight
    float up = dot(viewNormal, mat3(osg_ViewMatrix) * vec3(0.0, 0.0, 1.0));
    share = max(vec3(1.0) + weather.skyLight.rgb * up, vec3(0.0));
#endif
    return share * visible;
}
#endif
#endif

#endif
