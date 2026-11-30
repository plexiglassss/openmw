#ifndef LIB_LIGHT_SCREENGATHER
#define LIB_LIGHT_SCREENGATHER

// Lamp contact also needs the scene block and clustered lights.

#include "lib/view/screendepth.glsl"

// The nearer difference keeps an edge sharp.
vec3 normalAt(ivec2 full, vec3 centre)
{
    vec3 left = viewAt(full - ivec2(2, 0));
    vec3 right = viewAt(full + ivec2(2, 0));
    vec3 down = viewAt(full - ivec2(0, 2));
    vec3 up = viewAt(full + ivec2(0, 2));
    vec3 alongX = abs(left.z - centre.z) < abs(right.z - centre.z) ? centre - left : right - centre;
    vec3 alongY = abs(down.z - centre.z) < abs(up.z - centre.z) ? centre - down : up - centre;
    vec3 normal = cross(alongX, alongY);
    float length2 = dot(normal, normal);
    if (length2 < 1e-12)
        return normalize(-centre);
    normal *= inversesqrt(length2);
    // The eye side is the lit side.
    return dot(normal, centre) > 0.0 ? -normal : normal;
}

/// Slices a pixel marches, steps per side.
const int sDirections = 2;
const int sSteps = 4;
/// Target pixels one march may reach.
const float sFarthest = 96.0;
const float sNearest = 2.0;
/// Elevation a flat surface still admits.
const float sBias = 0.05;
/// Radii an occluder may stand in front.
const float sThickness = 2.0;

// A fixed pattern, never a previous frame.
float gradientNoise(vec2 pixel)
{
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

// Rise of a sample over the plane.
float elevation(vec3 offset, vec3 normal, float radius)
{
    float span = length(offset);
    // A far occluder is too thick.
    if (span < 1e-3 || span > radius * sThickness)
        return 0.0;
    float above = dot(normal, offset) / span;
    float lateral = span * sqrt(max(1.0 - above * above, 0.0));
    float reached = min(lateral / radius, 1.0);
    return above * (1.0 - reached * reached);
}

#if @sunContact
/// Units a contact ray runs toward the sun, in steps.
const float sContactLength = 32.0;
const int sContactSteps = 8;
/// Units an occluder may stand in front of the ray.
const float sContactThickness = 48.0;

// Something nearer than depth lies span away, either side.
bool coversAt(ivec2 texel, ivec2 span, float depth)
{
    return viewAt(texel + span).z > depth || viewAt(texel - span).z > depth;
}

// Share of light a short ray reaches; one is open.
float contactRay(ivec2 full, vec3 centre, vec3 normal, float noise, vec3 toward, float reach, float thickness,
    vec4 housing, bool solidOnly, float pixels)
{
    float facing = dot(normal, toward);
    if (facing <= 0.0)
        return 1.0;
    vec2 seen = centre.xy / -centre.z;
    float depth = -centre.z;
    // Depth precision and curvature a receiver may show.
    float bias = 0.1 + 0.0005 * depth;
    for (int step = 0; step < sContactSteps; ++step)
    {
        float along = reach * (float(step) + 0.5 + noise) / float(sContactSteps);
        vec3 ray = centre + toward * along;
        if (ray.z > -1.0)
            break;
        // Offsets from the centre cancel an off-centre frustum.
        vec2 offset = (ray.xy / -ray.z - seen) * pixels;
        ivec2 texel = full + ivec2(round(vec2(offset.x, -offset.y)));
        if (texel == full)
            continue;
        if (any(lessThan(texel, ivec2(0))) || any(greaterThanEqual(texel, ivec2(shape.zw))))
            break;
        vec3 scene = viewAt(texel);
        // Heights over the receiver ignore where a pixel snaps.
        float above = dot(scene - centre, normal) - along * facing;
        // Nothing within housing.w of housing.xyz occludes.
        vec3 fromLight = scene - housing.xyz;
        if (dot(fromLight, fromLight) < housing.w * housing.w)
            continue;
        if (above <= bias || scene.z - ray.z >= thickness)
            continue;
        // A solid occluder spans the gap behind it both ways.
        int span = max(int(round((scene.z - ray.z) * pixels / -scene.z)), 1);
        if (solidOnly && !(coversAt(texel, ivec2(span, 0), ray.z) && coversAt(texel, ivec2(0, span), ray.z)))
            continue;
        return smoothstep(0.5 * reach, reach, along);
    }
    return 1.0;
}

// Share of sunlight short rays reach; one is open.
float sunContact(ivec2 full, vec3 centre, vec3 normal, float noise, vec4 toward, float pixels)
{
    if (toward.w <= 0.0)
        return 1.0;
    return contactRay(
        full, centre, normal, noise, toward.xyz, sContactLength, sContactThickness, vec4(0.0), false, pixels);
}
#endif

#if @sunContact && @pointContact
/// A lamp's own fixture, in units round its light.
const float sLampHousing = 24.0;
/// Indoor clutter is thinner than the sun's occluders.
const float sLampThickness = 24.0;
/// Lamp light below this level casts none.
const float sLampFloor = 1.0 / 64.0;

// Share of lamp light short rays reach; one is open.
float lampContact(ivec2 full, vec3 centre, vec3 normal, float noise, float pixels)
{
    // Vulkan measures pixels from the top.
    vec2 screenCoord = vec2(full.x + 0.5, shape.w - float(full.y) - 0.5) * (screenRes / shape.zw);
    LightGrid grid = clusterGridAt(screenRes, gridSize, near, screenCoord, centre.z);
    float total = 0.0;
    // The strongest light's position, then its level here.
    vec4 strongest = vec4(0.0);
    for (uint i = 0u; i < grid.count; ++i)
    {
        PointLight light = pointLight[clusterLight(grid, i)];
        vec3 toLight = light.position.xyz - centre;
        float dist = length(toLight);
        if (dist >= light.radius)
            continue;
        float facing = dot(normal, toLight) / dist;
        float level = calcAttenuation(light, dist) * clusterFade(centre, light.radius) * facing
            * dot(light.diffuse.xyz, LIGHT_LUMINANCE);
        if (level <= 0.0)
            continue;
        total += level;
        if (level > strongest.w)
            strongest = vec4(light.position.xyz, level);
    }
    vec3 toLight = strongest.xyz - centre;
    float dist = length(toLight);
    float reach = min(sContactLength, dist - sLampHousing);
    // Faint lamps and lamps at hand cast none.
    if (strongest.w < sLampFloor || reach <= 0.0)
        return 1.0;
    // Only hanging things fit between a lamp and surfaces above.
    vec3 up = vec3(osg_ViewMatrixInverse[0].z, osg_ViewMatrixInverse[1].z, osg_ViewMatrixInverse[2].z);
    if (dot(toLight, up) < 0.0)
        return 1.0;
    vec4 housing = vec4(strongest.xyz, sLampHousing);
    float open = contactRay(full, centre, normal, noise, toLight / dist, reach, sLampThickness, housing, true, pixels);
    return 1.0 - strongest.w / total * (1.0 - open);
}
#endif

// Tuning and scale as gpuscene_ambient.comp's push block.
vec4 occlusionAt(ivec2 coord, ivec2 size, vec4 tuning, float scale, vec4 toward)
{
    ivec2 full = coord * 2;
    float stored = texelFetch(sourceDepth, min(full, ivec2(shape.zw) - 1), 0).r;
    vec3 centre = viewAt(full);
    float depth = -centre.z;
    float strength = tuning.y * (1.0 - smoothstep(tuning.z, tuning.w, depth));
    // Sky and faded distance take none.
    if (stored <= 0.0 || strength <= 0.0)
#if @sunContact && @pointContact
        return vec4(1.0, depth, 1.0, 1.0);
#elif @sunContact
        return vec4(1.0, depth, 1.0, 0.0);
#else
        return vec4(1.0, depth, 0.0, 0.0);
#endif

    vec3 normal = normalAt(full, centre);
    float radius = tuning.x;
    float reach = clamp(radius * scale / max(depth, 1.0), sNearest, sFarthest);
    float noise = gradientNoise(vec2(coord));
    float occlusion = 0.0;
    // Each slice takes both horizons.
    for (int slice = 0; slice < sDirections; ++slice)
    {
        float angle = (float(slice) + noise) * (3.1415927 / float(sDirections));
        vec2 away = vec2(cos(angle), sin(angle));
        float ahead = 0.0;
        float behind = 0.0;
        for (int step = 0; step < sSteps; ++step)
        {
            float at = (float(step) + 0.5 + noise) / float(sSteps);
            ivec2 offsetPixels = ivec2(away * (reach * at * 2.0));
            ahead = max(ahead, elevation(viewAt(full + offsetPixels) - centre, normal, radius));
            behind = max(behind, elevation(viewAt(full - offsetPixels) - centre, normal, radius));
        }
        occlusion += 0.5 * (clamp(ahead - sBias, 0.0, 1.0) + clamp(behind - sBias, 0.0, 1.0));
    }

    float visibility = 1.0 - strength * clamp(occlusion / float(sDirections), 0.0, 1.0);
#if @sunContact
    float fade = 1.0 - smoothstep(tuning.z, tuning.w, depth);
    // Full depth pixels one unit spans at unit depth.
    float pixels = scale * shape.z / float(size.x);
    float contact = mix(1.0, sunContact(full, centre, normal, noise, toward, pixels), fade);
#if @pointContact
    float lamps = mix(1.0, lampContact(full, centre, normal, noise, pixels), fade);
    return vec4(visibility, depth, contact, lamps);
#else
    return vec4(visibility, depth, contact, 0.0);
#endif
#else
    return vec4(visibility, depth, 0.0, 0.0);
#endif
}

#endif
