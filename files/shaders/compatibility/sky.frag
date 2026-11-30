#version @glslVersion
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"

#include "lib/sky/passes.glsl"

osg_ParamsBegin(SkyParams, 2, 24)
osg_Param(int, pass)
osg_Param(float, opacity)          // PASS_CLOUDS, PASS_ATMOSPHERE_NIGHT
osg_Param(vec4, moonBlend)         // PASS_MOON
osg_Param(vec4, atmosphereFade)    // PASS_MOON
osg_Param(vec4, diffuseColor)
osg_ParamsEnd
#if __VERSION__ < 450
osg_Sampler2D(maskMap, @maskMapUnit)      // PASS_MOON
#else
#if @gpuMaterial
vec4 sampleMaskMap(vec2 uv);
#else
osg_Sampler2D(maskMap, @maskMapUnit)
vec4 sampleMaskMap(vec2 uv)
{
    return texture(maskMap, uv);
}
#endif
#endif

#include "fog.glsl"
#if __VERSION__ >= 450
#include "lib/light/weather.glsl"
#endif

osg_Varying(vec2, diffuseMapUV)
osg_Varying(vec4, passColor)
#if __VERSION__ >= 450
osg_Varying(vec3, passViewPos)
#endif

#include "lib/core/material_fragment.h.glsl"

void paintAtmosphere(inout vec4 color)
{
    color = diffuseColor;
    color.a *= passColor.a;
}

void paintAtmosphereNight(inout vec4 color)
{
    color = sampleDiffuseMap(diffuseMapUV);
    color.a *= passColor.a * opacity;
}

void paintClouds(inout vec4 color)
{
    color = sampleDiffuseMap(diffuseMapUV);
    color.a *= passColor.a * opacity;
    color.xyz = clamp(color.xyz * diffuseColor.xyz, 0.0, 1.0);

    // ease transition between clear color and atmosphere/clouds
    color = mix(vec4(fog.color.xyz, color.a), color, passColor.a);
}

void paintMoon(inout vec4 color)
{
    vec4 phase = sampleDiffuseMap(diffuseMapUV);
#if __VERSION__ < 450
    vec4 mask = texture2D(maskMap, diffuseMapUV);
#else
    vec4 mask = sampleMaskMap(diffuseMapUV);
#endif

    // Morrowind does this in two passes

    // First pass: moon shadow, normal blending (src alpha, 1 - src alpha)
    // dst.rgb = mask.rgb * mask.a + dst.rgb * (1 - mask.a)
    // Second pass: moon phase, additive blending (src alpha, 1)
    // dst.rgb += phase.rgb * phase.a

    // The same is doable in a single pass through premultiplied alpha blending
    // color.rgb = mask.rgb * mask.a + phase.rgb * phase.a
    // color.a = mask.a
    // dst.rgb = color.rgb + dst.rgb * (1 - color.a)

    vec3 maskTinted = mask.rgb * atmosphereFade.rgb;
    float maskAlpha = mask.a * atmosphereFade.a;
    vec3 phaseTinted = phase.rgb * moonBlend.rgb;
    float phaseAlpha = phase.a * atmosphereFade.a;

    color.rgb = maskTinted * maskAlpha + phaseTinted * phaseAlpha;
    color.a = maskAlpha;
}

void paintSun(inout vec4 color)
{
    color = sampleDiffuseMap(diffuseMapUV);
#if __VERSION__ >= 450 && !@classicWeather
    // The halo takes the sunlight's hue; the core stays white.
    color.rgb *= mix(diffuseColor.rgb, vec3(1.0), pow(color.a, 4.0));
#endif
    color.a *= opacity;
}

void paintSunglare(inout vec4 color)
{
    color = diffuseColor;
}

void processSunflashQuery()
{
    const float threshold = 0.8;

    if (sampleDiffuseMap(diffuseMapUV).a <= threshold)
        discard;
}

#if __VERSION__ >= 450
#if @aerialPerspective && @volumetricFog && @fogGloom
// The sun's disc through storm dust: radius and edge, radians.
const float STORM_SUN_RADIUS = 0.035;
const float STORM_SUN_EDGE = 0.01;
// The most of the disc the dust lets through.
const float STORM_SUN_COVER = 0.6;

/// The sun's pale disc over the storm clouds.
void paintStormSun(inout vec4 color)
{
    if (fog.stormSun.w <= 0.0)
        return;
    vec2 ndc = vec2(gl_FragCoord.x / screenRes.x * 2.0 - 1.0, 1.0 - gl_FragCoord.y / screenRes.y * 2.0);
    vec3 ray = normalize(vec3((ndc.x + projectionMatrix[2][0]) / projectionMatrix[0][0],
        (ndc.y + projectionMatrix[2][1]) / projectionMatrix[1][1], -1.0));
    float angle = acos(clamp(dot(ray, normalize(mat3(osg_ViewMatrix) * fog.stormSun.xyz)), -1.0, 1.0));
    float cover = fog.stormSun.w * STORM_SUN_COVER
        * (1.0 - smoothstep(STORM_SUN_RADIUS - STORM_SUN_EDGE, STORM_SUN_RADIUS + STORM_SUN_EDGE, angle));
    color.rgb = mix(color.rgb, sun.diffuse.rgb, cover);
    color.a = max(color.a, cover);
}
#endif

// A white core; the colour lives in its glow.
const vec3 BOLT_CORE_COLOUR = vec3(1.0);
const vec3 BOLT_GLOW_COLOUR = vec3(0.55, 0.5, 1.0);
// The glow's share of the fog colour's hue.
const float BOLT_FOG_TINT = 0.75;
// Core and glow widths across a ribbon.
const float BOLT_CORE_WIDTH = 0.22;
const float BOLT_GLOW_WIDTH = 0.6;
// The core clips white; the glow stays below it.
const float BOLT_CORE_GAIN = 12.0;
const float BOLT_GLOW_GAIN = 1.6;
// The halo's Gaussian width within its quad, and gain.
const float BOLT_HALO_WIDTH = 0.4;
const float BOLT_HALO_GAIN = 0.2;
// The cloud flash's gain and reach around the top, radians.
const float CLOUD_FLASH_GAIN = 0.25;
const float CLOUD_FLASH_REACH = 0.35;

/// Violet, tinted by the storm air; mirrors Clockwork::boltGlowColour.
vec3 boltGlowColour()
{
    vec3 air = weather.boltTint.rgb;
    float peak = max(air.r, max(air.g, air.b));
    if (peak < 1e-3)
        return BOLT_GLOW_COLOUR;
    // The air's hue at full value, without its brightness.
    return mix(BOLT_GLOW_COLOUR, air / peak, BOLT_FOG_TINT);
}

/// The lightning channel, added over the sky.
void paintBolt()
{
    vec3 glowColour = boltGlowColour();
    vec3 colour;
    // Blue marks the halo's quads, green the forks.
    if (passColor.b > 0.5)
    {
        float halo = exp(-dot(diffuseMapUV, diffuseMapUV) / (BOLT_HALO_WIDTH * BOLT_HALO_WIDTH));
        colour = glowColour * (BOLT_HALO_GAIN * weather.boltSky.w * passColor.r * halo);
    }
    else
    {
        float level = passColor.r * mix(weather.boltSky.w, weather.flash.y, passColor.g);
        float across = diffuseMapUV.x;
        float core = exp(-across * across / (BOLT_CORE_WIDTH * BOLT_CORE_WIDTH));
        float glow = exp(-across * across / (BOLT_GLOW_WIDTH * BOLT_GLOW_WIDTH));
        colour = level * (BOLT_CORE_COLOUR * (BOLT_CORE_GAIN * core) + glowColour * (BOLT_GLOW_GAIN * glow));
    }
#if @aerialPerspective && @volumetricFog
    // The volume dims the channel but adds no haze.
    colour *= fogVolumeScale(true).rgb;
#endif
    osg_FragColor = vec4(colour, 0.0);
}

/// Clouds around the channel's top light with it.
void paintCloudFlash(inout vec4 color)
{
    if (weather.flash.z <= 0.0)
        return;
    vec3 ray = normalize(passViewPos);
    vec3 top = normalize(mat3(osg_ViewMatrix) * weather.boltSky.xyz);
    float angle = acos(clamp(dot(ray, top), -1.0, 1.0));
    float glow = exp(-angle * angle / (CLOUD_FLASH_REACH * CLOUD_FLASH_REACH));
    color.rgb += boltGlowColour() * (CLOUD_FLASH_GAIN * weather.flash.z * glow);
}

/// The fog colour and its glow, as the atmosphere's rim.
void paintFloor()
{
#if @aerialPerspective && @volumetricFog && @underwaterShafts
    if (!isReflection && waterEnabled && osg_ViewMatrixInverse[3].z < waterHeight && weather.water.y > 0.0)
    {
        osg_FragColor = applyFogAtDist(vec4(0.0, 0.0, 0.0, 1.0), vec3(0.0, 0.0, -far), far, far, near, far);
        return;
    }
#endif
    vec3 glow = vec3(0.0);
#if @aerialPerspective && @volumetricFog && @fogLights
    glow = fogLightSky();
#endif
    vec3 colour = fog.color.rgb;
#if @aerialPerspective && @volumetricFog
    // Fog past every surface takes the volume's shade.
    vec4 scale = fogVolumeScale(false);
    colour = colour * scale.rgb + scale.w;
#endif
#if @classicWeather
    colour = clamp(colour, 0.0, 1.0);
#endif
    // Without glow or volume the clear holds the fog colour.
    if (glow == vec3(0.0) && colour == fog.color.rgb)
        discard;
    osg_FragColor = vec4(colour + glow, 1.0);
}
#endif

void main()
{
    vec4 color = vec4(0.0);

#if __VERSION__ >= 450
    if (pass == PASS_FLOOR)
    {
        paintFloor();
        return;
    }
    if (pass == PASS_BOLT)
    {
        paintBolt();
        return;
    }
#endif
    if (pass == PASS_ATMOSPHERE)
        paintAtmosphere(color);
    else if (pass == PASS_ATMOSPHERE_NIGHT)
        paintAtmosphereNight(color);
    else if (pass == PASS_CLOUDS)
        paintClouds(color);
    else if (pass == PASS_MOON)
        paintMoon(color);
    else if (pass == PASS_SUN)
        paintSun(color);
    else if (pass == PASS_SUNGLARE)
        paintSunglare(color);
    else if (pass == PASS_SUNFLASH_QUERY)
    {
        processSunflashQuery();
        return;
    }
#if __VERSION__ >= 450
    if (pass == PASS_CLOUDS)
        paintCloudFlash(color);
#endif

#if __VERSION__ >= 450 && @rainbow
    // Clouds drawn after cover it where they are thick.
    if (pass == PASS_ATMOSPHERE)
        color.rgb += rainbowLight(gl_FragCoord.xy);
#endif
#if __VERSION__ >= 450 && @aerialPerspective && @volumetricFog
#if @fogGloom
    if (pass == PASS_CLOUDS)
        paintStormSun(color);
#endif
    // One volume read shades the layer and the clear.
    vec4 scale = fogVolumeScale(true);
    color.rgb = color.rgb * scale.rgb + scale.w;
#if @fogLights
    // The lit fog lies in front of the sky once.
    vec3 glow = fogLightSky();
    vec3 clear = fog.color.rgb * scale.rgb + scale.w;
    // The first layer covers the fog-coloured clear.
    if (pass == PASS_ATMOSPHERE)
        color = vec4(color.rgb * color.a + clear * (1.0 - color.a) + glow, 1.0);
    else if (pass == PASS_CLOUDS)
        color.rgb += glow;
    else if (pass == PASS_MOON)
        color.rgb += glow * color.a;
#endif
#endif
#if __VERSION__ >= 450 && @classicWeather
    color = clamp(color, 0.0, 1.0);
#endif
    osg_FragColor = color;
}
