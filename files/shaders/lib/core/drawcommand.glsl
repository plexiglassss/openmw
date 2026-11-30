#ifndef LIB_CORE_DRAW_COMMAND
#define LIB_CORE_DRAW_COMMAND

// Laid out as VkDrawIndexedIndirectCommand.
struct Command
{
    uint count;
    uint instanceCount;
    uint firstIndex;
    int baseVertex;
    uint baseInstance;
};

#endif
