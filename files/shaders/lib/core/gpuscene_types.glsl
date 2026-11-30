struct Instance
{
    vec4 row0;
    vec4 row1;
    vec4 row2;
    vec4 bounds;
    vec4 lod;
    uvec4 meta;
    uvec4 material;
};

struct Batch
{
    uint firstIndex;
    uint indexCount;
    int baseVertex;
    uint firstSlot;
    uint command;
    uint ordered;
    // First drawn after a pipeline hold, as float bits.
    uint born;
    uint bucket;
    uint bucketCommands;
    // Slots per view where fades split, else zero.
    uint slots;
};

struct View
{
    vec4 planes[16];
    vec4 pixelSizeVector;
    vec4 viewPoint;
    vec4 params;
    uvec4 meta;
    mat4 viewProj;
    // A sun cascade's light direction, then its caster pad.
    vec4 sweep;
    // Receiver depth limit, fog depth scale, fog screen margin.
    vec4 receivers;
    // The main view's reach where statics finish fading.
    vec4 fade;
};

struct Placement
{
    vec4 offset;
    uvec4 meta;
};
