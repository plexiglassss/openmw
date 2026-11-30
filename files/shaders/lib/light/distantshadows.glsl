#ifndef LIB_LIGHT_DISTANT_SHADOWS
#define LIB_LIGHT_DISTANT_SHADOWS

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
// The setting off leaves nothing to compile.
#if @distantShadows

#include "lib/core/scene.glsl"
#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"

// Horizon angles, one slice per direction; cells wrap around.
layout(set = 0, binding = 38) uniform sampler3D distantHorizon;
// How far each wrapped cell has faded in.
layout(set = 0, binding = 39) uniform sampler2D distantFade;
// Distance to the highest caster, per direction.
layout(set = 0, binding = 40) uniform sampler3D distantReach;
// Ground height under each sample.
layout(set = 0, binding = 41) uniform sampler2D distantGround;

const float sDistantCell = 8192.0;
const float sDistantPi = 3.14159265;
// Directions span the southern half, where sunlight stands.
const float sDistantFirst = -sDistantPi;
// Angular width of the sun's disc.
const float sDistantDisc = 0.008727;
// Caster distance a stored one decodes to.
const float sDistantReach = 81920.0;

#if @farShadows
// Distant statics seen from the sun, then the replaced map.
layout(set = 0, binding = 42) uniform sampler2DShadow farShadowMap[2];

// Lit share of one far map's four taps.
float farMapRatio(sampler2DShadow map, mat4 space, vec3 viewPos, vec3 viewNormal)
{
    // Receivers step a texel and a half off their surface.
    vec4 coords = space * vec4(viewPos + viewNormal * (1.5 * farShadowParams.x), 1.0);
    vec2 edge = min(coords.xy, 1.0 - coords.xy);
    float inside = clamp(min(edge.x, edge.y) * 64.0, 0.0, 1.0);
    if (inside == 0.0)
        return 1.0;
#if @sunShadowSoftness
    vec2 spread = max(weather.sunSoft.w, 1.0) / vec2(textureSize(map, 0));
#else
    vec2 spread = 1.0 / vec2(textureSize(map, 0));
#endif
    float reference = coords.z - farShadowParams.y;
    float lit = texture(map, vec3(coords.xy + vec2(-0.5, -0.5) * spread, reference))
        + texture(map, vec3(coords.xy + vec2(0.5, -0.5) * spread, reference))
        + texture(map, vec3(coords.xy + vec2(-0.5, 0.5) * spread, reference))
        + texture(map, vec3(coords.xy + vec2(0.5, 0.5) * spread, reference));
    return mix(1.0, 0.25 * lit, inside);
}

// Lit share of the far maps, crossfading a replaced one.
float farShadowRatio(vec3 viewPos, vec3 viewNormal)
{
    if (farShadowParams.z == 0.0)
        return 1.0;
    float lit = farMapRatio(farShadowMap[0], farShadowSpace, viewPos, viewNormal);
    // Only fade frames read the replaced map.
    if (farShadowParams.w > 0.0)
        lit = mix(lit, farMapRatio(farShadowMap[1], farShadowPrevious, viewPos, viewNormal), farShadowParams.w);
    return lit;
}
#endif

// Lit share of the sun's disc above the terrain horizon.
// Lifted receivers see past near casters by their height.
float horizonShadowRatio(vec3 viewPos, float strength, bool lifted)
{
    vec3 world = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz;
    vec2 away = world.xy - osg_ViewMatrixInverse[3].xy;
    ivec3 size = textureSize(distantHorizon, 0);
    float cells = float(textureSize(distantFade, 0).x);
    // Past the wrapped window a slot holds another cell.
    float cover = 0.5 * (cells - 1.0) * sDistantCell;
    strength *= clamp((cover - length(away)) / (0.5 * sDistantCell), 0.0, 1.0);
    strength *= texture(distantFade, world.xy / (sDistantCell * cells)).r;
    if (strength == 0.0)
        return 1.0;

    vec3 toSun = normalize(mat3(osg_ViewMatrixInverse) * sun.position.xyz);
    float gaps = float(size.z - 1);
    float turn = (atan(toSun.y, toSun.x) - sDistantFirst) / sDistantPi * gaps;
    // A northern sun reads the nearer end.
    if (turn > gaps)
        turn = turn > 1.5 * gaps ? 0.0 : gaps;
    vec2 uv = (world.xy * (float(size.x) / (sDistantCell * cells)) + 0.5) / vec2(size.xy);
    // Filtering across slices blends the two nearest directions.
    vec3 coords = vec3(uv, (turn + 0.5) / float(size.z));
    float stored = texture(distantHorizon, coords).r;
    float horizon = 0.5 * sDistantPi * stored * stored;
    if (lifted)
    {
        float reach = texture(distantReach, coords).r;
        float lift = max(world.z - texture(distantGround, uv).r, 0.0);
        horizon = atan(max(tan(horizon) - lift / max(sDistantReach * reach * reach, 1.0), 0.0));
    }
#if @sunShadowSoftness
    float width = sDistantDisc * max(weather.sunSoft.w, 1.0);
#else
    float width = sDistantDisc;
#endif
    float lit = clamp((asin(toSun.z) - horizon) / width + 0.5, 0.0, 1.0);
    return mix(1.0, lit, strength);
}

// The darker far term, grown in past the cascades.
float distantShadowRatio(vec3 viewPos, vec3 viewNormal, float distance, bool lifted)
{
    // Views that disable shadows carry this reach.
    if (maximumShadowMapDistance <= 0.00001)
        return 1.0;
    // The cascades hold the near field alone.
    float band = smoothstep(0.5 * shadowFadeStart, shadowFadeStart, distance);
#if @sunShadowSoftness
    // A hidden sun leaves nothing to sample.
    band *= step(weather.sunSoft.z, 0.999);
#endif
    if (band == 0.0)
        return 1.0;
    float lit = horizonShadowRatio(viewPos, band, lifted);
#if @farShadows
    lit = min(lit, mix(1.0, farShadowRatio(viewPos, viewNormal), band));
#endif
#if @sunShadowSoftness
    // The weather hides the sun's disc.
    lit = mix(lit, 1.0, weather.sunSoft.z);
#endif
    return lit;
}

#endif

#endif

#endif
