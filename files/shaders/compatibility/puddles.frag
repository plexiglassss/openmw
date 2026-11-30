#version @glslVersion
#include "lib/core/profile_fragment.glsl"
#include "lib/core/scene.glsl"
#include "lib/core/fragment.h.glsl"
#include "fog.glsl"
#include "lib/light/surface.glsl"

// Screen-space reflections in puddles, over the sky they mirrored.
#if @surfaceWeather

// Ray steps, then halvings that settle on the hit.
const int REFLECT_STEPS = 24;
const int REFLECT_REFINE = 6;
// How far a reflected ray reaches, in units.
const float REFLECT_REACH = 4000.0;
// Blend map rounding leaves terrain marks this far off.
const float MARK_NOISE = 0.05;

// View depth of a stored depth, reverse or not.
float surfaceViewZ(float depth)
{
    return -projectionMatrix[3][2] / (depth + projectionMatrix[2][2]);
}

// View position under a screen point.
vec3 surfaceViewAt(vec2 uv)
{
    float z = surfaceViewZ(sampleOpaqueDepthTex(uv).x);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3((ndc + vec2(projectionMatrix[2][0], projectionMatrix[2][1]))
            / vec2(projectionMatrix[0][0], projectionMatrix[1][1]),
               -1.0)
        * -z;
}

// Screen point of a view position.
vec2 surfaceScreenOf(vec3 viewPos)
{
    vec4 clip = projectionMatrix * vec4(viewPos, 1.0);
    vec2 ndc = clip.xy / clip.w;
    return vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

// The scene along a reflected ray: colour, then confidence.
vec4 surfaceTrace(vec3 origin, vec3 direction)
{
    float previous = 0.0;
    for (int step = 1; step <= REFLECT_STEPS; ++step)
    {
        float along = float(step) / float(REFLECT_STEPS);
        float reach = REFLECT_REACH * along * along;
        vec3 point = origin + direction * reach;
        vec2 uv = surfaceScreenOf(point);
        if (point.z >= -near || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
            return vec4(0.0);
        float scene = surfaceViewZ(sampleOpaqueDepthTex(uv).x);
        // Behind the scene, by no more than a wall's depth.
        float behind = scene - point.z;
        if (behind > 0.0 && behind < 40.0 + 0.1 * reach)
        {
            float low = previous;
            float high = reach;
            for (int halving = 0; halving < REFLECT_REFINE; ++halving)
            {
                float middle = 0.5 * (low + high);
                vec3 probe = origin + direction * middle;
                if (surfaceViewZ(sampleOpaqueDepthTex(surfaceScreenOf(probe)).x) > probe.z)
                    high = middle;
                else
                    low = middle;
            }
            point = origin + direction * high;
            uv = surfaceScreenOf(point);
            behind = surfaceViewZ(sampleOpaqueDepthTex(uv).x) - point.z;
            if (behind > 0.0 && behind < 40.0 + 0.1 * high)
            {
                // Fade toward the screen's edges and the ray's end.
                vec2 edge = min(uv, vec2(1.0) - uv);
                float confidence = smoothstep(0.0, 0.08, min(edge.x, edge.y)) * (1.0 - smoothstep(0.6, 1.0, along));
                return vec4(sampleOpaqueColorTex(uv).rgb, confidence);
            }
        }
        previous = reach;
    }
    return vec4(0.0);
}

void main()
{
#if !@disableNormals
    osg_FragNormal = vec4(0.0);
#endif
    osg_FragColor = vec4(0.0);
    vec2 uv = gl_FragCoord.xy / screenRes;
    vec3 viewPos = surfaceViewAt(uv);
    vec3 away = mat3(osg_ViewMatrixInverse) * viewPos;
    // Derivatives before any fragment of the quad discards.
    float footprint = length(fwidth(away.xy));
    // The forward pass marked its standing water.
    vec4 here = sampleOpaqueColorTex(uv);
    SurfaceWater water = SurfaceWater(0.0, 0.0, 0.0, vec2(0.0), 0.0);
    water.puddle = clamp(here.a - PUDDLE_MARK, 0.0, 1.0);
    if (water.puddle < MARK_NOISE)
        discard;
    // Normal from the neighbour nearer in depth on each axis.
    vec2 texel = 1.0 / screenRes;
    vec3 right = surfaceViewAt(uv + vec2(texel.x, 0.0)) - viewPos;
    vec3 left = viewPos - surfaceViewAt(uv - vec2(texel.x, 0.0));
    vec3 down = surfaceViewAt(uv + vec2(0.0, texel.y)) - viewPos;
    vec3 up = viewPos - surfaceViewAt(uv - vec2(0.0, texel.y));
    vec3 across = abs(right.z) < abs(left.z) ? right : left;
    vec3 along = abs(down.z) < abs(up.z) ? down : up;
    vec3 viewNormal = normalize(cross(along, across));
    if (dot(viewNormal, viewPos) > 0.0)
        viewNormal = -viewNormal;
    float rings = weather.levels.z * water.puddle * (1.0 - smoothstep(1.5, 4.0, footprint));
    if (rings > 0.0)
    {
        vec3 world = away + osg_ViewMatrixInverse[3].xyz;
        // Rain's shelter radius, as the forward pass rings use.
        rings *= surfaceExposure(away, mat3(osg_ViewMatrixInverse) * viewNormal, 3.0);
        water.ripple = surfaceRings(world.xy, rings).xy;
    }
    vec3 film = surfaceNormal(viewNormal, water);
    vec4 scene = surfaceTrace(viewPos + film * 2.0, reflect(normalize(viewPos), film));
    if (scene.a <= 0.0)
        discard;
    // What the puddle mirrored gives way to the ray's hit.
    float weight = min(weather.levels.w * water.puddle, 1.0) * surfaceFresnel(viewPos, film, water) * scene.a;
    vec3 colorScale, colorOffset;
    computeFog(viewPos, length(viewPos), viewPos.z, near, far, colorScale, colorOffset);
    // Near the horizon, the ground stood in for the sky.
    vec3 ground = (1.0 - surfaceOpenSky(viewPos, film)) * (here.rgb - colorOffset);
    osg_FragColor = vec4(weight * ((scene.rgb - surfaceSky(viewPos, film, water)) * colorScale - ground), 0.0);
}
#else
void main()
{
    discard;
}
#endif
