#include "lib/light/struct.glsl"
#include "lib/light/sun.glsl"
#include "lib/core/scene.glsl"

#if @skyBlending
#include "lib/core/fragment.h.glsl"

#endif

struct Fog {
    vec4 color;
    vec4 underwaterColor;
#if __VERSION__ >= 450
    // Sun hue and strength; negative is off.
    vec4 aerial;
#endif
    float start;
    float underwaterStart;
    float end;
    float underwaterEnd;
    float depth;
#if __VERSION__ >= 450
    // Clear air's visibility in perceived metres.
    float visibility;
    // Height falloff, wisp amplitude, sky light, storm share.
    vec4 gloom;
    // Each wisp band's offset in tiles, then its inverse tile.
    vec4 drift[3];
    // Wind direction; z stretches storm sheets across it.
    vec4 wind;
    // The sky's sun in the world, then its storm disc.
    vec4 stormSun;
#endif
};

osg_ParamsBegin(FogParams, 2, 22)
osg_Param(Fog, fog)
osg_ParamsEnd

const vec3 WATER_COLOR = vec3(0.090195, 0.115685, 0.12745);

#if __VERSION__ >= 450 && @aerialPerspective
#include "lib/light/aerial.glsl"
#if @volumetricFog
#include "lib/core/passinputs.glsl"
#include "lib/light/fogvolume.glsl"

layout(set = 2, binding = OSG_PASS_FOG) uniform sampler3D fogVolume;

/// A cubic B-spline across the view from four fetches.
vec4 fogVolumeSample(vec3 at)
{
    vec2 size = vec2(textureSize(fogVolume, 0).xy);
    vec2 coord = at.xy * size - 0.5;
    vec2 index = floor(coord);
    vec2 f = coord - index;
    vec2 w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0;
    vec2 w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0;
    vec2 w3 = f * f * f / 6.0;
    vec2 g0 = w0 + w1;
    vec2 g1 = 1.0 - g0;
    // Each linear fetch weighs two texels exactly.
    vec2 h0 = (index - 0.5 + w1 / g0) / size;
    vec2 h1 = (index + 1.5 + w3 / g1) / size;
    vec4 top = g0.x * textureLod(fogVolume, vec3(h0.x, h0.y, at.z), 0.0) + g1.x * textureLod(fogVolume, vec3(h1.x, h0.y, at.z), 0.0);
    vec4 bottom
        = g0.x * textureLod(fogVolume, vec3(h0.x, h1.y, at.z), 0.0) + g1.x * textureLod(fogVolume, vec3(h1.x, h1.y, at.z), 0.0);
    return g0.y * top + g1.y * bottom;
}

/// Summed light and depth at a view depth.
vec4 fogVolumeAt(float depth, float near, float end, bool water)
{
    float slices = float(textureSize(fogVolume, 0).z);
    float start = fogVolumeNear(near);
    float reach = fogVolumeFar(end, start);
    float slice = water ? fogWaterSliceAt(depth, slices, start, reach) : fogSliceAt(depth, slices, start, reach);
    // Texel k holds the sums at boundary k + 1.
    float w = clamp(slice - 0.5, 0.5, slices - 0.5) / slices;
    return fogVolumeSample(vec3(gl_FragCoord.xy / screenRes, w));
}

/// Half a level of fixed screen noise against banding.
float fogDither()
{
    return (fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5) / 255.0;
}

#if @fogLights
// Local light the fog scatters, summed from the eye.
layout(set = 0, binding = 43) uniform sampler3D fogLightVolume;

/// Local light scattered up to a view depth.
vec3 fogLightAt(float depth, float near, float end)
{
    float slices = float(textureSize(fogLightVolume, 0).z);
    float start = fogVolumeNear(near);
    float reach = fogVolumeFar(end, start);
    float at = fogSliceAt(depth, slices, start, reach);
    float slice = min(floor(at), slices - 1.0);
    vec2 uv = gl_FragCoord.xy / screenRes;
    // Texel k: the sum through slice k, its light's place.
    vec4 behind = textureLod(fogLightVolume, vec3(uv, (slice + 0.5) / slices), 0.0);
    vec3 ahead = slice > 0.0 ? textureLod(fogLightVolume, vec3(uv, (slice - 0.5) / slices), 0.0).rgb : vec3(0.0);
    // The first slice grows from the eye.
    float into = clamp(slice > 0.0 ? at - slice : depth / fogSliceDepth(1.0, slices, start, reach), 0.0, 1.0);
    // Half the slice's light lies before where it sits.
    float middle = clamp(behind.a, 0.02, 0.98);
    float share = into < middle ? 0.5 * into / middle : 0.5 + 0.5 * (into - middle) / (1.0 - middle);
    return mix(ahead, behind.rgb, share);
}
#endif

/// The volume's scale on the sky, its dither in w.
vec4 fogVolumeScale(bool filtered)
{
    // The water hazes its reflection at the surface.
    if (isReflection || (waterEnabled && osg_ViewMatrixInverse[3].z < waterHeight))
        return vec4(1.0, 1.0, 1.0, 0.0);
    vec3 at = vec3(gl_FragCoord.xy / screenRes, 1.0);
    // Unfiltered takes one fetch; the layers match the geometry.
    vec4 volume = filtered ? fogVolumeSample(at) : textureLod(fogVolume, at, 0.0);
    // A negative depth marks no volume.
    if (volume.a < 0.0)
        return vec4(1.0, 1.0, 1.0, 0.0);
    vec3 beta = aerialShape(fog.visibility, fog.aerial.w);
    return vec4(volume.rgb + dot(exp(-volume.a * beta), AERIAL_LUMINANCE), fogDither());
}

/// The sky behind the lit volume.
vec3 fogVolumeSky(vec3 sky)
{
    vec4 scale = fogVolumeScale(true);
    return sky * scale.rgb + scale.w;
}

#if @fogLights
/// Local light the whole volume scatters toward the sky.
vec3 fogLightSky()
{
    vec3 at = vec3(gl_FragCoord.xy / screenRes, 1.0);
    // A negative depth marks no volume.
    if (isReflection || (waterEnabled && osg_ViewMatrixInverse[3].z < waterHeight) || textureLod(fogVolume, at, 0.0).a < 0.0)
        return vec3(0.0);
    return textureLod(fogLightVolume, at, 0.0).rgb;
}
#endif
#endif
#endif

#if __VERSION__ >= 450
void computeFog(vec3 pos, float euclideanDist, float linearDist, float near, float far, out vec3 colorScale, out vec3 colorOffset)
#else
void computeFog(vec3 pos, float euclideanDist, float linearDist, float near, float far, out float colorScale, out vec3 colorOffset)
#endif
{
#if @radialFog
    float dist = euclideanDist;
#else
    float dist = abs(linearDist);
#endif

    bool cameraBelowWater = false;
    bool useWaterDepthFog = false;
    float underwaterFogFactor = 1.0;
    float waterDepth = 0.0;

    if (waterEnabled) {
        vec3 cameraPos = osg_ViewMatrixInverse[3].xyz;
        cameraBelowWater = cameraPos.z < waterHeight;
#if __VERSION__ >= 450
        // A reflection's eye mirrors the viewer's across the water.
        if (isReflection)
            cameraBelowWater = cameraPos.z > waterHeight;
#endif
        if (!cameraBelowWater && !isReflection && !waterSurface) {
            vec3 worldPos = (osg_ViewMatrixInverse * vec4(pos, 1)).xyz;

            if (worldPos.z < waterHeight) {
                useWaterDepthFog = true;
                const float visibility = 2500.0;
                const float depthFade = 0.25;
                waterDepth = dist * clamp((waterHeight - worldPos.z) / (cameraPos.z - worldPos.z), 0.0, 1.0);
                float depthCorrection = sqrt(1.0 + 4.0 * depthFade * depthFade);
                underwaterFogFactor = depthFade * depthFade
                    / (-0.5 * depthCorrection + 0.5 - waterDepth / visibility) + 0.5 * depthCorrection + 0.5;
                underwaterFogFactor = clamp(underwaterFogFactor, 0.0, 1.0);
            }
        }
    }

    vec4 fogColor = cameraBelowWater ? fog.underwaterColor : fog.color;
    float start = cameraBelowWater ? fog.underwaterStart : fog.start;
    float end = cameraBelowWater ? fog.underwaterEnd : fog.end;

    if (fog.depth >= 0.0) {
        start = near * fog.depth + far * (1.0 - fog.depth);
        end = far;
        useWaterDepthFog = false;
    }

    if (useWaterDepthFog)
        dist -= waterDepth;

#if @exponentialFog
    float fogValue = 1.0 - exp(-2.0 * max(0.0, dist - start / 2.0) / (end - start / 2.0));
#else
    float fogValue = clamp((dist - start) * (1.0 / (end - start)), 0.0, 1.0);
#endif
#if __VERSION__ >= 450
    colorScale = vec3(1.0 - fogValue);
#else
    colorScale = 1.0 - fogValue;
#endif
#ifdef ADDITIVE_BLENDING
    colorOffset = vec3(0.0);
#else
    colorOffset = fogColor.xyz * fogValue;
#endif
#if __VERSION__ >= 450 && @aerialPerspective && @volumetricFog && @underwaterShafts && !defined(ADDITIVE_BLENDING)
    // Sunlit shafts scale vanilla's underwater fog along the view.
    if (cameraBelowWater && !isReflection && fog.depth < 0.0 && weather.water.y > 0.0)
    {
        vec4 volume = fogVolumeAt(abs(linearDist), near, end, true);
        // A negative depth marks no volume.
        if (volume.a >= 0.0)
        {
            colorOffset *= volume.rgb / max(1.0 - exp(-volume.a), 1e-3);
            colorOffset += fogDither();
        }
    }
#endif

#if __VERSION__ >= 450 && @aerialPerspective
    // The water hazes its reflection at the surface.
    if (fog.aerial.w >= 0.0 && !cameraBelowWater && !isReflection)
    {
        vec3 ray = mat3(osg_ViewMatrixInverse) * pos;
        // The air ends at the water surface.
        float above = dist / max(dist + waterDepth, 1e-3);
        float altitude = osg_ViewMatrixInverse[3].z - waterHeight;
        float air = fog.aerial.w * aerialAir(altitude, ray.z * above, length(ray) * above, fog.visibility);
#if @exponentialFog
        float weatherDepth = aerialFog(fogValue, dist, end, far);
#else
        float weatherDepth = aerialWeather(altitude, ray.z * above, length(ray) * above, end - start);
#endif
        float depth = aerialDepth(air, weatherDepth);
        vec3 beta = aerialShape(fog.visibility, fog.aerial.w);
        colorScale = exp(-depth * beta);
#ifndef ADDITIVE_BLENDING
        float kept = dot(colorScale, AERIAL_LUMINANCE);
        vec3 toSun = normalize(mat3(osg_ViewMatrixInverse) * sun.position.xyz);
        float lobe = pow(max(dot(normalize(ray), toSun), 0.0), AERIAL_PHASE);
        vec3 base = fogColor.xyz;
#if @skyBlending
        // The haze in a direction is the sky there.
        base = sampleSkyColor(gl_FragCoord.xy / screenRes);
#endif
#if @volumetricFog && @fogGloom
        // Storm dust takes the weather's own fog colour.
        base = mix(base, fogColor.xyz, fog.gloom.w);
#endif
        // The lobe fades where the sky takes over.
        vec3 haze = base * (1.0 + fog.aerial.xyz * (lobe * kept));
        // Only the surface reddens, not the haze.
        colorOffset = haze * (1.0 - kept);
#endif
#if @volumetricFog
#if @radialFog
        float travelled = euclideanDist;
#else
        float travelled = abs(linearDist);
#endif
        // Water depth shortens the fog path; so does the read.
        float viewDepth = abs(linearDist) * dist / max(travelled, 1e-3);
        vec4 volume = fogVolumeAt(viewDepth, near, end, false);
        // A negative depth marks no volume.
        if (volume.a >= 0.0)
        {
            float reach = fogVolumeFar(end, fogVolumeNear(near));
#if @fogGloom
            // Past the volume the closed form adds what lies beyond.
            float total = volume.a;
            if (viewDepth > reach)
            {
                float share = reach / viewDepth;
#if @exponentialFog
                float edge = dist * share;
                float edgeFog = 1.0 - exp(-2.0 * max(0.0, edge - start / 2.0) / (end - start / 2.0));
                float edgeWeather = aerialFog(edgeFog, edge, end, far);
#else
                float edgeWeather = aerialWeather(altitude, ray.z * above * share, length(ray) * above * share, end - start);
#endif
                float edgeAir = fog.aerial.w
                    * aerialAir(altitude, ray.z * above * share, length(ray) * above * share, fog.visibility);
                total += max(depth - aerialDepth(edgeAir, edgeWeather), 0.0);
            }
#else
            // Past the volume the closed form continues.
            float total = viewDepth > reach ? max(depth, volume.a) : volume.a;
#endif
            colorScale = exp(-total * beta);
#ifndef ADDITIVE_BLENDING
            float entered = dot(exp(-volume.a * beta), AERIAL_LUMINANCE);
            colorOffset = haze * (volume.rgb + entered - dot(colorScale, AERIAL_LUMINANCE));
            colorOffset += fogDither();
#endif
        }
#endif
    }
#if @volumetricFog && @fogLights && !defined(ADDITIVE_BLENDING)
    // Local lights scatter in interiors too.
    if (!cameraBelowWater && !isReflection)
    {
#if @radialFog
        float lightPath = euclideanDist;
#else
        float lightPath = abs(linearDist);
#endif
        colorOffset += fogLightAt(abs(linearDist) * dist / max(lightPath, 1e-3), near, end);
    }
#endif
#endif

    if (useWaterDepthFog) {
#if __VERSION__ >= 450
        // The haze dims the water colour too.
        vec3 hazeScale = colorScale;
#endif
        colorScale *= 1.0 - underwaterFogFactor;
#ifndef ADDITIVE_BLENDING
#if __VERSION__ >= 450
        colorOffset += WATER_COLOR * length(sun.ambient.xyz) * underwaterFogFactor * hazeScale;
#else
        colorOffset += WATER_COLOR * length(sun.ambient.xyz) * underwaterFogFactor * (1.0 - fogValue);
#endif
#endif
    }

#if @skyBlending
#if __VERSION__ >= 450
    // Beyond the far plane, no fade.
    if (!cameraBelowWater && !isReflection && skyBlendingStart < far) {
#else
    if (!cameraBelowWater && !isReflection) {
#endif
        float fadeValue = clamp((far - dist) / (far - skyBlendingStart), 0.0, 1.0);
        fadeValue *= fadeValue;
        colorScale *= fadeValue;
#ifndef ADDITIVE_BLENDING
        colorOffset = colorOffset * fadeValue + sampleSkyColor(gl_FragCoord.xy / screenRes) * (1.0 - fadeValue);
#if __VERSION__ >= 450 && @aerialPerspective && @volumetricFog
        // Distant pixels fade into the sky the volume shades.
        if (fadeValue < 1.0)
        {
            vec3 skyColor = sampleSkyColor(gl_FragCoord.xy / screenRes);
            colorOffset += (fogVolumeSky(skyColor) - skyColor) * (1.0 - fadeValue);
#if @fogLights
            colorOffset += fogLightSky() * (1.0 - fadeValue);
#endif
        }
#endif
#endif
    }
#endif
}

vec4 applyFogAtDist(vec4 color, vec3 pos, float euclideanDist, float linearDist, float near, float far)
{
#if __VERSION__ >= 450 && (!@aerialPerspective || !@volumetricFog || !@fogLights)
#if @radialFog
    float dist = euclideanDist;
#else
    float dist = abs(linearDist);
#endif
#if @exponentialFog
    float clearEnd = fog.start * 0.5;
#else
    float clearEnd = fog.start;
#endif
    bool clearAir = fog.depth < 0.0 && fog.end > fog.start && dist <= clearEnd;
#if @aerialPerspective
    clearAir = clearAir && fog.aerial.w < 0.0;
#endif
#if @skyBlending
    clearAir = clearAir && (isReflection || skyBlendingStart >= far || dist <= skyBlendingStart);
#endif
    if (clearAir && waterEnabled)
    {
        float cameraHeight = osg_ViewMatrixInverse[3].z;
        bool below = isReflection ? cameraHeight > waterHeight : cameraHeight < waterHeight;
        clearAir = !below && (isReflection || waterSurface
            || (osg_ViewMatrixInverse * vec4(pos, 1.0)).z >= waterHeight);
    }
    if (clearAir)
        return color;
#endif
#if __VERSION__ >= 450
    vec3 colorScale;
#else
    float colorScale;
#endif
    vec3 colorOffset;
    computeFog(pos, euclideanDist, linearDist, near, far, colorScale, colorOffset);
    color.xyz = color.xyz * colorScale + colorOffset;
    return color;
}

vec4 applyFogAtPos(vec4 color, vec3 pos, float near, float far)
{
    return applyFogAtDist(color, pos, length(pos), pos.z, near, far);
}
