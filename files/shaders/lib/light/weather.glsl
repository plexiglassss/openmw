#ifndef LIB_LIGHT_WEATHER
#define LIB_LIGHT_WEATHER

// The Vulkan entries own this feature.
#if __VERSION__ >= 450

#include "lib/core/scene.glsl"
#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"

#if @cloudShadows
// The sky's cloud cover: the current layer, then the next.
layout(set = 0, binding = 45) uniform sampler2D cloudCover;

/// Each layer's texture coordinates above a point.
void cloudCoordinates(vec3 viewPos, out vec2 current, out vec2 next)
{
    vec3 away = mat3(osg_ViewMatrixInverse) * viewPos;
    // Along the sunlight up to the clouds' height.
    vec2 plane = away.xy + weather.cloudSun.xy * max(weather.cloudSun.z - away.z, 0.0);
    current = vec2(dot(weather.cloudAxes[0].xy, plane), dot(weather.cloudAxes[0].zw, plane)) + weather.cloudOrigin.xy;
    next = vec2(dot(weather.cloudAxes[1].xy, plane), dot(weather.cloudAxes[1].zw, plane)) + weather.cloudOrigin.zw;
}

/// Sunlight the sky's clouds leave at a point.
float cloudShadow(vec3 viewPos)
{
    if (weather.cloudShade.x + weather.cloudShade.y <= 0.0)
        return 1.0;
    vec2 current, next;
    cloudCoordinates(viewPos, current, next);
    float cover = weather.cloudShade.x * texture(cloudCover, current).r;
    if (weather.cloudShade.y > 0.0)
        cover += weather.cloudShade.y * texture(cloudCover, next).g;
    return max(1.0 - cover, 0.0);
}
#endif

#if @backlitFoliage
// How narrow the glow around the sun is.
const float FOLIAGE_LOBE = 4.0;
// Point light a leaf passes: half at amount one.
#define FOLIAGE_POINT (0.5 * weather.material.z)

/// Sunlight a thin leaf passes toward the eye.
vec3 foliageTransmission(vec3 viewPos)
{
    // Only with the sun behind the leaf.
    float behind = max(dot(normalize(viewPos), normalize(sun.position.xyz)), 0.0);
    return sun.diffuse.rgb * (weather.levels.x * pow(behind, FOLIAGE_LOBE));
}
#endif

#if @skyVisibility && @distantShadows
#include "lib/light/shadowparams.glsl"
#include "lib/light/distantshadows.glsl"

// Directions sampled across the southern half: west, south, east.
const int SKY_DIRECTIONS = 3;

/// Share of an overcast sky the terrain leaves open.
float skyVisibility(vec3 viewPos, bool lifted)
{
    float amount = weather.levels.y;
    if (amount <= 0.0)
        return 1.0;
    vec3 world = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz;
    vec2 away = world.xy - osg_ViewMatrixInverse[3].xy;
    ivec3 size = textureSize(distantHorizon, 0);
    float cells = float(textureSize(distantFade, 0).x);
    // horizonShadowRatio's window and fade.
    float cover = 0.5 * (cells - 1.0) * sDistantCell;
    amount *= clamp((cover - length(away)) / (0.5 * sDistantCell), 0.0, 1.0);
    amount *= textureLod(distantFade, world.xy / (sDistantCell * cells), 0.0).r;
    if (amount <= 0.0)
        return 1.0;
    vec2 uv = (world.xy * (float(size.x) / (sDistantCell * cells)) + 0.5) / vec2(size.xy);
    float lift = lifted ? max(world.z - textureLod(distantGround, uv, 0.0).r, 0.0) : 0.0;
    // A level surface sees cos squared of each horizon.
    float open = 0.0;
    for (int direction = 0; direction < SKY_DIRECTIONS; ++direction)
    {
        float turn = float(direction) / float(SKY_DIRECTIONS - 1) * float(size.z - 1);
        vec3 coords = vec3(uv, (turn + 0.5) / float(size.z));
        float stored = textureLod(distantHorizon, coords, 0.0).r;
        float horizon = 0.5 * sDistantPi * stored * stored;
        // Lifted receivers see past near ridges.
        if (lifted)
        {
            float reach = textureLod(distantReach, coords, 0.0).r;
            horizon = atan(max(tan(horizon) - lift / max(sDistantReach * reach * reach, 1.0), 0.0));
        }
        float c = cos(horizon);
        open += c * c;
    }
    return max(1.0 - amount * (1.0 - open / float(SKY_DIRECTIONS)), 0.0);
}
#endif

#if @waterCaustics
#include "lib/water/caustics.glsl"

// Extra light per unit of pattern above its mean.
const float CAUSTIC_GAIN = 1.6;

/// Sunlight the caustics leave; spread is a pixel's step.
float causticLight(vec3 viewPos, vec3 spread)
{
    if (weather.water.x <= 0.0 || !waterEnabled)
        return 1.0;
    vec3 world = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz;
    float depth = waterHeight - world.z;
    if (depth <= 0.0)
        return 1.0;
    vec2 surface = causticEntry(world, depth);
    float footprint = length(spread) / CAUSTIC_CELL;
    float fade = smoothstep(0.0, CAUSTIC_ONSET, depth) * exp(-depth / CAUSTIC_DEPTH);
    float pattern = causticPattern(surface, osg_SimulationTime, footprint, CAUSTIC_WIDTH, CAUSTIC_MEAN);
    // Lines gather the light the cells between them lose.
    return max(1.0 + weather.water.x * CAUSTIC_GAIN * fade * (pattern - CAUSTIC_MEAN), 0.0);
}
#endif

#if @rainbow
// The primary bow's band around the antisolar point, degrees.
const float RAINBOW_INNER = 40.5;
const float RAINBOW_OUTER = 42.5;
// Its light at full strength, a share of the sun's.
const float RAINBOW_LIGHT = 0.3;

/// Sunlight the rain's drops return along a screen ray.
vec3 rainbowLight(vec2 fragCoord)
{
    if (weather.rainbow.w <= 0.0)
        return vec3(0.0);
    vec2 ndc = vec2(fragCoord.x / screenRes.x * 2.0 - 1.0, 1.0 - fragCoord.y / screenRes.y * 2.0);
    vec3 ray = normalize(vec3((ndc.x + projectionMatrix[2][0]) / projectionMatrix[0][0],
        (ndc.y + projectionMatrix[2][1]) / projectionMatrix[1][1], -1.0));
    vec3 world = normalize(mat3(osg_ViewMatrixInverse) * ray);
    float angle = degrees(acos(clamp(dot(world, weather.rainbow.xyz), -1.0, 1.0)));
    float band = (angle - RAINBOW_INNER) / (RAINBOW_OUTER - RAINBOW_INNER);
    if (band <= 0.0 || band >= 1.0)
        return vec3(0.0);
    // Violet inside, red outside, softened at both edges.
    vec3 hue = clamp(1.5 - abs(4.0 * (band - vec3(0.8, 0.5, 0.2))), 0.0, 1.0);
    return sun.diffuse.rgb * hue * (RAINBOW_LIGHT * weather.rainbow.w * sin(3.14159265 * band));
}
#endif

#if @skyLight || @skyVisibility
/// The ambient's share: above, below, and under hidden sky.
vec3 weatherAmbient(vec3 viewPos, vec3 viewNormal, bool lifted)
{
    vec3 share = vec3(1.0);
#if @skyLight
    // Linear in the normal, so opposite faces average one.
    float up = dot(viewNormal, mat3(osg_ViewMatrix) * vec3(0.0, 0.0, 1.0));
    share = max(vec3(1.0) + weather.skyLight.rgb * up, vec3(0.0));
#endif
#if @skyVisibility && @distantShadows
    share *= skyVisibility(viewPos, lifted);
#endif
    return share;
}
#endif

#endif

#endif
