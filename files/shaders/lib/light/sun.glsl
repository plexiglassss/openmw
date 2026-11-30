#ifndef OPENMW_ONCE_SUN
#define OPENMW_ONCE_SUN
#if __VERSION__ >= 450
// The weather's light; zeros keep vanilla's look.
struct WeatherLight
{
    // World xy to each cloud layer's texture, two rows each.
    vec4 cloudAxes[2];
    // Each layer's coordinates at the eye.
    vec4 cloudOrigin;
    // The sun's slope, then the clouds' height over the eye.
    vec4 cloudSun;
    // Each layer's darkest shade.
    vec4 cloudShade;
    // The ambient's gain facing straight up, less one.
    vec4 skyLight;
    // Backlit leaves, sky visibility, falling rain, surface setting.
    vec4 levels;
    // Away from the sun, then the rainbow's strength.
    vec4 rainbow;
    // What exposed surfaces carry: wet, ash, blight, snow.
    vec4 surface;
    // Eye-relative world to the roof map; w marks a map.
    vec4 roofScale;
    vec4 roofOffset;
    // The sky dome's colour, for still water.
    vec4 skyColour;
    // Sun discs, widest texels, weather fade, far discs.
    vec4 sunSoft;
    // Caustic and shaft strengths under sunlit water.
    vec4 water;
    // The bolt's light, its branches' glow, the clouds' glow.
    vec4 flash;
    // Toward the drawn channel's top, then its glow.
    vec4 boltSky;
    // The storm air's colour; zero keeps the violet glow.
    vec4 boltTint;
    uvec2 footprints;
    float footprintEnd;
    float footprintPadding;
    ivec4 surfaceBounds;
    uvec2 surfaceCells;
    uvec2 surfaceCovers;
    // Falloff cap, relief depth, backlit foliage amount.
    vec4 material;
};
#endif
osg_ParamsBegin(SunParams, 2, 20)
osg_Param(DirectionalLight, sun)
#if __VERSION__ >= 450
osg_Param(WeatherLight, weather)
#endif
osg_ParamsEnd
#endif
