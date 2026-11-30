#ifndef LIB_CORE_LAYERS
#define LIB_CORE_LAYERS

// Each pixel keeps its nearest blended fragments.
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#if @layerCoverage == 1
#extension GL_ARB_post_depth_coverage : require
layout(post_depth_coverage) in;
#endif
// Hidden fragments must never reach the slots.
layout(early_fragment_tests) in;

#include "lib/core/layerpack.glsl"
#if @layerInterlock
#extension GL_KHR_memory_scope_semantics : require
#extension GL_ARB_fragment_shader_interlock : require
layout(pixel_interlock_ordered) in;
#endif

layout(push_constant) uniform LayerParams
{
    LayerSlots slots;
    uint32_t width;
    uint32_t pixels;
    // Zero keeps all, one the water's far side, two near.
    int side;
    uint32_t count;
    // The block flags the next composite reads.
    uint32_t bounds;
    uint32_t samples;
} layerParams;

// Reverse depth, flipped so the nearest sorts lowest.
uint32_t layerDepthKey(float depth)
{
    uint32_t bits = min(floatBitsToUint(max(depth, 0.0)), 0x3f800000u);
    return (0x3f800000u - bits) >> 10;
}

// This round's side of the water plane.
bool layerSide(vec3 viewPos)
{
    if (layerParams.side == 0)
        return true;
    float camera = osg_ViewMatrixInverse[3].z;
    float height = (osg_ViewMatrixInverse * vec4(viewPos, 1.0)).z;
    bool far = (camera >= waterHeight) != (height >= waterHeight);
    return far == (layerParams.side == 1);
}

// Triangle edge halves: equal bits, disjoint samples.
bool layerHalves(uint64_t a, uint64_t b)
{
    uint64_t coverage = uint64_t(255u) << 32;
    return ((a ^ b) & ~coverage) == 0ul && (a & b & coverage) == 0ul;
}

// Sums a shed layer as haze behind the stack.
void layerSpill(uint64_t value, uint32_t pixel)
{
    // A multiply's blend already scaled the scene.
    if (layerMultiplies(value))
        return;
    vec4 colour = layerColour(value);
    float depth = -log(max(1.0 - colour.a, 1.0 / 4096.0));
    // A haze slice emits its colour per optical depth.
    vec3 light = colour.a > 0.0 ? colour.rgb * (depth / colour.a) : colour.rgb;
    // Whole steps per sample keep joined halves' sums equal.
    u32vec4 unit = u32vec4(min(vec4(light, depth), vec4(64.0)) * LAYER_TAIL_ONE + 0.5);
    u32vec4 sums = unit * uint32_t(bitCount(uint32_t(value >> 32) & 255u));
    LayerTails tails = layerTails(layerParams.slots, layerParams.count, layerParams.pixels);
    if (sums.r + sums.g != 0u)
        atomicAdd(tails.tails[pixel * 2u], uint64_t(sums.r) | (uint64_t(sums.g) << 32));
    atomicAdd(tails.tails[pixel * 2u + 1u], uint64_t(sums.b) | (uint64_t(sums.a) << 32));
}

// Marks the pixel's block for the next composite.
void layerBound(u32vec2 at)
{
    LayerBlocks blocks = layerBlocks(layerParams.slots, layerParams.count, layerParams.pixels);
    blocks.flags[layerBlockFlag(at, layerParams.width, layerParams.bounds)] = 1u;
}

// Bounds the pixel and records depth; false off this side.
bool layerMark(vec3 viewPos, out uint32_t pixel, out uint64_t last)
{
    pixel = 0u;
    last = LAYER_EMPTY;
    if (!layerSide(viewPos))
        return false;
    u32vec2 at = u32vec2(gl_FragCoord.xy);
    pixel = at.y * layerParams.width + at.x;
    // A stored slot means this round already bounded the pixel.
#if @layerInterlock
    LayerMarks marks = layerMarks(layerParams.slots, layerParams.count, layerParams.pixels);
    uint32_t meta = marks.marks[pixel];
    uint32_t farthest = (meta >> LAYER_LAST_SHIFT) & 7u;
    uint32_t count = (meta >> LAYER_COUNT_SHIFT) & 15u;
    if (count == layerParams.count)
        last = layerParams.slots.slots[farthest * layerParams.pixels + pixel];
    if (count == 0u)
        layerBound(at);
#else
    last = layerParams.slots.slots[(layerParams.count - 1u) * layerParams.pixels + pixel];
    if (last == LAYER_EMPTY && layerParams.slots.slots[pixel] == LAYER_EMPTY)
        layerBound(at);
#endif
#if @layerDepth
    // As blending would, clear texels write depth too.
    LayerDepths depths = layerDepths(layerParams.slots, layerParams.count, layerParams.pixels);
    atomicMax(depths.depths[pixel], floatBitsToUint(gl_FragCoord.z));
#endif
    return true;
}

// What layerStore does for a fragment too clear to store.
#if @layerInterlock
void layerClear(vec3 viewPos)
{
    if (!layerSide(viewPos))
        return;
    u32vec2 at = u32vec2(gl_FragCoord.xy);
    layerBound(at);
#if @layerDepth
    LayerDepths depths = layerDepths(layerParams.slots, layerParams.count, layerParams.pixels);
    atomicMax(depths.depths[at.y * layerParams.width + at.x], floatBitsToUint(gl_FragCoord.z));
#endif
}
#else
void layerClear(vec3 viewPos)
{
    uint32_t pixel;
    uint64_t last;
    layerMark(viewPos, pixel, last);
}
#endif

#if @layerInterlock
uint64_t layerInsert(uint64_t value, uint32_t pixel)
{
    uint64_t shed = LAYER_EMPTY;
    LayerMarks marks = layerMarks(layerParams.slots, layerParams.count, layerParams.pixels);
    uint32_t meta = marks.marks[pixel];
    uint32_t farthest = (meta >> LAYER_LAST_SHIFT) & 7u;
    uint32_t count = (meta >> LAYER_COUNT_SHIFT) & 15u;
    uint64_t last = count > 0u ? layerParams.slots.slots[farthest * layerParams.pixels + pixel] : 0ul;
    if ((uint32_t(value >> 32) & 255u) != (1u << layerParams.samples) - 1u)
    {
        for (uint32_t i = 0u; i < count; ++i)
        {
            uint32_t index = i * layerParams.pixels + pixel;
            uint64_t old = layerParams.slots.slots[index];
            if (layerHalves(old, value))
            {
                uint64_t joined = old | value;
                layerParams.slots.slots[index] = joined;
                if (joined > last)
                    atomicExchange(marks.marks[pixel], (meta & ~LAYER_SLOT_MASK)
                        | (i << LAYER_LAST_SHIFT) | (count << LAYER_COUNT_SHIFT));
                return LAYER_EMPTY;
            }
        }
    }
    if (count < layerParams.count)
    {
        layerParams.slots.slots[count * layerParams.pixels + pixel] = value;
        if (value > last)
        {
            last = value;
            farthest = count;
        }
        ++count;
    }
    else
    {
        if (value >= last)
        {
            return value;
        }
        shed = last;
        layerParams.slots.slots[farthest * layerParams.pixels + pixel] = value;
        last = value;
        for (uint32_t i = 0u; i < count; ++i)
        {
            uint64_t old = layerParams.slots.slots[i * layerParams.pixels + pixel];
            if (old > last)
            {
                last = old;
                farthest = i;
            }
        }
    }
    uint32_t limit = count == layerParams.count
        ? min((uint32_t(last >> (32u + LAYER_DEPTH_SHIFT)) + 511u) >> 9, 255u) : 0u;
    atomicExchange(marks.marks[pixel], (meta & ~(LAYER_SLOT_MASK | LAYER_LIMIT_MASK))
        | (farthest << LAYER_LAST_SHIFT) | (count << LAYER_COUNT_SHIFT) | (limit << 24));
    return shed;
}

// A rounded bound can shed fragments without entering the interlock.
bool layerSkip(uint64_t value, vec3 viewPos)
{
    if (!layerSide(viewPos))
        return true;
    if (value == LAYER_EMPTY)
        return false;
    u32vec2 at = u32vec2(gl_FragCoord.xy);
    uint32_t pixel = at.y * layerParams.width + at.x;
    LayerMarks marks = layerMarks(layerParams.slots, layerParams.count, layerParams.pixels);
    uint32_t meta = atomicLoad(marks.marks[pixel],
        gl_ScopeDevice, gl_StorageSemanticsNone, gl_SemanticsRelaxed);
    uint32_t limit = meta >> 24;
    if (limit == 0u || limit == 255u
        || uint32_t(value >> (32u + LAYER_DEPTH_SHIFT)) <= (limit << 9))
        return false;
#if @layerDepth
    LayerDepths depths = layerDepths(layerParams.slots, layerParams.count, layerParams.pixels);
    atomicMax(depths.depths[pixel], floatBitsToUint(gl_FragCoord.z));
#endif
    layerSpill(value, pixel);
    return true;
}

#endif

// Packs colour, depth and sample coverage.
uint64_t layerValue(vec4 colour)
{
#if @orderIndependent == 2
    colour.rgb *= colour.a;
#endif
#if @orderIndependent == 1
    float weight = colour.a;
#elif @orderIndependent == 4
    vec3 change = abs(colour.rgb - vec3(1.0));
    float weight = max(max(change.r, change.g), change.b);
#else
    float weight = max(max(colour.r, colour.g), colour.b);
#endif
    // A layer that changes nothing takes no slot.
    if (weight < 0.5 / 255.0)
        return LAYER_EMPTY;
#if @orderIndependent == 1
    // The scene target is float; keep colour up to eight.
    float peak = max(max(colour.r, colour.g), colour.b);
    uint32_t scale = peak > 1.0 ? min(uint32_t(ceil(log2(peak))), 3u) : 0u;
    uint32_t word = packUnorm4x8(vec4(colour.rgb * exp2(-float(scale)), colour.a));
#else
    // Light and factors keep their range past one.
    uint32_t word = layerPackShared(colour.rgb);
#endif
#if @layerCoverage == 2
    uint32_t mine = 1u << uint32_t(gl_SampleID);
#else
    uint32_t mine = uint32_t(gl_SampleMaskIn[0]) & 255u;
#endif
    uint32_t high = (layerDepthKey(gl_FragCoord.z) << LAYER_DEPTH_SHIFT) | mine;
#if @orderIndependent == 1
    high |= scale << LAYER_SCALE_SHIFT;
#if @fadeBlend
    // The resolve fades the body by its parts in front.
#if defined(FORCE_OPAQUE) && FORCE_OPAQUE
    high |= LAYER_BODY;
#else
    high |= LAYER_PART;
#endif
#endif
#elif @orderIndependent == 4
    high |= LAYER_MULTIPLY;
#else
    high |= LAYER_ADDITIVE;
#endif
    return (uint64_t(high) << 32) | uint64_t(word);
}

#if @layerInterlock
// Stores the fragment and returns any overflow.
uint64_t layerStore(uint64_t value, vec3 viewPos)
{
    uint32_t pixel;
    uint64_t last;
    if (!layerMark(viewPos, pixel, last) || value == LAYER_EMPTY)
        return LAYER_EMPTY;
    uint32_t mine = uint32_t(value >> 32) & 255u;
    // A partial layer needs the composite per sample.
    if (mine != (1u << layerParams.samples) - 1u)
    {
        LayerMarks marks = layerMarks(layerParams.slots, layerParams.count, layerParams.pixels);
        // Reading first spares most atomics.
        if ((marks.marks[pixel] & LAYER_SPLIT) == 0u)
            atomicOr(marks.marks[pixel], LAYER_SPLIT);
    }
    if ((last >> (32u + LAYER_DEPTH_SHIFT)) < (value >> (32u + LAYER_DEPTH_SHIFT)))
        return value;
    return layerInsert(value, pixel);
}

#else
void layerStore(vec4 colour, vec3 viewPos)
{
    uint32_t pixel;
    uint64_t last;
    if (!layerMark(viewPos, pixel, last))
        return;
    uint64_t value = layerValue(colour);
    if (value == LAYER_EMPTY)
        return;
    uint32_t mine = uint32_t(value >> 32) & 255u;
    // A partial layer needs the composite per sample.
    if (mine != (1u << layerParams.samples) - 1u)
    {
        LayerMarks marks = layerMarks(layerParams.slots, layerParams.count, layerParams.pixels);
        // Reading first spares most atomics.
        if ((marks.marks[pixel] & LAYER_SPLIT) == 0u)
            atomicOr(marks.marks[pixel], LAYER_SPLIT);
    }
    // Depths only shrink, so a nearer full stack sheds this.
    if ((last >> (32u + LAYER_DEPTH_SHIFT)) < (value >> (32u + LAYER_DEPTH_SHIFT)))
    {
        layerSpill(value, pixel);
        return;
    }
    for (uint32_t i = 0u; i < layerParams.count; ++i)
    {
        uint64_t old = atomicMin(layerParams.slots.slots[i * layerParams.pixels + pixel], value);
        if (old == LAYER_EMPTY)
        {
            value = LAYER_EMPTY;
            break;
        }
        uint64_t kept = min(old, value);
        value = max(old, value);
        // Equal halves join, also after another half joined.
        for (uint32_t tries = 0u; tries < 8u && layerHalves(kept, value); ++tries)
        {
            uint64_t seen = atomicCompSwap(layerParams.slots.slots[i * layerParams.pixels + pixel], kept, kept | value);
            if (seen == kept)
                value = LAYER_EMPTY;
            kept = seen;
        }
        if (value == LAYER_EMPTY)
            break;
    }
    if (value == LAYER_EMPTY)
        return;
    layerSpill(value, pixel);
}
#endif

#endif
