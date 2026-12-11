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
varying vec2 waterWaveSlope;

// World-space phase, independent of the current cell and camera origin.
void addWaterWave(vec2 xy, vec2 direction, float wavelength, float speed,
    float weight, inout float height, inout vec2 slope)
{
    vec2 k = direction * (6.28318530718 / wavelength);
    float phase = dot(xy, k) + mod(osg_SimulationTime * speed, 6.28318530718);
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
    float weather = waterWaveWeather ? mix(0.55, 1.0, clamp(rainIntensity, 0.0, 1.0)) : 1.0;
    amplitude *= eyeFade * weather;
    float h = 0.0;
    vec2 slope = vec2(0.0);
    addWaterWave(xy, vec2(0.8, 0.6), 860.0, 1.20, 0.50, h, slope);
    addWaterWave(xy, vec2(-0.6, 0.8), 2800.0, 0.62, 0.30, h, slope);
    addWaterWave(xy, vec2(0.28, -0.96), 1400.0, 0.88, 0.20, h, slope);
    vec2 fadeSlope = r > 0.0 ? gl_Vertex.xy / r
        * (-6.0 * u * (1.0 - u) / (waterWaveFadeDistance - fadeStart)) : vec2(0.0);
    waterWaveSlope = amplitude * (slope * distanceFade + h * fadeSlope);
    position.z += amplitude * h * distanceFade;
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
