#ifndef OPENMW_ONCE_AERIAL
#define OPENMW_ONCE_AERIAL
// Transmittance kept at a clear fog end.
const float AERIAL_FLOOR = 0.03;
// Perceived metres per game unit.
const float AERIAL_SCALE = 0.1;
// Molecular extinction at sea level, per metre.
const vec3 AERIAL_RAYLEIGH = vec3(5.8e-6, 13.5e-6, 33.1e-6);
// Scale heights in metres: molecules, then aerosols.
const float AERIAL_RAYLEIGH_HEIGHT = 8000.0;
const float AERIAL_MIE_HEIGHT = 1200.0;
// Visibility leaves 5 percent contrast: ln 20.
const float AERIAL_CONTRAST = 2.9957;
// Sharpness of the blend between air and fog.
const float AERIAL_BLEND = 4.0;
// Width of the forward lobe.
const float AERIAL_PHASE = 6.0;
// Weights of a transmittance's luminance.
const vec3 AERIAL_LUMINANCE = vec3(0.2126, 0.7152, 0.0722);

/// Aerosol extinction at sea level, per metre.
float aerialAerosol(float visibility)
{
    float molecules = dot(AERIAL_RAYLEIGH, AERIAL_LUMINANCE);
    return max(AERIAL_CONTRAST / max(visibility, 1.0) - molecules, 0.0);
}

/// Mean density between two altitudes, over sea level's.
float aerialColumn(float from, float to, float height)
{
    float rise = to - from;
    if (abs(rise) < 0.01 * height)
        return exp(-0.5 * (from + to) / height);
    return (exp(-from / height) - exp(-to / height)) * height / rise;
}

/// Clear air's optical depth along a ray, in luminance.
float aerialAir(float altitude, float rise, float path, float visibility)
{
    float from = max(altitude, 0.0) * AERIAL_SCALE;
    float to = max(altitude + rise, 0.0) * AERIAL_SCALE;
    float molecules = dot(AERIAL_RAYLEIGH, AERIAL_LUMINANCE) * aerialColumn(from, to, AERIAL_RAYLEIGH_HEIGHT);
    float aerosols = aerialAerosol(visibility) * aerialColumn(from, to, AERIAL_MIE_HEIGHT);
    return path * AERIAL_SCALE * (molecules + aerosols);
}

/// Density through a horizontal layer, including its cap.
float aerialLayer(float altitude, float rise, float path)
{
    vec2 height = fog.gloom.x * vec2(altitude, altitude + rise);
    float span = height.y - height.x;
    const float limit = -log(4.0);
    float mean;
    if (abs(span) < 1e-3)
        mean = exp(-max(0.5 * (height.x + height.y), limit));
    else
    {
        vec2 integral = 4.0 * min(height - limit, vec2(0.0)) - exp(-max(height, vec2(limit)));
        mean = (integral.y - integral.x) / span;
    }
    return path * mean;
}

/// Weather thickens smoothly beyond the foreground's horizontal layer.
float aerialWeather(float altitude, float rise, float path, float range)
{
    float density = aerialLayer(altitude, rise, path);
    if (path <= 4000.0)
        return density / max(range, 1.0);

    vec2 span = vec2(4000.0, min(path, 16000.0));
    float slope = fog.gloom.x * rise / path;
    const float limit = -log(4.0);
    if (slope != 0.0)
    {
        float split = clamp((limit - fog.gloom.x * altitude) / slope, span.x, span.y);
        vec2 capped = slope > 0.0 ? vec2(span.x, split) : vec2(split, span.y);
        vec2 t = (capped - 4000.0) / 12000.0;
        vec2 integral = t * t * t * (1.0 - 0.5 * t);
        density += 8.0 * 12000.0 * (integral.y - integral.x);
        span = slope > 0.0 ? vec2(split, span.y) : vec2(span.x, split);
    }
    if (span.y > span.x)
    {
        vec2 height = fog.gloom.x * altitude + slope * span;
        if (abs(height.y - height.x) > 1.0)
        {
            // Integrate steep exponential columns without quadrature drift.
            float inverse = 1.0 / (slope * 12000.0);
            vec2 t = (span - 4000.0) / 12000.0;
            vec2 polynomial = t * t * (3.0 - 2.0 * t)
                + inverse * (6.0 * t * (1.0 - t) + inverse * (6.0 - 12.0 * t - 12.0 * inverse));
            vec2 integral = -12000.0 * exp(-height) * inverse * polynomial;
            density += 2.0 * (integral.y - integral.x);
        }
        else
        {
            float halfSpan = 0.5 * (span.y - span.x);
            vec4 at = 0.5 * (span.x + span.y)
                + halfSpan * vec4(-0.86113631, -0.33998104, 0.33998104, 0.86113631);
            vec4 t = (at - 4000.0) / 12000.0;
            vec4 height = max(fog.gloom.x * altitude + slope * at, vec4(limit));
            vec4 shaped = exp(-height) * t * t * (3.0 - 2.0 * t);
            density += 2.0 * halfSpan * dot(shaped, vec4(0.34785485, 0.65214515, 0.65214515, 0.34785485));
        }
    }
    if (path > 16000.0)
    {
        float share = 16000.0 / path;
        density += 2.0 * aerialLayer(altitude + rise * share, rise * (1.0 - share), path - 16000.0);
    }
    return density / max(range, 1.0);
}

/// The weather's fog as a depth, closed at its end.
float aerialFog(float fogValue, float dist, float end, float far)
{
    // Far ridges stay only in clear air.
    float clearness = smoothstep(0.3, 0.45, end / far) * clamp((far - dist) / (0.1 * far), 0.0, 1.0);
    return -log(max(1.0 - fogValue, mix(0.005, AERIAL_FLOOR, clearness)));
}

/// The denser of air and fog, without a kink.
float aerialDepth(float air, float weather)
{
    return pow(pow(air, AERIAL_BLEND) + pow(weather, AERIAL_BLEND), 1.0 / AERIAL_BLEND);
}

/// Each channel's extinction over the luminance's.
vec3 aerialShape(float visibility, float strength)
{
    float aerosols = aerialAerosol(visibility);
    vec3 shape = (AERIAL_RAYLEIGH + aerosols) / (dot(AERIAL_RAYLEIGH, AERIAL_LUMINANCE) + aerosols);
    return mix(vec3(1.0), shape, strength);
}
#endif
