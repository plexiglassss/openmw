#include "lib/light/locationrenderingprofile.glsl"
#if __VERSION__ >= 450
#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"
#endif

void clampLighting(inout vec3 lighting)
{
    if (useLocationProfileClampLighting())
    {
#if __VERSION__ >= 450
        // Keep the weather flash's intentional headroom.
        lighting = clamp(lighting, vec3(0.0), vec3(1.0 + weather.flash.x));
#else
        lighting = clamp(lighting, vec3(0.0), vec3(1.0));
#endif
    }
    else
        lighting = max(lighting, 0.0);
}
