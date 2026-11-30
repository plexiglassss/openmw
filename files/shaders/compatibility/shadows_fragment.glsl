#define SHADOWS @shadows_enabled
#include "lib/core/passinputs.glsl"

#if SHADOWS
#if __VERSION__ < 450
    uniform float maximumShadowMapDistance;
    uniform float shadowFadeStart;
#else
#include "lib/light/shadowparams.glsl"
#endif
#if __VERSION__ >= 450
    osg_Varying(vec3, shadowOffsetPos)
#endif
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        osg_Sampler2DShadow(shadowTexture@shadow_texture_unit_index, OSG_PASS_SHADOW@shadow_texture_unit_index)
#if __VERSION__ >= 450
#define shadowSpaceCoords@shadow_texture_unit_index (shadowSpaceMatrices[@shadow_texture_unit_index] * vec4(shadowOffsetPos, 1.0))
#else
        osg_Varying(vec4, shadowSpaceCoords@shadow_texture_unit_index)
#endif

#if @perspectiveShadowMaps
#if __VERSION__ >= 450 && defined(SHADOW_REGION_FROM_VIEW)
        // Linear in passViewPos, so interpolation commutes.
#define shadowRegionCoords@shadow_texture_unit_index (validRegionMatrices[@shadow_texture_unit_index] * vec4(passViewPos, 1.0))
#else
        osg_Varying(vec4, shadowRegionCoords@shadow_texture_unit_index)
#endif
#endif
    @endforeach
#if __VERSION__ >= 450
#include "lib/light/sunblockers.glsl"
#include "lib/light/sunsoft.glsl"
#include "lib/light/distantshadows.glsl"

// Sun shadow share a blocker behind the caster removes.
float sunBehindBlocker(sampler2D blockers, vec4 coords, mat4 space)
{
    vec3 c = coords.xyz / coords.w;
    // Shadow depth one world unit along the light spans.
    vec3 axis = vec3(space[0].w, space[1].w, space[2].w);
    float perZ = length(vec3(space[0].z, space[1].z, space[2].z) - c.z * axis) / coords.w;
    return sunBlockedShare(blockers, c.xy, c.z, perZ);
}
#endif
#endif // SHADOWS

#if __VERSION__ >= 450 && @shadowTermView
#if SHADOWS && !@sunShadowSoftness
layout(set = 0, binding = 37) uniform sampler2D sunCascadeDepth[3];
#endif
// Cascade, reference and stored depth of the first lookup.
vec4 gShadowTerm = vec4(-1.0);
#endif

float unshadowedLightRatio(float distance, bool contributes)
{
    float shadowing = 1.0;
#if SHADOWS
#if __VERSION__ >= 450 && @sunShadowSoftness
    // Slopes while every pixel of the quad still runs.
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        vec4 shadowAcross@shadow_texture_unit_index = dFdx(shadowSpaceCoords@shadow_texture_unit_index);
        vec4 shadowDown@shadow_texture_unit_index = dFdy(shadowSpaceCoords@shadow_texture_unit_index);
    @endforeach
    // A hidden sun leaves nothing to sample.
    if (weather.sunSoft.z >= 1.0)
        return shadowing;
#endif
    if (!contributes)
        return shadowing;
#if __VERSION__ >= 450 && !@sunShadowSoftness && !@shadowTermView
    // Cleared cascades pass every comparison.
    if (!sunCasters)
        return shadowing;
#endif
#if @limitShadowMapDistance
    float fade = clamp((distance - shadowFadeStart) / (maximumShadowMapDistance - shadowFadeStart), 0.0, 1.0);
    if (fade == 1.0)
        return shadowing;
#endif
    bool doneShadows = false;
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        if (!doneShadows)
        {
            vec3 shadowXYZ = shadowSpaceCoords@shadow_texture_unit_index.xyz / shadowSpaceCoords@shadow_texture_unit_index.w;
#if @perspectiveShadowMaps
            vec3 shadowRegionXYZ = shadowRegionCoords@shadow_texture_unit_index.xyz / shadowRegionCoords@shadow_texture_unit_index.w;
#endif
            if (all(lessThan(shadowXYZ.xy, vec2(1.0, 1.0))) && all(greaterThan(shadowXYZ.xy, vec2(0.0, 0.0))))
            {
                bool clipped = false;
#if __VERSION__ >= 450
#if @shadowTermView
                if (gShadowTerm.x < 0.0)
                    gShadowTerm = vec4(float(@shadow_texture_unit_index), min(shadowXYZ.z, 1.0), textureLod(sunCascadeDepth[@shadow_texture_unit_index], shadowXYZ.xy, 0.0).r, 0.0);
#endif
#if @sunShadowSoftness
                float term = sunSoftRatio(shadowTexture@shadow_texture_unit_index, sunCascadeDepth[@shadow_texture_unit_index], sunCascadeBlockers[@shadow_texture_unit_index], shadowSpaceCoords@shadow_texture_unit_index, shadowSpaceMatrices[@shadow_texture_unit_index], shadowAcross@shadow_texture_unit_index, shadowDown@shadow_texture_unit_index);
#else
                // Float depth skips the reference clamp OpenGL applies.
                float term = textureLod(shadowTexture@shadow_texture_unit_index, vec3(shadowXYZ.xy, min(shadowXYZ.z, 1.0)), 0.0);
#endif
                // Indoor casters need complete blocker coverage.
                if (sunBlockerMargin > 0.0 && term < 1.0)
                {
                    clipped = shadowXYZ.z >= 1.0
                        || textureLod(shadowTexture@shadow_texture_unit_index, vec3(shadowXYZ.xy, 0.00002), 0.0) < 1.0;
                    term = clipped ? 1.0 : mix(term, 1.0, sunBehindBlocker(sunCascadeBlockers[@shadow_texture_unit_index], shadowSpaceCoords@shadow_texture_unit_index, shadowSpaceMatrices[@shadow_texture_unit_index]));
                }
                shadowing = min(term, shadowing);
#else
                shadowing = min(shadow2DProj(shadowTexture@shadow_texture_unit_index, shadowSpaceCoords@shadow_texture_unit_index).r, shadowing);
#endif

                doneShadows = !clipped && all(lessThan(shadowXYZ, vec3(0.95, 0.95, 1.0))) && all(greaterThan(shadowXYZ, vec3(0.05, 0.05, 0.0)));
#if @perspectiveShadowMaps
                doneShadows = doneShadows && all(lessThan(shadowRegionXYZ, vec3(1.0, 1.0, 1.0))) && all(greaterThan(shadowRegionXYZ.xy, vec2(-1.0, -1.0)));
#endif
            }
        }
    @endforeach
#if __VERSION__ >= 450 && @sunShadowSoftness
    // The weather hides the sun's disc.
    shadowing = mix(shadowing, 1.0, weather.sunSoft.z);
#endif
#if @limitShadowMapDistance
    shadowing = mix(shadowing, 1.0, fade);
#endif
#endif // SHADOWS
    return shadowing;
}

#if __VERSION__ >= 450 && @shadowTermView
// Red: sun term; green: cascade; blue: depth margin.
vec4 shadowTermColour(float shadowing)
{
    if (gShadowTerm.x < 0.0)
        return vec4(shadowing, 0.0, 0.5, 1.0);
    // Stored minus reference, log scaled over 2^-30 to one.
    float margin = gShadowTerm.z - gShadowTerm.y;
    float scale = clamp((log2(abs(margin) + 1e-9) + 30.0) / 30.0, 0.0, 1.0);
    return vec4(shadowing, 0.25 * (gShadowTerm.x + 1.0), 0.5 + 0.5 * sign(margin) * scale, 1.0);
}
#endif

float unshadowedLightRatio(float distance)
{
    return unshadowedLightRatio(distance, true);
}

void applyShadowDebugOverlay()
{
#if SHADOWS && @useShadowDebugOverlay
    bool doneOverlay = false;
    float colourIndex = 0.0;
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        if (!doneOverlay)
        {
            vec3 shadowXYZ = shadowSpaceCoords@shadow_texture_unit_index.xyz / shadowSpaceCoords@shadow_texture_unit_index.w;
#if @perspectiveShadowMaps
            vec3 shadowRegionXYZ = shadowRegionCoords@shadow_texture_unit_index.xyz / shadowRegionCoords@shadow_texture_unit_index.w;
#endif
            if (all(lessThan(shadowXYZ.xy, vec2(1.0, 1.0))) && all(greaterThan(shadowXYZ.xy, vec2(0.0, 0.0))))
            {
                colourIndex = mod(@shadow_texture_unit_index.0, 3.0);
                if (colourIndex < 1.0)
                    osg_FragColor.x += 0.1;
                else if (colourIndex < 2.0)
                    osg_FragColor.y += 0.1;
                else
                    osg_FragColor.z += 0.1;

                doneOverlay = all(lessThan(shadowXYZ, vec3(0.95, 0.95, 1.0))) && all(greaterThan(shadowXYZ, vec3(0.05, 0.05, 0.0)));
#if @perspectiveShadowMaps
                doneOverlay = doneOverlay && all(lessThan(shadowRegionXYZ.xyz, vec3(1.0, 1.0, 1.0))) && all(greaterThan(shadowRegionXYZ.xy, vec2(-1.0, -1.0)));
#endif
            }
        }
    @endforeach
#endif // SHADOWS
}
