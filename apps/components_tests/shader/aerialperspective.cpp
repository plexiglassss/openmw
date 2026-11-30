#include <algorithm>
#include <cmath>

#include <osg/Math>
#include <osg/Vec3d>

#include <gtest/gtest.h>

namespace
{
    /// A host mirror of lib/light/aerial.glsl.
    constexpr double sFloor = 0.03;
    constexpr double sFogFloor = 0.005;
    constexpr double sScale = 0.1;
    const osg::Vec3d sRayleigh(5.8e-6, 13.5e-6, 33.1e-6);
    constexpr double sRayleighHeight = 8000;
    constexpr double sMieHeight = 1200;
    constexpr double sContrast = 2.9957;
    constexpr double sBlend = 4;
    const osg::Vec3d sLuminance(0.2126, 0.7152, 0.0722);

    double aerosol(double visibility)
    {
        return std::max(sContrast / std::max(visibility, 1.) - sRayleigh * sLuminance, 0.);
    }

    double column(double from, double to, double height)
    {
        const double rise = to - from;
        if (std::abs(rise) < 0.01 * height)
            return std::exp(-0.5 * (from + to) / height);
        return (std::exp(-from / height) - std::exp(-to / height)) * height / rise;
    }

    double air(double altitude, double rise, double path, double visibility)
    {
        const double from = std::max(altitude, 0.) * sScale;
        const double to = std::max(altitude + rise, 0.) * sScale;
        return path * sScale
            * (sRayleigh * sLuminance * column(from, to, sRayleighHeight)
                + aerosol(visibility) * column(from, to, sMieHeight));
    }

    /// Extinction per metre at an altitude in units.
    double extinction(double altitude, double visibility)
    {
        const double metres = std::max(altitude, 0.) * sScale;
        return sRayleigh * sLuminance * std::exp(-metres / sRayleighHeight)
            + aerosol(visibility) * std::exp(-metres / sMieHeight);
    }

    /// The same ray summed in small steps.
    double numericAir(double altitude, double rise, double path, double visibility)
    {
        constexpr int steps = 20000;
        double total = 0;
        for (int step = 0; step < steps; ++step)
            total += extinction(altitude + rise * (step + 0.5) / steps, visibility);
        return total / steps * path * sScale;
    }

    double fog(double fogValue, double dist, double end, double far)
    {
        const double ratio = std::clamp((end / far - 0.3) / 0.15, 0., 1.);
        const double clearness = ratio * ratio * (3. - 2. * ratio) * std::clamp((far - dist) / (0.1 * far), 0., 1.);
        return -std::log(std::max(1. - fogValue, sFogFloor + (sFloor - sFogFloor) * clearness));
    }

    double depth(double air, double weather)
    {
        return std::pow(std::pow(air, sBlend) + std::pow(weather, sBlend), 1. / sBlend);
    }

    osg::Vec3d shape(double visibility, double strength)
    {
        const double aerosols = aerosol(visibility);
        const double luminance = sRayleigh * sLuminance + aerosols;
        osg::Vec3d result;
        for (int channel = 0; channel < 3; ++channel)
            result[channel] = 1. + ((sRayleigh[channel] + aerosols) / luminance - 1.) * strength;
        return result;
    }

    double transmitted(double opticalDepth, const osg::Vec3d& beta)
    {
        double sum = 0;
        for (int channel = 0; channel < 3; ++channel)
            sum += sLuminance[channel] * std::exp(-opticalDepth * beta[channel]);
        return sum;
    }

    TEST(AerialPerspective, integrates_a_slanted_ray)
    {
        for (const double altitude : { 0., 2000., 5000., 20000. })
            for (const double degrees : { -80., -30., -5., 0., 5., 30., 80. })
            {
                // A ray ends at the sea at the lowest.
                const double slope = std::sin(osg::DegreesToRadians(degrees));
                const double path = slope < 0. ? std::min(30000., altitude / -slope) : 30000.;
                if (path <= 0.)
                    continue;
                const double rise = path * slope;
                const double expected = numericAir(altitude, rise, path, 40000.);
                EXPECT_NEAR(air(altitude, rise, path, 40000.), expected, 1e-4 * expected) << altitude << " " << degrees;
            }
    }

    TEST(AerialPerspective, keeps_a_level_ray_at_its_altitude)
    {
        constexpr double dist = 25000;
        for (const double altitude : { 0., 1000., 5000., 12000. })
            EXPECT_NEAR(std::exp(-air(altitude, 0., dist, 25000.)),
                std::exp(-extinction(altitude, 25000.) * dist * sScale), 1e-7)
                << altitude;
        // Water sits in denser air than a hill.
        EXPECT_GT(air(5000., -5000., 30000., 40000.), air(5000., -3500., 30000., 40000.));
    }

    TEST(AerialPerspective, maps_units_to_perceived_metres)
    {
        // A perceived kilometre at sea level.
        EXPECT_NEAR(air(0., 0., 1000. / sScale, 40000.), extinction(0., 40000.) * 1000., 1e-12);
        // One scale height up keeps 1/e of the aerosols.
        const double high = sMieHeight / sScale;
        EXPECT_NEAR(extinction(high, 40000.) - extinction(high, 1e9), aerosol(40000.) * std::exp(-1.), 1e-12);
    }

    TEST(AerialPerspective, leaves_five_percent_at_each_visibility)
    {
        // Clear, cloudy, overcast, then the weathers with their own fog.
        for (const double visibility : { 40000., 25000., 15000., 10000. })
            EXPECT_NEAR(std::exp(-air(0., 0., visibility / sScale, visibility)), 0.05, 1e-4) << visibility;
        // Thinner air never goes below the molecules.
        EXPECT_EQ(aerosol(1e9), 0.);
    }

    TEST(AerialPerspective, closes_at_the_fog_end)
    {
        constexpr double far = 81920;
        // A dense weather's fog ends short of the far plane.
        constexpr double end = 0.2 * far;
        for (const double visibility : { 40000., 10000. })
        {
            const double closed = depth(air(0., 0., end, visibility), fog(1., end, end, far));
            EXPECT_NEAR(transmitted(closed, shape(visibility, 1.)), sFogFloor, 1e-3) << visibility;
        }
        EXPECT_NEAR(std::exp(-fog(1., far, far, far)), sFogFloor, 1e-9);
        // Clear air keeps a floor short of the far plane.
        EXPECT_NEAR(std::exp(-fog(1., 0.5 * far, 0.46 * far, far)), sFloor, 1e-9);
    }

    TEST(AerialPerspective, takes_the_denser_of_air_and_fog)
    {
        for (const double thin : { 0., 0.1, 0.4 })
        {
            EXPECT_GE(depth(thin, 0.4), 0.4);
            EXPECT_EQ(depth(thin, 0.4), depth(0.4, thin));
            EXPECT_LE(depth(thin, 0.4), std::pow(2., 1. / sBlend) * 0.4 + 1e-12);
        }
        EXPECT_NEAR(depth(0., 0.7), 0.7, 1e-12);
        EXPECT_NEAR(depth(0.1, 0.7), 0.7, 0.001);
    }

    TEST(AerialPerspective, splits_the_channels_by_strength)
    {
        EXPECT_EQ(shape(40000., 0.), osg::Vec3d(1., 1., 1.));
        const osg::Vec3d split = shape(40000., 1.);
        EXPECT_NEAR(split * sLuminance, 1., 1e-12);
        EXPECT_LT(split.x(), split.y());
        EXPECT_LT(split.y(), split.z());
        // Hazier air is greyer.
        EXPECT_LT(shape(10000., 1.).z(), split.z());
    }
}
