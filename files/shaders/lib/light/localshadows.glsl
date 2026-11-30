#ifndef LIB_LIGHT_LOCAL_SHADOWS
#define LIB_LIGHT_LOCAL_SHADOWS

// The Vulkan entries own this feature.
#if __VERSION__ >= 450
// Both settings off leave nothing to compile.
#if @localShadows

#include "lib/core/scene.glsl"
#include "lib/light/shadowparams.glsl"
#include "lib/light/util.glsl"

#ifndef LOCAL_SHADOW_VERTEX
layout(constant_id = 4) const bool localSlotsEnabled = true;
// Prepassed opaque draws read the slot pass instead.
layout(constant_id = 6) const bool localSlotsRead = false;
#endif

int localSlotCount()
{
#if @sunVolume && @particle
    // Particles skip actor slots once the volume lights them.
    return 0;
#elif defined(LOCAL_SHADOW_VERTEX)
    return localShadowCount;
#else
    return localSlotsEnabled ? localShadowCount : 0;
#endif
}

#include "lib/light/lightmasks.glsl"

float localLightMask(uint index)
{
#if @localWorldShadows
    return float(gpuLightMasks[1u + sFixtureLights * sFixtureWords + sWorldRecords * sWorldWords + index]);
#else
    return float(gpuLightMasks[1u + sFixtureLights * sFixtureWords + index]);
#endif
}

#if @shadows_enabled
#include "lib/light/slotmask.glsl"

// Stored depth: casters, then blockers.
layout(set = 0, binding = 30) uniform sampler2DArray localShadowDepth;

#define LS_SLOT(i) localShadowSlots[i]

#ifdef LOCAL_SHADOW_VERTEX
// A particle corner's screen point, as its lights read it.
vec2 localVertexScreen = vec2(0.0);
#define LOCAL_SCREEN localVertexScreen
#else
// Vulkan measures gl_FragCoord from the top.
#define LOCAL_SCREEN vec2(gl_FragCoord.x, screenRes.y - gl_FragCoord.y)
#if @gpuInstanced
#ifndef GPU_INSTANCE_FLAGS
#define GPU_INSTANCE_FLAGS
osg_VaryingFlat(int, gpuInstanceFlags)
#endif
// Flag 128 marks an actor instance.
#ifndef LOCAL_SLOT_ACTOR
#define LOCAL_SLOT_ACTOR (gpuInstanceFlags & 128) != 0
#endif
#endif
#endif

float localSlotLit[@localShadowSlots];
bool localSlotsReady = false;
uint localLiveSlots = 0u;
// Normal maps speckle the slot tests.
vec3 localFacet;
bool localFacetKnown = false;
// View depth change per pixel along the surface.
vec2 localDepthSlope = vec2(0.0);
// Stored depth change per pixel, for edge pixels.
vec2 localDepthStep = vec2(0.0);

// Derivatives need uniform control flow.
void localSurface(vec3 viewPos)
{
#ifndef LOCAL_SHADOW_VERTEX
    localDepthSlope = vec2(dFdx(viewPos.z), dFdy(viewPos.z));
    if (localSlotsRead)
        localDepthStep = vec2(dFdx(gl_FragCoord.z), dFdy(gl_FragCoord.z));
    vec3 facet = cross(dFdx(viewPos), dFdy(viewPos));
    float size = length(facet);
    localFacetKnown = size > 0.0;
    if (localFacetKnown)
        localFacet = facet / (dot(facet, viewPos) > 0.0 ? -size : size);
#endif
}

#ifndef LOCAL_SHADOW_VERTEX
// Six light keys with shares, then the owner depth.
layout(set = 0, binding = 58) uniform usampler2D localSlotShares;
// Extended-reach darkening, with its cover in alpha.
layout(set = 0, binding = 59) uniform sampler2D localSlotExtra;

// The pass texel this fragment reads, or none.
uvec3 localShareWords = uvec3(0u);
ivec2 localShareCoord = ivec2(-1);

// Takes the slot pass texel that holds this surface.
void localReadShares()
{
    ivec2 size = textureSize(localSlotShares, 0);
    // A coarse pass shades one pixel per block.
    vec2 block = screenRes / vec2(size);
    ivec2 coord = ivec2(gl_FragCoord.xy / block);
    uvec4 texel = texelFetch(localSlotShares, coord, 0);
    localShareCoord = coord;
    if (texel.w != floatBitsToUint(gl_FragCoord.z))
    {
        // Sample zero held another triangle: the texel nearest this plane.
        localShareCoord = ivec2(-1);
        // Block centres lie farther along a curved surface.
        float best = block.x > 1.5 ? 0.02 : 1e-4;
        for (int side = 0; side < 9; ++side)
        {
            ivec2 step = ivec2(side % 3 - 1, side / 3 - 1);
            ivec2 at = coord + step;
            if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size)))
                continue;
            uvec4 other = side == 4 ? texel : texelFetch(localSlotShares, at, 0);
            vec2 centre = floor((vec2(at) + 0.5) * block) + 0.5;
            vec2 offset = block.x > 1.5 ? centre - gl_FragCoord.xy : vec2(step);
            float expected = gl_FragCoord.z + dot(localDepthStep, offset);
            float gap = abs(uintBitsToFloat(other.w) - expected) / max(expected, 1e-7);
            if (gap < best)
            {
                best = gap;
                localShareWords = other.xyz;
                localShareCoord = at;
            }
        }
        if (localShareCoord.x < 0)
            localShareWords = uvec3(0u);
        return;
    }
    localShareWords = texel.xyz;
}

// The pass's share for a light, keyed by lowest slot.
float localShareOf(uint key)
{
    for (int pair = 0; pair < 6; ++pair)
    {
        uint packed = (localShareWords[pair / 2] >> (16u * uint(pair & 1))) & 0xffffu;
        if ((packed & 31u) == key + 1u)
            return float(packed >> 5u) / 2047.0;
    }
    return 1.0;
}
#endif

#include "lib/light/worldshadows.glsl"

// Caster depth, clear past the slot's cell.
float localDepth(vec2 uv, vec4 rect)
{
    // An unconditional fetch overlaps its neighbours.
    float depth = textureLod(localShadowDepth, vec3(uv, 0.0), 0.0).r;
    return any(lessThan(uv, rect.xy)) || any(greaterThan(uv, rect.zw)) ? 1.0 : depth;
}

// Bilinear weights over the band test.
float localFilter(vec2 coord, vec4 rect, vec2 range, vec2 size)
{
    vec2 pixel = coord * size - 0.5;
    vec2 weight = fract(pixel);
    vec2 texel = 1.0 / size;
    vec2 first = (floor(pixel) + 0.5) * texel;
    vec2 last = first + texel;
    // Texels past the cell hold other casters.
    vec2 low = step(rect.xy, first) * step(first, rect.zw);
    vec2 high = step(rect.xy, last) * step(last, rect.zw);
    vec4 inside = vec4(low.x * high.y, high.x * high.y, high.x * low.y, low.x * low.y);
    vec4 fronts = textureGather(localShadowDepth, vec3(last - 0.5 * texel, 0.0), 0);
    vec4 member = vec4(greaterThanEqual(fronts, vec4(range.x))) * vec4(lessThan(fronts, vec4(range.y))) * inside;
    return mix(mix(member.w, member.z, weight.x), mix(member.x, member.y, weight.x), weight.y);
}

// A golden-angle spiral over the unit disc.
const vec2 localDisk[32] = vec2[32](
    vec2(0.1250, 0.0000), vec2(-0.1596, 0.1462), vec2(0.0244, -0.2784), vec2(0.2012, 0.2625),
    vec2(-0.3693, -0.0653), vec2(0.3498, -0.2225), vec2(-0.1170, 0.4352), vec2(-0.2231, -0.4296),
    vec2(0.4841, 0.1768), vec2(-0.5036, 0.2079), vec2(0.2428, -0.5188), vec2(0.1794, 0.5720),
    vec2(-0.5408, -0.3134), vec2(0.6344, -0.1395), vec2(-0.3871, 0.5507), vec2(-0.0894, -0.6902),
    vec2(0.5491, 0.4628), vec2(-0.7389, 0.0306), vec2(0.5390, -0.5363), vec2(-0.0361, 0.7798),
    vec2(-0.5128, -0.6145), vec2(0.8124, 0.1093), vec2(-0.6883, 0.4789), vec2(0.1881, -0.8361),
    vec2(0.4350, 0.7592), vec2(-0.8504, -0.2713), vec2(0.8261, -0.3817), vec2(-0.3579, 0.8552),
    vec2(-0.3194, -0.8880), vec2(0.8499, 0.4467), vec2(-0.9440, 0.2488), vec2(0.5366, -0.8345));

#ifndef LOCAL_DISK
#define LOCAL_DISK localDisk
#endif

// Sorts one covering search tap into its band.
void localSearchTap(float depth, vec2 offset, vec4 splits, vec4 projection, inout vec4 blockers,
    inout vec4 inverseDepth, inout int covered, inout vec2 occluder)
{
    if (covered == 0 || dot(offset, offset) < dot(occluder, occluder))
        occluder = offset;
    ++covered;
    int band = 0;
    for (int part = 0; part < 3; ++part)
        if (depth >= splits[part])
            ++band;
    bvec4 selected = equal(ivec4(band), ivec4(0, 1, 2, 3));
    inverseDepth = mix(inverseDepth, inverseDepth + vec4((projection.x - depth) / projection.y), selected);
    blockers = mix(blockers, blockers + vec4(1.0), selected);
}

// Lit fraction under an area light.
float localVisibility(int i, vec3 coord, float receiverDepth, out vec2 occluder)
{
    occluder = vec2(0.0);
    vec4 rect = LS_SLOT(i).rect;
    vec2 size = vec2(textureSize(localShadowDepth, 0).xy);
    float radius = LS_SLOT(i).attenuation.w;
    vec4 projection = LS_SLOT(i).projection;
    // A point light keeps one texel for the bilinear edge.
    vec2 search = radius <= 0.0 ? 1.0 / size
                                : projection.zw * radius * max(projection.x / projection.y - 1.0 / receiverDepth, 0.0);
    if (any(lessThan(coord.xy + search, rect.xy)) || any(greaterThan(coord.xy - search, rect.zw)))
        return 1.0;
    float texels = max(search.x * size.x, search.y * size.y);
    if (radius <= 0.0 || texels < 0.5)
        return 1.0 - localFilter(coord.xy, rect, vec2(0.0, coord.z), size);
    // A small disc holds few texels.
    int taps = texels < 1.5 ? 8 : texels < 2.5 ? 16 : 32;
    int stride = 32 / taps;
    // Blockers sort into four depth bands.
    float near = projection.y / projection.x;
    vec4 splits = projection.x
        - projection.y / (near * pow(vec4(receiverDepth / near), vec4(0.25, 0.5, 0.75, 1.0)));
    splits.w = coord.z;
    vec4 blockers = vec4(0.0);
    vec4 inverseDepth = vec4(0.0);
    int covered = 0;
    float centre = localDepth(coord.xy, rect);
    if (centre < coord.z)
        localSearchTap(centre, vec2(0.0), splits, projection, blockers, inverseDepth, covered, occluder);
    // Even taps span the disc first.
    for (int step = 0; step < taps; step += 4)
    {
        // A clear first half ends the search.
        if (step == taps / 2 && covered == 0)
            return 1.0;
        // Four fetches stay in flight together.
        vec2 offsets[4];
        vec4 depths;
        for (int k = 0; k < 4; ++k)
        {
            int tap = step < taps / 2 ? (step + k) * 2 : (step + k - taps / 2) * 2 + 1;
            offsets[k] = LOCAL_DISK[tap * stride] * search;
            depths[k] = localDepth(coord.xy + offsets[k], rect);
        }
        for (int k = 0; k < 4; ++k)
            if (depths[k] < coord.z)
                localSearchTap(depths[k], offsets[k], splits, projection, blockers, inverseDepth, covered, occluder);
    }
    if (dot(blockers, vec4(1.0)) == 0.0)
        return 1.0;
    // Every tap covered leaves no penumbra.
    if (covered > taps)
        return 0.0;
    // A nearer blocker widens its penumbra.
    vec4 radii = radius * max(inverseDepth / max(blockers, vec4(1.0)) - 1.0 / receiverDepth, vec4(0.0));
    // Similar discs reuse the search taps.
    float reach = radius * (projection.x / projection.y - 1.0 / receiverDepth);
    if (all(greaterThanEqual(radii + vec4(equal(blockers, vec4(0.0))) * reach, vec4(reach * 0.7))))
        return 1.0 - float(covered) / float(taps + 1);
    float visibility = 0.0;
    for (int tap = 0; tap < taps; ++tap)
    {
        vec2 offset = LOCAL_DISK[tap * stride] * projection.zw;
        float blocked = 0.0;
        for (int band = 0; band < 4; ++band)
            if (blockers[band] > 0.0 && blocked < 1.0)
            {
                // Nearer blockers count too: bodies are solid behind.
                vec2 range = vec2(0.0, splits[band]);
                blocked = max(blocked, localFilter(coord.xy + offset * radii[band], rect, range, size));
            }
        visibility += 1.0 - blocked;
    }
    return visibility / float(taps);
}

// Blocked share, or minus one unknown.
float localBlocked(vec2 uv, vec4 projection, float receiverDepth, float margin, float span)
{
    vec2 size = vec2(textureSize(localShadowDepth, 0).xy);
    vec2 part = fract(uv * size - 0.5);
    vec4 weights = vec4((1.0 - part.x) * part.y, part.x * part.y, part.x * (1.0 - part.y),
        (1.0 - part.x) * (1.0 - part.y));
    vec4 depths = textureGather(localShadowDepth, vec3(uv, 1.0), 0);
    float blocked = 0.0;
    float known = 0.0;
    for (int texel = 0; texel < 4; ++texel)
    {
        if (depths[texel] >= 1.0)
            continue;
        float gap = receiverDepth - projection.y / (projection.x - depths[texel]);
        // Zero margin compares depth, not clearance.
        float share = margin > 0.0 ? smoothstep(margin, margin * 2.0, gap / receiverDepth * span)
                                   : smoothstep(2.0, 8.0, gap);
        blocked += weights[texel] * share;
        known += weights[texel];
    }
    return known > 0.0 ? blocked / known : -1.0;
}

// One lattice's floor share at a position.
float localFloorCells(int i, int level, vec2 position)
{
    vec4 grid = LS_SLOT(i).floorGrid[level];
    vec2 cell = (position - grid.xy) * grid.z - 0.5;
    ivec2 base = ivec2(floor(cell));
    vec2 part = cell - vec2(base);
    float solid = 0.0;
    for (int corner = 0; corner < 4; ++corner)
    {
        ivec2 at = base + ivec2(corner & 1, corner >> 1);
        float weight = ((corner & 1) != 0 ? part.x : 1.0 - part.x) * ((corner >> 1) != 0 ? part.y : 1.0 - part.y);
        // Unknown ground counts as floor.
        float filled = 1.0;
        if (all(greaterThanEqual(at, ivec2(0))) && all(lessThan(at, ivec2(16))))
        {
            int bit = at.y * 16 + at.x;
            filled = float((LS_SLOT(i).floorCells[level * 2 + (bit >> 7)][(bit >> 5) & 3] >> uint(bit & 31)) & 1u);
        }
        solid += weight * filled;
    }
    return solid;
}

// Floor share at the feet plane.
float localFloor(int i, vec2 position)
{
    // The fine lattice rules where it reaches.
    vec4 grid = LS_SLOT(i).floorGrid[0];
    vec2 centred = abs((position - grid.xy) * grid.z - 8.0);
    float fine = 1.0 - smoothstep(6.5, 7.5, max(centred.x, centred.y));
    float solid = 0.0;
    if (fine > 0.0)
        solid += fine * localFloorCells(i, 0, position);
    if (fine < 1.0)
        solid += (1.0 - fine) * localFloorCells(i, 1, position);
    return solid;
}

// One slot's lit fraction at a position.
float localSlotAt(int i, vec3 worldPos, float risen, vec3 normal, vec3 lightWorld, float away)
{
    vec4 anchor = LS_SLOT(i).anchor;
    vec4 volume = LS_SLOT(i).volume;
    vec3 delta = worldPos - volume.xyz;
    if (dot(delta, delta) > volume.w * volume.w)
        return 1.0;
    vec4 projected = LS_SLOT(i).matrix * vec4(worldPos + normal * @shadowNormalOffset, 1.0);
    vec3 coord = projected.xyz / projected.w;
    if (projected.w <= 0.0 || coord.z <= 0.0 || coord.z >= 1.0)
        return 1.0;
    vec2 occluder;
    float shadow = localVisibility(i, coord, projected.w, occluder);
    float keep = LS_SLOT(i).weight.x * (1.0 - smoothstep(anchor.w * 0.8, anchor.w, away));
    // A world map took what blockers hide.
    if (localShadowBlockers && LS_SLOT(i).weight.y == 0.0 && shadow < 1.0)
    {
        vec4 projection = LS_SLOT(i).projection;
        // Tall obstacles hide the raised receiver.
        vec4 raised = LS_SLOT(i).matrix * vec4(worldPos + normal * localShadowFloor, 1.0);
        vec4 rect = LS_SLOT(i).rect;
        vec2 above = raised.xy / raised.w;
        bool inside = raised.w > 0.0 && all(greaterThan(above, rect.xy)) && all(lessThan(above, rect.zw));
        vec3 toLight = lightWorld - worldPos;
        float span = max(abs(dot(normal, toLight)), toLight.z);
        float blocked = -1.0;
        // Raised receiver first; past the silhouette, the receiver's ray.
        for (int probe = inside ? 0 : 1; probe < 3 && blocked < 0.0; ++probe)
        {
            bool raisedProbe = probe == 0;
            vec2 uv = raisedProbe ? above : (probe == 1 ? coord.xy : coord.xy + occluder);
            blocked = localBlocked(uv, projection, raisedProbe ? raised.w : projected.w,
                raisedProbe ? 0.0 : localShadowFloor, raisedProbe ? 0.0 : span);
            // Under the caster, no record means open.
            if (raisedProbe && blocked < 0.0
                && any(lessThan(textureGather(localShadowDepth, vec3(above, 0.0), 0), vec4(1.0))))
                blocked = 0.0;
        }
        blocked = max(blocked, 0.0);
        // Walls need no contact lift here.
        float start = localShadowFloor * mix(0.125, 1.0, smoothstep(0.5, 0.8, normal.z));
        // A floor overhead keeps rooms below lit.
        if (blocked < 1.0 && risen > start)
            blocked = max(blocked, localFloor(i, worldPos.xy) * smoothstep(start, start * 2.0, risen));
        keep *= 1.0 - blocked;
    }
    return mix(1.0, shadow, keep);
}

// Lit fraction, draped onto the feet plane.
float localSlotShadow(int i, vec3 worldPos, vec3 normal, vec3 lightWorld)
{
    vec4 anchor = LS_SLOT(i).anchor;
    float away = length(worldPos.xy - anchor.xy);
    if (away >= anchor.w)
        return 1.0;
    float drape = smoothstep(0.5, 0.8, normal.z);
    // Callers without instances name the actor input.
#ifdef LOCAL_SLOT_ACTOR
    if (LOCAL_SLOT_ACTOR)
        drape = 0.0;
#endif
    float offset = worldPos.z - anchor.z;
    // The surface's own share; the feet plane takes the rest.
    float exact = 1.0;
    if (offset >= 0.0)
    {
        // A rug takes the floor's shadow.
        worldPos.z = anchor.z
            + offset * mix(1.0, smoothstep(localShadowFloor * 0.125, localShadowFloor * 0.375, offset), drape);
    }
    else
    {
        // The feet plane drapes over walkable descents.
        exact = mix(1.0, smoothstep(localShadowFloor * 0.5, localShadowFloor * 1.5, -offset - 0.5 * away), drape);
    }
    float lit = 0.0;
    // One call site: the driver inlines every call.
    for (int part = exact < 1.0 ? 0 : 1; part < (exact > 0.0 ? 2 : 1); ++part)
    {
        bool plane = part == 0;
        lit += (plane ? 1.0 - exact : exact)
            * localSlotAt(i, plane ? vec3(worldPos.xy, anchor.z) : worldPos, plane ? -offset : 0.0, normal,
                lightWorld, away);
    }
    return lit;
}

#if @gpuInstanced
// Share of light kept where a caster shades itself.
const float sSelfShadowLit = 0.35;

// Lightens what each caster's shadow covers of itself.
void localSoftenSelf(uint slots, vec3 worldPos)
{
    while (slots != 0u)
    {
        int i = findLSB(slots);
        slots &= slots - 1u;
        vec4 body = LS_SLOT(i).weight;
        // Zero extent names no caster.
        if (body.z <= 0.0)
            continue;
        vec4 anchor = LS_SLOT(i).anchor;
        float rise = worldPos.z - anchor.z;
        float outside = max(length(worldPos.xy - anchor.xy) - body.z, max(-rise, rise - body.w));
        // Other actors stand outside the caster's box.
        float self = 1.0 - smoothstep(0.0, 16.0, outside);
        localSlotLit[i] = mix(localSlotLit[i], mix(sSelfShadowLit, 1.0, localSlotLit[i]), self);
    }
}
#endif

float localReachFade(float x)
{
    x = clamp(x, 0.0, 1.0);
    x = 1.0 - x * x;
    x = 1.0 - x * x;
    return x;
}

// Evaluate the slots of this cluster once.
void localPrepareSlots(vec3 viewPos, vec3 viewNormal)
{
    if (localSlotsReady)
        return;
    localSlotsReady = true;
    vec2 screenCoord = LOCAL_SCREEN;
    uint slots = (1u << uint(clamp(localSlotCount(), 0, sLocalSlots))) - 1u;
    uint live = ~slotGridAt(getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z)) & slots;
    localLiveSlots = live;
    if (live == 0u)
        return;
#ifndef LOCAL_SHADOW_VERTEX
    if (localSlotsRead)
    {
        localReadShares();
        return;
    }
#endif
    vec3 worldPos = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz;
    vec3 normal = mat3(osg_ViewMatrixInverse) * (localFacetKnown ? localFacet : viewNormal);
#ifdef LOCAL_SHADOW_VERTEX
    slots = live;
    while (slots != 0u)
    {
        int i = findLSB(slots);
        slots &= slots - 1u;
#else
    for (int i = 0; i < clamp(localSlotCount(), 0, sLocalSlots); ++i)
    {
        if ((live & (1u << uint(i))) == 0u)
            continue;
#endif
        localSlotLit[i] = 1.0;
        vec3 toSlotLight = LS_SLOT(i).light.xyz - worldPos;
        // A facet turned from the light takes no shadow.
        if (LS_SLOT(i).weight.x != 0.0 && (leafTransmit > 0.0 || dot(normal, toSlotLight) >= 0.0))
            localSlotLit[i] = localSlotShadow(i, worldPos, leafSide(normal, toSlotLight), LS_SLOT(i).light.xyz);
    }
#if @gpuInstanced && !defined(LOCAL_SHADOW_VERTEX)
    // Flag 128 marks an actor instance.
    if ((gpuInstanceFlags & 128) != 0)
        localSoftenSelf(live, worldPos);
#endif
}
#endif

bool localShadowsActive()
{
#if @shadows_enabled
#if @localWorldShadows
    // A mapped light needs no slot.
    if (localWorldCount > 0)
        return true;
#endif
    return localSlotCount() > 0 || gpuLightMasks[0] > 0u;
#else
    return false;
#endif
}

// Lit share of a masked light; slots prepared first.
float localMaskRatio(float mask)
{
    float ratio = 1.0;
#if @shadows_enabled
    if (localSlotCount() == 0 || mask == 0.0)
        return ratio;
    uint slots = uint(mask) & localLiveSlots;
#ifndef LOCAL_SHADOW_VERTEX
    // The pass keys each light by its lowest slot.
    if (localSlotsRead)
        return slots != 0u ? localShareOf(uint(findLSB(uint(mask) & ((1u << uint(sLocalSlots)) - 1u)))) : 1.0;
#endif
    while (slots != 0u)
    {
        int i = findLSB(slots);
        slots &= slots - 1u;
        ratio = min(ratio, localSlotLit[i]);
    }
#endif
    return ratio;
}

float localLightRatio(float mask, vec3 viewPos, vec3 viewNormal, vec3 lightPos)
{
#if @shadows_enabled
    if (localSlotCount() == 0 || mask == 0.0)
        return 1.0;
    localPrepareSlots(viewPos, viewNormal);
#endif
    return localMaskRatio(mask);
}

// Darkening beyond each slot light's contribution; slots prepared first.
vec4 localShadowExtra(vec3 viewPos, vec3 viewNormal)
{
    vec4 extra = vec4(0.0);
#if @shadows_enabled
    if (localLiveSlots == 0u || localShadowReach.x <= 1.0)
        return extra;
#ifndef LOCAL_SHADOW_VERTEX
    // A texel with pairs had its extra written.
    if (localSlotsRead)
        return (localShareWords.x & 31u) != 0u ? texelFetch(localSlotExtra, localShareCoord, 0) : extra;
#endif
    vec3 worldPos = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).xyz;
    vec3 normal = mat3(osg_ViewMatrixInverse) * (localFacetKnown ? localFacet : viewNormal);
    uint slots = localLiveSlots;
    while (slots != 0u)
    {
        int i = findLSB(slots);
        slots &= slots - 1u;
        float blocked = 1.0 - localSlotLit[i];
        if (blocked <= 0.0)
            continue;
        // One light darkens once, at its darkest.
        bool darkest = true;
        uint others = localLiveSlots & ~(1u << uint(i));
        while (others != 0u)
        {
            int j = findLSB(others);
            others &= others - 1u;
            float other = 1.0 - localSlotLit[j];
            if (LS_SLOT(j).color.w == LS_SLOT(i).color.w && (other > blocked || (other == blocked && j < i)))
                darkest = false;
        }
        if (!darkest)
            continue;
        vec4 light = LS_SLOT(i).light;
        vec3 toLight = light.xyz - worldPos;
        float dist = max(length(toLight), 1.0);
        // Grazing surfaces darken like facing ones.
        float facing = smoothstep(-0.6, -0.1, dot(normal, toLight / dist));
        if (facing <= 0.0)
            continue;
#if @localWorldShadows
        // A light its world map hides darkens nothing here.
        uint record = uint(LS_SLOT(i).world.x);
        if (record != 0u)
            blocked *= worldPointLit(record, worldPos, normal);
        if (blocked <= 0.0)
            continue;
#endif
        vec4 att = LS_SLOT(i).attenuation;
        float realAtt = 1.0 / (att.x + att.y * dist + att.z * dist * dist);
        float reachAtt = 1.0 / (att.x + att.y / localShadowReach.y * dist + att.z / localShadowReach.z * dist * dist);
        realAtt *= 1.0 - localReachFade((dist / light.w - 0.75) / 0.25);
        reachAtt *= 1.0 - localReachFade((dist / (light.w * localShadowReach.x) - 0.75) / 0.25);
        extra += vec4(LS_SLOT(i).color.xyz * facing * max(reachAtt - realAtt, 0.0) * blocked, 0.0);
        // The darkest cover bounds the darkening.
        extra.w = max(extra.w, blocked * facing);
    }
#endif
    return extra;
}

#endif

#endif

#endif
