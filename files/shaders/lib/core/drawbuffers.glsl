#ifndef LIB_CORE_DRAW_BUFFERS
#define LIB_CORE_DRAW_BUFFERS

#include "lib/core/drawcommand.glsl"

layout(buffer_reference, std430, buffer_reference_align = 4) buffer Commands
{
    Command values[];
};

layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer Spans
{
    uvec2 values[];
};

#endif
