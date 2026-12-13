#version 120

#include "lib/core/vertex.h.glsl"

varying vec4  position;
varying float linearDepth;

#include "shadows_vertex.glsl"
#include "lib/view/depth.glsl"

uniform vec3 nodePosition;
uniform vec3 playerPos;

varying vec3 worldPos;
varying vec2 rippleMapUV;
varying vec3 passViewPos;

#if @waterDisplacement
uniform float osg_SimulationTime;
uniform float rainIntensity;
uniform float waterWaveHeight;
uniform float waterWaveFadeDistance;
uniform bool waterWaveWeather;
uniform bool waterWindEnabled;
uniform float waterWindStrength;
uniform float waterWindTime;
uniform sampler2D waterShoreDepthMap;
uniform bool waterShoreAvailable;
uniform vec2 waterShoreOrigin;
varying vec2 waterWaveSlope;

// The 193x193 field covers three ESM3 cells, with 128-unit LAND spacing.
float shoreWaveAmplitude(vec2 xy, float amplitude)
{
    // Invalid or unavailable depth data must never switch off waves.
    if (!waterShoreAvailable)
        return amplitude;
    vec2 grid = (xy - waterShoreOrigin) / 128.0;
    if (any(lessThan(grid, vec2(0.0))) || any(greaterThan(grid, vec2(192.0))))
        return amplitude;
    vec3 sampleValue = texture2DLod(waterShoreDepthMap, (grid + 0.5) / 193.0, 0.0).rgb;
    if (abs(sampleValue.g * 255.0 - 211.0) > 0.5 || abs(sampleValue.b * 255.0 - 93.0) > 0.5)
        return amplitude;
    float clearance = (sampleValue.r * 255.0 - 128.0) * 2.0;
    // Preserve half the original local amplitude even at zero clearance.
    // With height 40, full unmodified amplitude returns at 60 units depth.
    float fade = smoothstep(0.0, max(36.0, amplitude * 3.0), clearance);
    return amplitude * mix(0.5, 1.0, fade);
}

// World-space phase, independent of the current cell and camera origin.
void addWaterWave(vec2 xy, vec2 direction, float wavelength, float speed,
    float weight, inout float height, inout vec2 slope)
{
    vec2 k = direction * (6.28318530718 / wavelength);
    float waveTime = waterWindEnabled ? waterWindTime : osg_SimulationTime;
    float phase = dot(xy, k) + mod(waveTime * speed, 6.28318530718);
    height += weight * sin(phase);
    slope += weight * cos(phase) * k;
}
#endif

void main(void)
{
    position = gl_Vertex;
    vec3 surfaceNormal = gl_Normal;
#if @waterDisplacement
    vec3 cameraLocal = (gl_ModelViewMatrixInverse * vec4(0.0, 0.0, 0.0, 1.0)).xyz;
    position.xy += cameraLocal.xy;
    vec2 xy = position.xy + nodePosition.xy;
    float r = length(gl_Vertex.xy);
    float fadeStart = waterWaveFadeDistance * 0.45;
    float u = clamp((r - fadeStart) / (waterWaveFadeDistance - fadeStart), 0.0, 1.0);
    float distanceFade = 1.0 - u * u * (3.0 - 2.0 * u);
    float amplitude = waterWaveHeight * 0.5;
    // Keep the logical plane and the rendered surface coherent near the eye.
    float eyeFade = smoothstep(amplitude + 4.0, amplitude + 64.0, abs(cameraLocal.z));
    float weather = waterWindEnabled ? mix(0.20, 1.0, clamp(waterWindStrength, 0.0, 1.0))
        : (waterWaveWeather ? mix(0.55, 1.0, clamp(rainIntensity, 0.0, 1.0)) : 1.0);
    amplitude *= eyeFade * weather;
    float h = 0.0;
    vec2 slope = vec2(0.0);
    addWaterWave(xy, vec2(0.8, 0.6), 860.0, 1.20, 0.50, h, slope);
    addWaterWave(xy, vec2(-0.6, 0.8), 2800.0, 0.62, 0.30, h, slope);
    addWaterWave(xy, vec2(0.28, -0.96), 1400.0, 0.88, 0.20, h, slope);
    vec2 fadeSlope = r > 0.0 ? gl_Vertex.xy / r
        * (-6.0 * u * (1.0 - u) / (waterWaveFadeDistance - fadeStart)) : vec2(0.0);
    float shoreAmplitude = 0.0;
    vec2 shoreGradient = vec2(0.0);
    if (amplitude > 0.0 && distanceFade > 0.0)
    {
        shoreAmplitude = shoreWaveAmplitude(xy, amplitude);
        // Include the gradient of the depth attenuation, without extra
        // texture reads in fully deep or completely flat water.
        if (shoreAmplitude > 0.0 && shoreAmplitude < amplitude)
        {
            shoreGradient.x = (shoreWaveAmplitude(xy + vec2(16.0, 0.0), amplitude)
                - shoreWaveAmplitude(xy - vec2(16.0, 0.0), amplitude)) / 32.0;
            shoreGradient.y = (shoreWaveAmplitude(xy + vec2(0.0, 16.0), amplitude)
                - shoreWaveAmplitude(xy - vec2(0.0, 16.0), amplitude)) / 32.0;
        }
    }
    waterWaveSlope = shoreAmplitude * (slope * distanceFade + h * fadeSlope)
        + h * distanceFade * shoreGradient;
    position.z += shoreAmplitude * h * distanceFade;
    surfaceNormal = normalize(vec3(-waterWaveSlope, 1.0));
#endif
    gl_Position = modelToClip(position);

    worldPos = position.xyz + nodePosition.xyz;
    rippleMapUV = (worldPos.xy - playerPos.xy + (@rippleMapSize * @rippleMapWorldScale / 2.0)) / @rippleMapSize / @rippleMapWorldScale;

    vec4 viewPos = modelToView(position);
    passViewPos = viewPos.xyz;
    linearDepth = getLinearDepth(gl_Position.z, viewPos.z);

    setupShadowCoords(viewPos, normalize((gl_NormalMatrix * surfaceNormal).xyz));
}
