#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <tuple>
#include <vector>

#include <osg/Matrixd>
#include <osg/Vec2d>
#include <osg/Vec3d>
#include <osg/Vec3f>
#include <osg/Vec3i>
#include <osg/Vec4d>

#include <gtest/gtest.h>

namespace
{
    /// A host mirror of lib/light/fogvolume.glsl.
    constexpr float sVolumeFar = 8192.f;
    constexpr float sVolumeNear = 64.f;
    /// The fill's forward scattering.
    constexpr double sPhaseG = 0.2;
    const osg::Vec3f sExtinction(0.87f, 1.02f, 1.18f);
    const osg::Vec3f sLuminance(0.2126f, 0.7152f, 0.0722f);

    float volumeNear(float near)
    {
        return std::max(near, sVolumeNear);
    }

    float volumeFar(float end, float near)
    {
        return std::max(std::min(end, sVolumeFar), 2.f * near);
    }

    /// gpuscene_fogfill.comp's phase.
    double phase(double cosine)
    {
        const double square = sPhaseG * sPhaseG;
        return (1.0 - square) / std::pow(1.0 + square - 2.0 * sPhaseG * cosine, 1.5);
    }

    float sliceDepth(float slice, float slices, float near, float far)
    {
        return near * std::pow(far / near, slice / slices);
    }

    float sliceAt(float depth, float slices, float near, float far)
    {
        return slices * std::log(std::max(depth, near) / near) / std::log(far / near);
    }

    /// Luminance of the split transmittance.
    double transmittance(double depth, double strength)
    {
        double sum = 0;
        for (int channel = 0; channel < 3; ++channel)
            sum += sLuminance[channel] * std::exp(-depth * (1.0 + (sExtinction[channel] - 1.0) * strength));
        return sum;
    }

    /// Minus the transmittance's slope in depth.
    double attenuation(double depth, double strength)
    {
        double sum = 0;
        for (int channel = 0; channel < 3; ++channel)
        {
            const double beta = 1.0 + (sExtinction[channel] - 1.0) * strength;
            sum += sLuminance[channel] * beta * std::exp(-depth * beta);
        }
        return sum;
    }

    struct Sums
    {
        double mLight = 0;
        double mDepth = 0;
    };

    /// gpuscene_fogintegrate.comp's column, front to back.
    Sums integrate(const std::vector<double>& light, const std::vector<double>& thickness, double strength)
    {
        Sums sums;
        double before = 1;
        for (std::size_t slice = 0; slice < light.size(); ++slice)
        {
            sums.mDepth += thickness[slice];
            const double after = transmittance(sums.mDepth, strength);
            sums.mLight += light[slice] * (before - after);
            before = after;
        }
        return sums;
    }

    /// The same light by the midpoint rule.
    template <class Density, class Light>
    Sums numeric(const Density& density, const Light& light, double near, double far, double strength)
    {
        constexpr int steps = 1 << 20;
        const double span = (far - near) / steps;
        Sums sums;
        for (int step = 0; step < steps; ++step)
        {
            const double at = near + (step + 0.5) * span;
            const double sigma = density(at);
            const double middle = sums.mDepth + 0.5 * sigma * span;
            sums.mLight += light(at) * sigma * attenuation(middle, strength) * span;
            sums.mDepth += sigma * span;
        }
        return sums;
    }

    /// One column of cells, the first from the eye.
    template <class Density, class Light>
    Sums sliced(const Density& density, const Light& light, float near, float far, int slices, double strength)
    {
        std::vector<double> lights;
        std::vector<double> thickness;
        for (int slice = 0; slice < slices; ++slice)
        {
            const double front
                = slice == 0 ? 0.0 : sliceDepth(static_cast<float>(slice), static_cast<float>(slices), near, far);
            const double back = sliceDepth(static_cast<float>(slice + 1), static_cast<float>(slices), near, far);
            const double middle = sliceDepth(static_cast<float>(slice) + 0.5f, static_cast<float>(slices), near, far);
            // The fill takes the slice's whole depth.
            double depth = 0;
            constexpr int parts = 256;
            for (int part = 0; part < parts; ++part)
                depth += density(front + (part + 0.5) * (back - front) / parts) * (back - front) / parts;
            thickness.push_back(depth);
            lights.push_back(light(middle));
        }
        return integrate(lights, thickness, strength);
    }

    /// lib/light/util.glsl's attenuation, linear as vanilla sets it.
    double lightAttenuation(double dist, double radius)
    {
        const double linear = 3.0 / radius;
        double fade = std::clamp((dist / radius - 0.75) / 0.25, 0.0, 1.0);
        fade = 1.0 - fade * fade;
        return fade * fade / (linear * dist);
    }

    /// One light off the column's axis.
    struct AxisLight
    {
        double mDepth;
        double mOffset;
        double mRadius;
    };

    /// The glow's core and its sphere's mean, as the fill.
    struct Glow
    {
        double mCore;
        double mMean;
    };

    /// The host's energy term, as gpuscenevk.cpp.
    double glowEnergy(double scale)
    {
        const double core = 0.125 * scale;
        constexpr int steps = 256;
        double sum = 0;
        for (int step = 0; step < steps; ++step)
        {
            const double at = (step + 0.5) / steps;
            double fade = std::clamp((at - 0.75) / 0.25, 0.0, 1.0);
            fade = 1.0 - fade * fade;
            sum += at * fade * fade / (at * at + core * core);
        }
        return sum / steps / (1.0 - core * std::atan(1.0 / core));
    }

    /// @param scale The glow radius setting.
    Glow glow(double radius, double scale = 1.0)
    {
        const double core = radius * 0.125 * scale;
        return { core,
            glowEnergy(scale) / glowEnergy(1.0) * 3.0 * (radius - core * std::atan(radius / core))
                / std::pow(radius, 3.0) };
    }

    /// The glow at one axis point, clamped at spread.
    double lightScatter(const AxisLight& light, double depth, double spread)
    {
        const double along = light.mDepth - depth;
        const double dist = std::sqrt(along * along + light.mOffset * light.mOffset);
        if (dist >= light.mRadius)
            return 0.0;
        // Inverse square, the sphere's energy preserved.
        const auto [core, mean] = glow(light.mRadius);
        const double at = std::max(dist, spread);
        const double focus = 1.0 / ((at * at + core * core) * mean);
        return lightAttenuation(at, light.mRadius) * phase(along / std::max(dist, 1e-4)) * focus;
    }

    /// A light's glow over an axis cell, and where.
    struct CellLight
    {
        double mLight = 0;
        double mAt = 0;
    };

    /// gpuscene_fogfill.comp's closed form along the ray, slices deepening by growth.
    CellLight cellScatter(const AxisLight& light, double front, double back, double growth, double scale = 1.0)
    {
        const double spread = 0.25 * growth * std::max(light.mDepth, static_cast<double>(sVolumeNear));
        const double middle = 0.5 * (front + back);
        const double centre = std::hypot(light.mDepth - middle, light.mOffset);
        if (centre >= light.mRadius)
            return {};
        const double dist = std::max(centre, spread);
        const auto [core, mean] = glow(light.mRadius, scale);
        // Four cell lengths away one centre sample holds.
        const double nearest = std::hypot(light.mDepth - std::clamp(light.mDepth, front, back), light.mOffset);
        if (nearest > 4.0 * (back - front))
            return { lightAttenuation(dist, light.mRadius) * phase((light.mDepth - middle) / dist)
                    / ((dist * dist + core * core) * mean),
                middle };
        const double falloff = dist * lightAttenuation(dist, light.mRadius);
        const double off = std::max(light.mOffset, spread);
        const double wide = std::sqrt(off * off + core * core);
        const auto primitive = [&](double depth) {
            const double along = depth - light.mDepth;
            const double square = along * along + off * off;
            // The kernel, its cosine and its depth moment.
            const double q = core * along / (wide * std::sqrt(square));
            return std::array<double, 3>{ std::atanh(q) / (wide * core),
                std::log(square / (square + core * core)) / (-2.0 * core * core),
                std::atan(std::sqrt(square) / core) / core };
        };
        const std::array<double, 3> low = primitive(front);
        const std::array<double, 3> split = primitive(std::clamp(light.mDepth, front, back));
        const std::array<double, 3> high = primitive(back);
        // Each side of the light takes its own cosine.
        const auto side = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
            const double part = b[0] - a[0];
            return part * phase(std::clamp((b[1] - a[1]) / std::max(part, 1e-30), -1.0, 1.0));
        };
        const double sum = high[0] - low[0];
        return { falloff * (side(low, split) + side(split, high)) / ((back - front) * mean),
            light.mDepth + (high[2] - low[2]) / sum };
    }

    /// The lit share of the medium, as the integrate.
    constexpr double sLightStrength = 0.35;

    /// The fill and integrate of one light in constant density.
    double slicedLight(const AxisLight& light, double sigma, float near, float far, int slices, double scale = 1.0)
    {
        double sum = 0;
        for (int slice = 0; slice < slices; ++slice)
        {
            const float count = static_cast<float>(slices);
            const double front = slice == 0 ? 0.0 : sliceDepth(static_cast<float>(slice), count, near, far);
            const double back = sliceDepth(static_cast<float>(slice + 1), count, near, far);
            // The medium's density, seen through the fog.
            const double seen = 0.5 * (std::exp(-sigma * front) + std::exp(-sigma * back));
            const double growth = std::pow(far / near, 1.0 / slices) - 1.0;
            sum += cellScatter(light, front, back, growth, scale).mLight * sLightStrength * sigma * (back - front)
                * seen;
        }
        return sum;
    }

    /// fog.glsl's share of a slice's light before a point.
    double lightShare(double into, double middle)
    {
        middle = std::clamp(middle, 0.02, 0.98);
        return into < middle ? 0.5 * into / middle : 0.5 + 0.5 * (into - middle) / (1.0 - middle);
    }

    TEST(FogVolume, maps_the_slices_exactly_at_both_ends)
    {
        for (const auto& [plane, end, slices] :
            { std::tuple(1.f, 40960.f, 64.f), std::tuple(2.f, 5734.f, 48.f), std::tuple(100.f, 8192.f, 96.f) })
        {
            const float near = volumeNear(plane);
            const float far = volumeFar(end, near);
            EXPECT_EQ(sliceDepth(0.f, slices, near, far), near);
            EXPECT_FLOAT_EQ(sliceDepth(slices, slices, near, far), far);
            EXPECT_EQ(sliceAt(near, slices, near, far), 0.f);
            EXPECT_FLOAT_EQ(sliceAt(far, slices, near, far), slices);
            // Each boundary maps back to itself.
            for (int slice = 0; slice <= static_cast<int>(slices); ++slice)
            {
                const float at = static_cast<float>(slice);
                EXPECT_NEAR(sliceAt(sliceDepth(at, slices, near, far), slices, near, far), at, 2e-4f) << slice;
            }
            // Every slice is the same factor deeper.
            const float ratio = sliceDepth(1.f, slices, near, far) / near;
            EXPECT_NEAR(
                sliceDepth(slices, slices, near, far) / sliceDepth(slices - 1.f, slices, near, far), ratio, 1e-4f);
        }
        EXPECT_EQ(volumeNear(1.f), sVolumeNear);
        EXPECT_EQ(volumeNear(100.f), 100.f);
        EXPECT_EQ(volumeFar(40960.f, sVolumeNear), sVolumeFar);
        EXPECT_EQ(volumeFar(5734.f, sVolumeNear), 5734.f);
        EXPECT_EQ(volumeFar(1.f, sVolumeNear), 2.f * sVolumeNear);
    }

    TEST(FogVolume, phase_averages_one_over_directions)
    {
        // The mean over the sphere keeps the fog colour.
        constexpr int steps = 1 << 16;
        double mean = 0;
        for (int step = 0; step < steps; ++step)
            mean += phase(-1.0 + (step + 0.5) * 2.0 / steps) / steps;
        EXPECT_NEAR(mean, 1.0, 1e-6);
        EXPECT_NEAR(phase(1.0), (1.0 + sPhaseG) / ((1.0 - sPhaseG) * (1.0 - sPhaseG)), 1e-12);
        EXPECT_GT(phase(1.0), 1.0);
        EXPECT_LT(phase(-1.0), 1.0);
    }

    /// fog.glsl's B-spline read along one row of texels.
    double bsplineRead(const std::vector<double>& texels, double coord)
    {
        const auto linear = [&](double at) {
            const double clamped = std::clamp(at, 0.0, static_cast<double>(texels.size() - 1));
            const auto low = static_cast<std::size_t>(std::floor(clamped));
            const std::size_t high = std::min(low + 1, texels.size() - 1);
            const double t = clamped - static_cast<double>(low);
            return texels[low] * (1.0 - t) + texels[high] * t;
        };
        const double index = std::floor(coord);
        const double f = coord - index;
        const double w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0;
        const double w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0;
        const double w3 = f * f * f / 6.0;
        const double g0 = w0 + w1;
        const double g1 = 1.0 - g0;
        return g0 * linear(index - 1.0 + w1 / g0) + g1 * linear(index + 1.0 + w3 / g1);
    }

    TEST(FogVolume, reads_a_cubic_bspline_from_two_linear_fetches)
    {
        const std::vector<double> texels{ 0.3, 0.9, 0.1, 0.6, 0.6, 0.2, 0.8 };
        for (int step = 8; step < 40; ++step)
        {
            const double coord = step / 8.0;
            const double index = std::floor(coord);
            const double f = coord - index;
            const auto at = [&](double offset) { return texels[static_cast<std::size_t>(index + offset)]; };
            // The textbook weights over four texels.
            const double expected = at(-1.0) * (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0
                + at(0.0) * (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0
                + at(1.0) * (1.0 + 3.0 * f + 3.0 * f * f - 3.0 * f * f * f) / 6.0 + at(2.0) * f * f * f / 6.0;
            EXPECT_NEAR(bsplineRead(texels, coord), expected, 1e-12) << coord;
        }
    }

    /// gpuscene_fogfill.comp's height term along a cell.
    double heightMean(double slope, double front, double back)
    {
        const double span = (back - front) * slope;
        const double mean = std::abs(span) < 1e-3 ? std::exp(-0.5 * (front + back) * slope)
                                                  : (std::exp(-front * slope) - std::exp(-back * slope)) / span;
        return std::min(mean, 4.0);
    }

    /// Its wisp bands' weights for a cell's footprint and tiles.
    osg::Vec3d wispWeights(double footprint, const osg::Vec3d& tiles)
    {
        const osg::Vec3d weight(0.55, 0.3, 0.15);
        const auto smooth = [](double edge0, double edge1, double x) {
            const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
            return t * t * (3.0 - 2.0 * t);
        };
        osg::Vec3d result;
        for (int band = 0; band < 3; ++band)
            result[band] = weight[band] * (1.0 - smooth(0.125, 0.25, footprint / (tiles[band] * 0.25)));
        return result;
    }

    /// The wisps' density factor for three band values.
    double wispFactor(double amplitude, const osg::Vec3d& weights, const osg::Vec3d& bands)
    {
        double sum = 0;
        for (int band = 0; band < 3; ++band)
            sum += weights[band] * (2.0 * bands[band] - 1.0);
        return std::max(1.0 + amplitude * sum, 0.0);
    }

    TEST(FogVolume, averages_the_height_term_along_each_cell)
    {
        constexpr double falloff = 1.0 / 1024.0;
        const float near = volumeNear(1.f);
        const float far = volumeFar(5734.f, near);
        for (const double rise : { -0.6, -0.05, 0.0, 0.05, 0.6 })
            for (int slice = 0; slice < 96; slice += 5)
            {
                const double front = slice == 0 ? 0.0 : sliceDepth(static_cast<float>(slice), 96.f, near, far);
                const double back = sliceDepth(static_cast<float>(slice + 1), 96.f, near, far);
                constexpr int steps = 4096;
                double sum = 0;
                for (int step = 0; step < steps; ++step)
                    sum += std::exp(-falloff * rise * (front + (step + 0.5) * (back - front) / steps));
                const double mean = heightMean(falloff * rise, front, back);
                if (sum / steps < 4.0)
                {
                    EXPECT_NEAR(mean, sum / steps, 1e-6 * mean) << rise << " " << slice;
                }
                // Denser below the eye, thinner above, equal level.
                if (rise < 0.0)
                {
                    EXPECT_GT(mean, 1.0);
                }
                else if (rise > 0.0)
                {
                    EXPECT_LT(mean, 1.0);
                }
                else
                {
                    EXPECT_EQ(mean, 1.0);
                }
                EXPECT_LE(mean, 4.0);
            }
        // No falloff leaves every cell alone.
        EXPECT_EQ(heightMean(0.0, 100.0, 5000.0), 1.0);
    }

    TEST(FogVolume, fades_wisp_bands_past_what_a_cell_holds)
    {
        const osg::Vec3d tiles(16384.0, 5461.0, 1820.0);
        // A band holds up to an eighth of its feature.
        const osg::Vec3d fine = wispWeights(10.0, tiles);
        EXPECT_DOUBLE_EQ(fine.x() + fine.y() + fine.z(), 1.0);
        const osg::Vec3d far = wispWeights(250.0, tiles);
        EXPECT_DOUBLE_EQ(far.x(), 0.55);
        EXPECT_EQ(far.z(), 0.0);
        EXPECT_GT(far.y(), 0.0);
        EXPECT_LT(far.y(), 0.3);
        EXPECT_EQ(wispWeights(1100.0, tiles), osg::Vec3d());
        // Bounded by the amplitude, and one without it.
        for (const double amplitude : { 0.0, 0.3, 0.9, 1.2 })
            for (const double value : { 0.0, 0.25, 0.5, 1.0 })
            {
                const double factor = wispFactor(amplitude, fine, osg::Vec3d(value, 1.0 - value, value));
                EXPECT_GE(factor, std::max(1.0 - amplitude, 0.0) - 1e-12);
                EXPECT_LE(factor, 1.0 + amplitude + 1e-12);
                if (amplitude == 0.0)
                {
                    EXPECT_EQ(factor, 1.0);
                }
            }
    }

    TEST(FogVolume, adds_sky_light_only_where_the_weather_fogs)
    {
        const float near = volumeNear(1.f);
        const float far = volumeFar(5734.f, near);
        constexpr double start = 819.0;
        constexpr double sigma = 1.0 / (5734.0 - 819.0);
        constexpr double air = 2e-6;
        constexpr double sky = 0.4;
        std::vector<double> dark;
        std::vector<double> lit;
        std::vector<double> thickness;
        for (int slice = 0; slice < 96; ++slice)
        {
            const double front = slice == 0 ? 0.0 : sliceDepth(static_cast<float>(slice), 96.f, near, far);
            const double back = sliceDepth(static_cast<float>(slice + 1), 96.f, near, far);
            const double weather = sigma * std::max(back - std::max(front, start), 0.0);
            const double depth = air * (back - front) + weather;
            thickness.push_back(depth);
            dark.push_back(1.0);
            // The fill adds the sky by the weather's share.
            lit.push_back(1.0 + sky * weather / depth);
        }
        const double added = integrate(lit, thickness, 0.0).mLight - integrate(dark, thickness, 0.0).mLight;
        // What the weather's fog in-scatters, and nothing before it.
        const double expected
            = sky * (transmittance(air * start, 0.0) - transmittance(integrate(dark, thickness, 0.0).mDepth, 0.0));
        EXPECT_NEAR(added, expected, 0.015 * expected);
        EXPECT_GT(expected, 0.2);
    }

    TEST(FogVolume, sums_a_constant_density_in_closed_form)
    {
        constexpr float near = sVolumeNear;
        constexpr float far = 8192.f;
        constexpr double sigma = 2.0 / far;
        const auto density = [](double) { return sigma; };
        const auto light = [](double) { return 0.7; };
        for (const double strength : { 0.0, 1.0 })
        {
            const Sums step = sliced(density, light, near, far, 64, strength);
            // The closed form of a uniform medium.
            EXPECT_NEAR(step.mDepth, sigma * far, 1e-9);
            EXPECT_NEAR(step.mLight, 0.7 * (1.0 - transmittance(step.mDepth, strength)), 1e-9);
            const Sums fine = numeric(density, light, 0.0, far, strength);
            EXPECT_NEAR(step.mLight, fine.mLight, 1e-6) << strength;
            EXPECT_NEAR(step.mDepth, fine.mDepth, 1e-6) << strength;
        }
    }

    TEST(FogVolume, sums_a_varying_density_against_the_integral)
    {
        constexpr float near = sVolumeNear;
        constexpr float far = 8192.f;
        // Thicker toward the far end, light waving.
        const auto density = [](double at) { return 4e-4 * (0.25 + at / far); };
        const auto light = [](double at) { return 0.6 + 0.4 * std::cos(at * std::numbers::pi / 3000.0); };
        for (const int slices : { 48, 64, 96 })
        {
            const Sums step = sliced(density, light, near, far, slices, 1.0);
            const Sums fine = numeric(density, light, 0.0, far, 1.0);
            EXPECT_NEAR(step.mDepth, fine.mDepth, 1e-6) << slices;
            EXPECT_NEAR(step.mLight, fine.mLight, 2e-3) << slices;
        }
    }

    TEST(FogVolume, sums_one_light_like_the_numeric_integral)
    {
        constexpr double sigma = 1.0 / 7168.0;
        const float near = volumeNear(1.f);
        const float far = volumeFar(8192.f, near);
        for (const AxisLight& light : { AxisLight{ 1000, 150, 400 }, AxisLight{ 500, 100, 300 },
                 AxisLight{ 1000, 60, 400 }, AxisLight{ 3000, 200, 800 } })
        {
            const auto density = [&](double) { return sigma; };
            const auto scatter = [&](double depth) { return lightScatter(light, depth, 0.0); };
            const double expected = sLightStrength * numeric(density, scatter, 0.0, far, 0.0).mLight;
            ASSERT_GT(expected, 0.01) << light.mDepth;
            // Each cell integrates its stretch of the ray.
            for (const int slices : { 48, 64, 96 })
                EXPECT_NEAR(slicedLight(light, sigma, near, far, slices) / expected, 1.0, 0.03)
                    << light.mDepth << " " << light.mOffset << " " << slices;
        }
    }

    TEST(FogVolume, keeps_a_light_steady_as_the_slices_move)
    {
        constexpr double sigma = 1.0 / 7168.0;
        const float far = volumeFar(8192.f, sVolumeNear);
        // The slices move past the light as the eye walks.
        const AxisLight light{ 1430, 10, 448 };
        double low = 1e30;
        double high = 0;
        double sampledLow = 1e30;
        double sampledHigh = 0;
        for (int step = 0; step < 16; ++step)
        {
            const double shift = std::pow(far / sVolumeNear, step / (16.0 * 96.0));
            const auto near = static_cast<float>(sVolumeNear * shift);
            const double sum = slicedLight(light, sigma, near, far, 96);
            low = std::min(low, sum);
            high = std::max(high, sum);
            // The centre sample the fill took before.
            double sampled = 0;
            for (int slice = 0; slice < 96; ++slice)
            {
                const double front = slice == 0 ? 0.0 : sliceDepth(static_cast<float>(slice), 96.f, near, far);
                const double back = sliceDepth(static_cast<float>(slice + 1), 96.f, near, far);
                sampled += lightScatter(light, sliceDepth(static_cast<float>(slice) + 0.5f, 96.f, near, far),
                               0.25 * (back - front))
                    * (back - front);
            }
            sampledLow = std::min(sampledLow, sampled);
            sampledHigh = std::max(sampledHigh, sampled);
        }
        EXPECT_LT(high / low, 1.015);
        EXPECT_GT(sampledHigh / sampledLow, 1.1);
    }

    TEST(FogVolume, reads_half_a_cells_light_where_it_sits)
    {
        // A light early in the cell, then centred.
        const AxisLight early{ 1004, 10, 448 };
        const CellLight cell = cellScatter(early, 990, 1060, 0.07);
        const double into = (cell.mAt - 990) / 70;
        EXPECT_GT(into, 0.1);
        EXPECT_LT(into, 0.4);
        EXPECT_NEAR(lightShare(into, into), 0.5, 1e-12);
        const CellLight centred = cellScatter({ 1025, 10, 448 }, 990, 1060, 0.07);
        EXPECT_NEAR((centred.mAt - 990) / 70, 0.5, 0.01);
        // Evenly lit, the read stays linear.
        for (const double at : { 0.0, 0.25, 0.5, 0.75, 1.0 })
            EXPECT_NEAR(lightShare(at, 0.5), at, 1e-12);
    }

    /// gpuscene_fogspread.comp's width in cells for a fog depth.
    double spreadWidth(double depth, double perRadian, double scale = 1.0)
    {
        return std::clamp(0.26 * scale * std::sqrt(depth) * perRadian, 1.0, std::max(6.0 * scale, 1.0));
    }

    /// One slice row: the kept share sharp, the rest spread.
    std::vector<double> arriving(const std::vector<double>& own, double depth, double perRadian)
    {
        const double kept = std::exp(-depth);
        const double width = spreadWidth(depth, perRadian);
        const int count = static_cast<int>(own.size());
        std::vector<double> result(own.size());
        for (int cell = 0; cell < count; ++cell)
        {
            double sum = 0;
            double weight = 0;
            for (int tap = std::max(cell - 3 * 6, 0); tap <= std::min(cell + 3 * 6, count - 1); ++tap)
            {
                const double w = std::exp(-0.5 * (tap - cell) * (tap - cell) / (width * width));
                sum += w * own[static_cast<std::size_t>(tap)];
                weight += w;
            }
            result[static_cast<std::size_t>(cell)]
                = kept * own[static_cast<std::size_t>(cell)] + (1.0 - kept) * sum / weight;
        }
        return result;
    }

    TEST(FogVolume, spreads_a_light_wider_and_dimmer_in_denser_fog)
    {
        // A glow three cells wide mid-row.
        std::vector<double> own(96, 0.0);
        own[47] = own[49] = 0.5;
        own[48] = 1.0;
        double lastPeak = 2.0;
        double lastWidth = 0.0;
        for (const double depth : { 0.05, 0.5, 1.5, 3.0 })
        {
            const std::vector<double> row = arriving(own, depth, 12.0);
            double sum = 0;
            double moment = 0;
            for (std::size_t cell = 0; cell < row.size(); ++cell)
            {
                sum += row[cell];
                moment += row[cell] * (cell - 48.0) * (cell - 48.0);
            }
            const double width = std::sqrt(moment / sum);
            // The fog spreads the light it does not pass.
            EXPECT_NEAR(sum, 2.0, 1e-3) << depth;
            EXPECT_LT(row[48], lastPeak) << depth;
            EXPECT_GT(width, lastWidth) << depth;
            lastPeak = row[48];
            lastWidth = width;
        }
        EXPECT_NEAR(spreadWidth(0.0, 12.0), 1.0, 1e-12);
        EXPECT_NEAR(spreadWidth(100.0, 12.0), 6.0, 1e-12);
    }

    /// Columns around a light: its sum, axis and half radius.
    struct GlowRing
    {
        double mSum = 0;
        double mAxis = 0;
        double mHalf = 0;
    };

    GlowRing glowRing(double scale)
    {
        constexpr double sigma = 1.0 / 7168.0;
        constexpr double step = 4.0;
        const float near = volumeNear(1.f);
        const float far = volumeFar(8192.f, near);
        std::vector<double> rings;
        GlowRing result;
        for (int ring = 0; ring < 100; ++ring)
        {
            // A ring of columns at this offset.
            const double offset = (ring + 0.5) * step;
            const double column = slicedLight({ 1000, offset, 400 }, sigma, near, far, 96, scale);
            rings.push_back(column * offset * step);
            result.mSum += rings.back();
        }
        result.mAxis = slicedLight({ 1000, 0.5, 400 }, sigma, near, far, 96, scale);
        double sum = 0;
        for (std::size_t ring = 0; ring < rings.size() && sum < 0.5 * result.mSum; ++ring)
        {
            sum += rings[ring];
            result.mHalf = (static_cast<double>(ring) + 1.0) * step;
        }
        return result;
    }

    TEST(FogVolume, sizes_the_glow_at_equal_energy)
    {
        const GlowRing base = glowRing(1.0);
        ASSERT_GT(base.mSum, 0.0);
        double lastAxis = 1e30;
        double lastHalf = 0.0;
        for (const double scale : { 0.5, 1.0, 2.0, 4.0 })
        {
            const GlowRing ring = glowRing(scale);
            // A wider glow dims its core and keeps its light.
            EXPECT_NEAR(ring.mSum / base.mSum, 1.0, 0.025) << scale;
            EXPECT_LT(ring.mAxis, lastAxis) << scale;
            EXPECT_GT(ring.mHalf, lastHalf) << scale;
            lastAxis = ring.mAxis;
            lastHalf = ring.mHalf;
        }
        EXPECT_LT(glowRing(2.0).mAxis, 0.6 * base.mAxis);
        EXPECT_GT(glowRing(2.0).mHalf, 1.2 * base.mHalf);
        // The spread widens with the setting too.
        EXPECT_NEAR(spreadWidth(0.3, 12.0, 2.0), 2.0 * spreadWidth(0.3, 12.0), 1e-12);
        EXPECT_NEAR(spreadWidth(100.0, 12.0, 2.0), 12.0, 1e-12);
        EXPECT_NEAR(spreadWidth(100.0, 12.0, 0.1), 1.0, 1e-12);
    }

    /// cluster.comp's tile of a view position seen from a screen.
    int receiverTile(const osg::Matrixd& projection, const osg::Vec3d& view, const osg::Vec2d& screen,
        const osg::Vec3i& grid, double near, double far)
    {
        const osg::Vec4d clip = osg::Vec4d(view, 1.0) * projection;
        // The negative viewport puts NDC y up at row zero.
        const osg::Vec2d fragment(
            (clip.x() / clip.w() * 0.5 + 0.5) * screen.x(), (0.5 - clip.y() / clip.w() * 0.5) * screen.y());
        // Receivers flip gl_FragCoord to count from the bottom.
        const osg::Vec2d coord(fragment.x(), screen.y() - fragment.y());
        const int z = static_cast<int>(std::log(-view.z() / near) * grid.z() / std::log(far / near));
        const int x = static_cast<int>(coord.x() / (screen.x() / grid.x()));
        const int y = static_cast<int>(coord.y() / (screen.y() / grid.y()));
        return x + y * grid.x() + z * grid.x() * grid.y();
    }

    TEST(FogVolume, maps_each_cell_to_the_receivers_cluster)
    {
        const osg::Vec2d screen(1920.0, 1080.0);
        const osg::Vec3i grid(16, 8, 24);
        constexpr double near = 1.0;
        constexpr double clusterFar = 8192.0;
        const osg::Matrixd projection = osg::Matrixd::perspective(60.0, screen.x() / screen.y(), near, 81920.0);
        for (const auto& [width, height, slices] :
            { std::tuple(128, 72, 48), std::tuple(160, 90, 64), std::tuple(192, 108, 96) })
        {
            const float start = volumeNear(static_cast<float>(near));
            const float reach = volumeFar(8192.f, start);
            int checked = 0;
            for (int slice = 0; slice < slices; slice += 3)
                for (int row = 0; row < height; ++row)
                    for (int column = 0; column < width; ++column)
                    {
                        const double u = (column + 0.5) / width;
                        const double v = (row + 0.5) / height;
                        // The fill's ray and centre.
                        const double middle
                            = sliceDepth(static_cast<float>(slice) + 0.5f, static_cast<float>(slices), start, reach);
                        const osg::Vec3d ray((u * 2 - 1 + projection(2, 0)) / projection(0, 0),
                            (1 - v * 2 + projection(2, 1)) / projection(1, 1), -1.0);
                        const osg::Vec3d centre = ray * middle;
                        const int z
                            = static_cast<int>(std::log(middle / near) * grid.z() / std::log(clusterFar / near));
                        const int x = static_cast<int>(u * screen.x() / (screen.x() / grid.x()));
                        const int y = static_cast<int>((1 - v) * screen.y() / (screen.y() / grid.y()));
                        const int fill = x + y * grid.x() + z * grid.x() * grid.y();
                        // Rows on a tile edge may round either way.
                        const double edge = (1 - v) * grid.y();
                        if (std::abs(edge - std::round(edge)) < 1e-6)
                            continue;
                        EXPECT_EQ(fill, receiverTile(projection, centre, screen, grid, near, clusterFar))
                            << width << " " << column << " " << row << " " << slice;
                        ++checked;
                    }
            EXPECT_GT(checked, width * height * slices / 4);
        }
    }
}
