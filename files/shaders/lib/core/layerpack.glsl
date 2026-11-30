#ifndef LIB_CORE_LAYERPACK
#define LIB_CORE_LAYERPACK
#if @layerInterlock
#define OPENMW_LAYER_INTERLOCK 1
#define LAYER_COHERENT coherent
#else
#define LAYER_COHERENT
#endif

// Sized types keep unsigned keywords out of classic text.
#extension GL_EXT_shader_explicit_arithmetic_types_int32 : require

// Depth key, scale, flag and coverage sit above the colour.
const uint64_t LAYER_EMPTY = 0xffffffffffffffffUL;
const uint32_t LAYER_ADDITIVE = 256u;
// A fading actor's part; with the additive bit, its body.
const uint32_t LAYER_PART = 512u;
const uint32_t LAYER_BODY = 768u;
// Over colour past one: rgb halved this many times.
const uint32_t LAYER_SCALE_SHIFT = 10u;
const uint32_t LAYER_DEPTH_SHIFT = 12u;
// The additive bit with a scale marks a multiply.
const uint32_t LAYER_MULTIPLY = LAYER_ADDITIVE | (1u << LAYER_SCALE_SHIFT);

// Each pixel's slots, one slot array after another.
layout(buffer_reference, std430, buffer_reference_align = 8) LAYER_COHERENT buffer LayerSlots
{
    uint64_t slots[];
};

// Each pixel's nearest depth-writing fragment, zero for none.
layout(buffer_reference, std430, buffer_reference_align = 4) buffer LayerDepths
{
    uint32_t depths[];
};

// Composited samples, depth samples, then the split flag.
layout(buffer_reference, std430, buffer_reference_align = 4) LAYER_COHERENT buffer LayerMarks
{
    uint32_t marks[];
};

// A stored layer missed samples: composite each sample alone.
const uint32_t LAYER_SPLIT = 65536u;
const uint32_t LAYER_LAST_SHIFT = 17u;
const uint32_t LAYER_COUNT_SHIFT = 20u;
const uint32_t LAYER_SLOT_MASK = 127u << LAYER_LAST_SHIFT;
const uint32_t LAYER_LIMIT_MASK = 255u << 24;

// Composites draw blocks of sixteen pixels a side.
const uint32_t LAYER_BLOCK_SHIFT = 4u;
// One set per water half; later composites share the last.
const uint32_t LAYER_BLOCK_SETS = 2u;

// Nonzero where stores touched a block, sets interleaved.
layout(buffer_reference, std430, buffer_reference_align = 4) buffer LayerBlocks
{
    uint32_t flags[];
};

// Light and optical depth a full stack shed.
layout(buffer_reference, std430, buffer_reference_align = 8) LAYER_COHERENT buffer LayerTails
{
    uint64_t tails[];
};

// Fixed-point steps per unit; integer sums agree in any order.
const float LAYER_TAIL_ONE = 4096.0;

// The depths follow the slot arrays.
LayerDepths layerDepths(LayerSlots slots, uint32_t count, uint32_t pixels)
{
    return LayerDepths(uint64_t(slots) + uint64_t(count) * uint64_t(pixels) * 8ul);
}

// The marks follow the depths.
LayerMarks layerMarks(LayerSlots slots, uint32_t count, uint32_t pixels)
{
    return LayerMarks(uint64_t(layerDepths(slots, count, pixels)) + uint64_t(pixels) * 4ul);
}

// The tails follow the depths and the composite's marks.
LayerTails layerTails(LayerSlots slots, uint32_t count, uint32_t pixels)
{
    return LayerTails(uint64_t(layerDepths(slots, count, pixels)) + uint64_t(pixels) * 8ul);
}

// The block flags follow the tails.
LayerBlocks layerBlocks(LayerSlots slots, uint32_t count, uint32_t pixels)
{
    return LayerBlocks(uint64_t(layerTails(slots, count, pixels)) + uint64_t(pixels) * 16ul);
}

// The flag of the pixel's block in one set.
uint32_t layerBlockFlag(u32vec2 at, uint32_t width, uint32_t bounds)
{
    uint32_t columns = (width + 15u) >> LAYER_BLOCK_SHIFT;
    u32vec2 block = at >> LAYER_BLOCK_SHIFT;
    return (block.y * columns + block.x) * LAYER_BLOCK_SETS + bounds;
}

// Additive colour past one, as E5B9G9R9 packs it.
uint32_t layerPackShared(vec3 colour)
{
    colour = clamp(colour, vec3(0.0), vec3(65408.0));
    float peak = max(max(colour.r, colour.g), colour.b);
    int exponent = max(-16, int(floor(log2(max(peak, 1e-30))))) + 16;
    float scale = exp2(float(exponent - 24));
    if (floor(peak / scale + 0.5) >= 512.0)
    {
        exponent += 1;
        scale *= 2.0;
    }
    u32vec3 mantissa = u32vec3(floor(colour / scale + 0.5));
    return mantissa.r | (mantissa.g << 9) | (mantissa.b << 18) | (uint32_t(exponent) << 27);
}

vec3 layerUnpackShared(uint32_t word)
{
    return vec3(word & 511u, (word >> 9) & 511u, (word >> 18) & 511u) * exp2(float(int(word >> 27) - 24));
}

bool layerMultiplies(uint64_t value)
{
    return (uint32_t(value >> 32) & (LAYER_BODY | (3u << LAYER_SCALE_SHIFT))) == LAYER_MULTIPLY;
}

// A slot's added light, and the alpha it hides with.
vec4 layerColour(uint64_t value)
{
    if ((uint32_t(value >> 32) & LAYER_BODY) == LAYER_ADDITIVE)
        return vec4(layerUnpackShared(uint32_t(value)), 0.0);
    vec4 colour = unpackUnorm4x8(uint32_t(value));
    colour.rgb *= exp2(float((uint32_t(value >> 32) >> LAYER_SCALE_SHIFT) & 3u));
    return vec4(colour.rgb * colour.a, colour.a);
}

#endif
