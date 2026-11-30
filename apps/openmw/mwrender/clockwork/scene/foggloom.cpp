#include "foggloom.hpp"

#include "scenedevice.hpp"

#include <components/misc/thread.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace MWRender::Clockwork
{
    namespace
    {
        /// Height over which the density changes e-fold at 1.
        constexpr float sHeightScale = 1024.f;
        /// Wisp amplitude per unit of the setting.
        constexpr float sWispAmplitude = 0.3f;
        /// Sky light per unit of the setting.
        constexpr float sSkyLight = 0.5f;
        /// Storm sheets' amplitude at a storm setting of 1.
        constexpr float sStormAmplitude = 0.9f;
        /// Storm sheets stretch this much across the wind.
        constexpr float sStormStretch = 4.f;
        /// Drift in units a second: calm, then per wind speed.
        constexpr double sCalmDrift = 40.0;
        constexpr double sWindDrift = 400.0;
        /// Storm sheets' speed at a storm setting of 1.
        constexpr double sStormDrift = 1200.0;
        /// Each band's tile in world units, then its speed share.
        constexpr std::array<double, sGloomBands> sBandTile{ 16384.0, 5461.0, 1820.0 };
        constexpr std::array<double, sGloomBands> sBandSpeed{ 1.0, 1.4, 2.0 };
        /// Lattice cells per noise tile.
        constexpr std::uint32_t sLattice = 4;
        /// Texels hold one field per band, then a spare channel.
        constexpr std::uint32_t sNoiseChannels = 4;
        /// Spread of a stored band around one half.
        constexpr double sNoiseSpread = 0.35;

        float stormShare(const GloomAmounts& amounts, const GloomWeather& weather)
        {
            return amounts.mStorms > 0.f ? std::clamp(weather.mStorm, 0.f, 1.f) : 0.f;
        }

        osg::Vec3d windOf(const GloomWeather& weather)
        {
            osg::Vec3d wind(weather.mWind.x(), weather.mWind.y(), 0.0);
            if (wind.normalize() <= 0.0)
                return { 0.0, 1.0, 0.0 };
            return wind;
        }

        std::uint32_t hash(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t seed)
        {
            std::uint32_t value = x * 73856093u ^ y * 19349663u ^ z * 83492791u ^ seed * 2654435761u;
            value = value * 747796405u + 2891336453u;
            value = ((value >> ((value >> 28u) + 4u)) ^ value) * 277803737u;
            return (value >> 22u) ^ value;
        }

        /// Perlin's twelve edge gradients.
        double gradient(std::uint32_t code, double x, double y, double z)
        {
            switch (code % 12)
            {
                case 0:
                    return x + y;
                case 1:
                    return -x + y;
                case 2:
                    return x - y;
                case 3:
                    return -x - y;
                case 4:
                    return x + z;
                case 5:
                    return -x + z;
                case 6:
                    return x - z;
                case 7:
                    return -x - z;
                case 8:
                    return y + z;
                case 9:
                    return -y + z;
                case 10:
                    return y - z;
                default:
                    return -y - z;
            }
        }

        double fade(double t)
        {
            return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
        }

        /// Gradient noise that wraps every sLattice cells.
        double perlin(double x, double y, double z, std::uint32_t seed)
        {
            const std::uint32_t cx = static_cast<std::uint32_t>(x);
            const std::uint32_t cy = static_cast<std::uint32_t>(y);
            const std::uint32_t cz = static_cast<std::uint32_t>(z);
            const double fx = x - cx;
            const double fy = y - cy;
            const double fz = z - cz;
            const auto corner = [&](std::uint32_t dx, std::uint32_t dy, std::uint32_t dz) {
                const std::uint32_t code = hash((cx + dx) % sLattice, (cy + dy) % sLattice, (cz + dz) % sLattice, seed);
                return gradient(code, fx - dx, fy - dy, fz - dz);
            };
            const double u = fade(fx);
            const double v = fade(fy);
            const double w = fade(fz);
            const double x00 = std::lerp(corner(0, 0, 0), corner(1, 0, 0), u);
            const double x10 = std::lerp(corner(0, 1, 0), corner(1, 1, 0), u);
            const double x01 = std::lerp(corner(0, 0, 1), corner(1, 0, 1), u);
            const double x11 = std::lerp(corner(0, 1, 1), corner(1, 1, 1), u);
            return std::lerp(std::lerp(x00, x10, v), std::lerp(x01, x11, v), w);
        }
    }

    void FogGloom::advance(const GloomAmounts& amounts, const GloomWeather& weather, float seconds)
    {
        mAmounts = amounts;
        mWeather = weather;
        const double storm = stormShare(amounts, weather);
        const double speed = std::lerp(
            sCalmDrift + sWindDrift * std::max(weather.mWindSpeed, 0.f), sStormDrift * amounts.mStorms, storm);
        const osg::Vec3d wind = windOf(weather);
        for (std::size_t band = 0; band < sGloomBands; ++band)
        {
            osg::Vec3d& offset = mOffsets[band];
            offset -= wind * (speed * sBandSpeed[band] * seconds / sBandTile[band]);
            for (int axis = 0; axis < 3; ++axis)
                offset[axis] -= std::floor(offset[axis]);
        }
    }

    void FogGloom::write(SceneState& state) const
    {
        const float storm = stormShare(mAmounts, mWeather);
        state.mFogGloom = { mAmounts.mHeight / sHeightScale,
            std::lerp(sWispAmplitude * mAmounts.mWisps, sStormAmplitude * mAmounts.mStorms, storm),
            sSkyLight * mAmounts.mSkyLight, storm };
        const osg::Vec3d wind = windOf(mWeather);
        state.mFogWind
            = { static_cast<float>(wind.x()), static_cast<float>(wind.y()), storm * (1.f - 1.f / sStormStretch), 0.f };
        osg::Vec3f sun = mWeather.mSun;
        sun.normalize();
        state.mFogSun = osg::Vec4f(sun, storm * mWeather.mSunDisc);
        // Rounding may reach one tile, which repeats as zero.
        const auto tiled = [](double offset) {
            const float value = static_cast<float>(offset);
            return value < 1.f ? value : 0.f;
        };
        for (std::size_t band = 0; band < sGloomBands; ++band)
        {
            const osg::Vec3d& offset = mOffsets[band];
            state.mFogDrift[band] = { tiled(offset.x()), tiled(offset.y()), tiled(offset.z()),
                static_cast<float>(1.0 / sBandTile[band]) };
        }
    }

    std::uint32_t fogNoiseSide()
    {
        // Eight threads and 8 GB afford the finer tile.
        const bool large
            = Misc::getUsableThreadCount() >= 8 && Misc::getPhysicalMemoryBytes() >= (std::uint64_t{ 7 } << 30);
        return large ? 64 : 32;
    }

    std::vector<std::uint8_t> makeFogNoise(std::uint32_t side)
    {
        const std::size_t count = std::size_t{ side } * side * side;
        // The spare channel stays at one half.
        std::vector<double> values(count * sNoiseChannels, 0.0);
        const double scale = static_cast<double>(sLattice) / side;
        for (std::uint32_t channel = 0; channel < sGloomBands; ++channel)
        {
            double square = 0;
            for (std::size_t index = 0; index < count; ++index)
            {
                const double x = (index % side + 0.5) * scale;
                const double y = (index / side % side + 0.5) * scale;
                const double z = (index / side / side + 0.5) * scale;
                const double value = perlin(x, y, z, channel + 1);
                values[index * sNoiseChannels + channel] = value;
                square += value * value;
            }
            // Each band spreads alike whatever the side.
            const double gain = sNoiseSpread / std::sqrt(std::max(square / count, 1e-12));
            for (std::size_t index = 0; index < count; ++index)
                values[index * sNoiseChannels + channel] *= gain;
        }
        std::vector<std::uint8_t> result(values.size());
        for (std::size_t index = 0; index < values.size(); ++index)
            result[index]
                = static_cast<std::uint8_t>(std::lround(std::clamp(0.5 + 0.5 * values[index], 0.0, 1.0) * 255.0));
        return result;
    }
}
