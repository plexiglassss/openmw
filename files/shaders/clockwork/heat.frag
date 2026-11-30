#version 450

#include "lib/core/passinputs.glsl"

// Heat haze over one hot box, as distortion offsets.
layout(push_constant) uniform HeatParams
{
    // Device coordinates and stored depth to anchored world.
    mat4 clipToWorld;
    vec4 rect;
    // Box corners; low w is strength, high w unused.
    vec4 boxLow;
    vec4 boxHigh;
    // Eye in the anchored world, then the wrapped time.
    vec4 eye;
};

layout(set = 2, binding = OSG_PASS_OPAQUE_DEPTH) uniform sampler2D opaqueDepth;
// First-person depth in the ortho depth's slot.
#if @armsDepth == 1
layout(set = 2, binding = OSG_PASS_ORTHO_DEPTH) uniform sampler2D armsDepth;
#elif @armsDepth == 2
layout(set = 2, binding = OSG_PASS_ORTHO_DEPTH) uniform sampler2DMS armsDepth;
#endif

layout(location = 0) in vec2 passClip;

// Offsets, then occlusion; draws add up.
layout(location = 0) out vec4 result;

// internal_distortion.omwfx multiplies offsets by this.
const float POST_SCALE = 0.14;
// The largest offset, as a share of the screen.
const float HEAT_OFFSET = 0.0012;
// Weighted path, in units, reaching two thirds strength.
const float HEAT_PATH = 96.0;
// Shimmer cell size in units; 4096 holds whole cells.
const float HEAT_CELL = 16.0;
// Cells the shimmer rises per second.
const float HEAT_RISE = 3.0;
// Distances where the shimmer fades out.
const float HEAT_FADE_START = 1500.0;
const float HEAT_FADE_END = 4000.0;
const int HEAT_STEPS = 4;

float hashCell(ivec3 cell)
{
    // 256 cells repeat, so anchor moves stay seamless.
    uvec3 wrapped = uvec3(cell & 255);
    uint h = (wrapped.x * 73856093u) ^ (wrapped.y * 19349663u) ^ (wrapped.z * 83492791u);
    h = (h ^ (h >> 13u)) * 1274126177u;
    h ^= h >> 16u;
    return float(h & 0xffffu) * (2.0 / 65535.0) - 1.0;
}

float valueNoise(vec3 point)
{
    vec3 cell = floor(point);
    vec3 f = point - cell;
    f = f * f * (3.0 - 2.0 * f);
    ivec3 base = ivec3(cell);
    float low = mix(mix(hashCell(base), hashCell(base + ivec3(1, 0, 0)), f.x),
        mix(hashCell(base + ivec3(0, 1, 0)), hashCell(base + ivec3(1, 1, 0)), f.x), f.y);
    float high = mix(mix(hashCell(base + ivec3(0, 0, 1)), hashCell(base + ivec3(1, 0, 1)), f.x),
        mix(hashCell(base + ivec3(0, 1, 1)), hashCell(base + ivec3(1, 1, 1)), f.x), f.y);
    return mix(low, high, f.z);
}

// True when the arms cover this texel or a neighbour.
bool armsCover(vec2 uv)
{
#if @armsDepth
#if @armsDepth == 1
    ivec2 size = textureSize(armsDepth, 0);
#else
    ivec2 size = textureSize(armsDepth);
#endif
    ivec2 centre = ivec2(uv * vec2(size));
    // Probes reach one pixel past a quarter texel.
    const ivec2 probes[4] = ivec2[4](ivec2(-3, -3), ivec2(3, -3), ivec2(-3, 3), ivec2(3, 3));
    for (int i = 0; i < 4; ++i)
    {
        ivec2 texel = clamp(centre + probes[i], ivec2(0), size - 1);
        // Sample zero stands for the pixel.
        if (texelFetch(armsDepth, texel, 0).r > 0.0)
            return true;
    }
#endif
    return false;
}

void main()
{
    vec2 uv = vec2(passClip.x * 0.5 + 0.5, 0.5 - passClip.y * 0.5);
    // Arms stay still, and the haze never pulls them in.
    if (armsCover(uv))
    {
        result = vec4(0.0, 0.0, 1.0, 0.0);
        return;
    }
    float stored = texture(opaqueDepth, uv).x;
    vec4 near = clipToWorld * vec4(passClip, 1.0, 1.0);
    vec3 dir = normalize(near.xyz / near.w - eye.xyz);
    // Stored depth zero is the sky: no surface.
    float scene = 1e30;
    if (stored > 0.0)
    {
        vec4 surface = clipToWorld * vec4(passClip, stored, 1.0);
        scene = length(surface.xyz / surface.w - eye.xyz);
    }

    vec3 reciprocal = 1.0 / dir;
    vec3 first = (boxLow.xyz - eye.xyz) * reciprocal;
    vec3 second = (boxHigh.xyz - eye.xyz) * reciprocal;
    vec3 entries = min(first, second);
    vec3 exits = max(first, second);
    float enter = max(max(entries.x, entries.y), max(entries.z, 0.0));
    float leave = min(min(exits.x, exits.y), exits.z);
    if (leave <= enter)
        discard;
    // Surfaces in front keep their colour out of the haze.
    if (scene <= enter)
    {
        result = vec4(0.0, 0.0, 1.0, 0.0);
        return;
    }
    leave = min(leave, scene);

    // Density falls with height above the box floor.
    float height = max(boxHigh.z - boxLow.z, 1.0);
    float stride = (leave - enter) / float(HEAT_STEPS);
    float weight = 0.0;
    vec2 shimmer = vec2(0.0);
    for (int i = 0; i < HEAT_STEPS; ++i)
    {
        vec3 point = eye.xyz + dir * (enter + (float(i) + 0.5) * stride);
        float above = clamp(1.0 - (point.z - boxLow.z) / height, 0.0, 1.0);
        float density = above * above * stride;
        vec3 cell = point / HEAT_CELL - vec3(0.0, 0.0, eye.w * HEAT_RISE);
        shimmer += density * vec2(valueNoise(cell), valueNoise(cell + vec3(17.0, 31.0, 7.0)));
        weight += density;
    }
    if (weight <= 0.0)
        discard;
    shimmer /= weight;
    float middle = 0.5 * (enter + leave);
    float fade = 1.0 - smoothstep(HEAT_FADE_START, HEAT_FADE_END, middle);
    float strength = (1.0 - exp(-weight / HEAT_PATH)) * fade * boxLow.w;
    // The post pass reads offsets in [0, 1] only.
    vec2 offset = (HEAT_OFFSET / POST_SCALE) * strength * (0.5 + 0.5 * clamp(shimmer * 1.5, -1.0, 1.0));
    // Dither below one step; it fades with the haze.
    float dither = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    offset += min(strength * 8.0, 1.0) * dither / 255.0;
    result = vec4(offset, 0.0, 0.0);
}
