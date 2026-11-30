#ifndef OPENMW_ONCE_FOGDEPTH
#define OPENMW_ONCE_FOGDEPTH
// Needs lib/core/scene.glsl, lib/light/fogblock.glsl and lib/light/aerial.glsl.

/// Haze depth at a view depth, then the fog's alone.
vec2 hazeAt(float depth, vec3 ray, float stretch, float rise)
{
    float dist = depth * stretch;
#if @exponentialFog
    float fogValue = 1.0 - exp(-2.0 * max(0.0, dist - fog.start / 2.0) / max(fog.end - fog.start / 2.0, 1.0));
#else
    float fogValue = clamp((dist - fog.start) / max(fog.end - fog.start, 1.0), 0.0, 1.0);
#endif
    float altitude = osg_ViewMatrixInverse[3].z - waterHeight;
    float air = 0.0;
    if (fog.aerial.w > 0.0)
        air = max(fog.aerial.w, 0.0) * aerialAir(altitude, depth * rise, depth * length(ray), fog.visibility);
#if @exponentialFog
    float weather = aerialFog(fogValue, dist, fog.end, far);
#else
    float weather = fog.aerial.w >= 0.0
        ? aerialWeather(altitude, depth * rise, depth * length(ray), fog.end - fog.start)
        : aerialFog(fogValue, dist, fog.end, far);
#endif
    return vec2(aerialDepth(air, weather), weather);
}

/// The view ray through a face point, at unit depth.
vec3 viewRay(vec2 uv)
{
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3((ndc.x + projectionMatrix[2][0]) / projectionMatrix[0][0],
        (ndc.y + projectionMatrix[2][1]) / projectionMatrix[1][1], -1.0);
}
#endif
