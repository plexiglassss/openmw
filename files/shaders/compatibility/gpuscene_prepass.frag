#version @glslVersion

#if __VERSION__ >= 450 && @gpuInstanced
#define OPENMW_NO_COLOR_OUTPUT
#include "lib/core/profile_fragment.glsl"
#include "lib/util/dither.glsl"
#define SLOT_SURFACE_OUTPUT
#include "lib/light/slotsurface.glsl"

// Masked surfaces skip the write: no live slots.
layout(constant_id = 7) const bool slotWrites = true;
osg_VaryingFlat(int, gpuInstanceFlags)
osg_VaryingFlat(int, gpuFade)
osg_Varying(vec3, passViewPos)
#endif

void main()
{
#if __VERSION__ >= 450 && @gpuInstanced
    // Flag 128 marks an actor instance.
    if (slotWrites)
        writeSlotSurface(passViewPos, (gpuInstanceFlags & 128) != 0, false);
    // A fading static leaves holes the colour pass keeps.
    int kept = staticFadeMask(gl_FragCoord.xy, gpuFade, fadeSamples);
    if (kept == 0)
        discard;
    gl_SampleMask[0] = kept;
#endif
}
