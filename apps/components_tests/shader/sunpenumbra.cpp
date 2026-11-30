#include <algorithm>
#include <cmath>
#include <initializer_list>

#include <gtest/gtest.h>

namespace
{
    /// A host mirror of lib/light/sunsoft.glsl.
    constexpr float sSpread = 0.008727f;
    constexpr float sTallest = 2100.f;
    constexpr float sBorder = 0.05f;
    constexpr float sUnitsPerMetre = 69.99f;
    /// Texels a shadow map's side holds.
    constexpr float sMapTexels = 2048.f;

    /// Height the mean blocker stands above a point.
    float blockerHeight(float receiver, float blocker, float perZ)
    {
        return (receiver - blocker) / perZ;
    }

    /// Height the square-weighted blockers stand above a point.
    float weightedHeight(std::initializer_list<float> heights)
    {
        float weights = 0.f;
        float sum = 0.f;
        for (const float height : heights)
        {
            weights += height * height;
            sum += height * height * height;
        }
        return sum / weights;
    }

    /// The filter radius the shader picks, in texels.
    float penumbraTexels(float height, float dense, float width, float texels = sMapTexels)
    {
        const float widest = std::min(0.5f * sSpread * width * sTallest, sBorder * texels / dense);
        return std::max(std::min(0.5f * height * sSpread * width, widest), 0.5f / dense) * dense;
    }

    TEST(SunPenumbra, widens_with_the_caster_height)
    {
        // The sun's disc spans half a degree.
        EXPECT_NEAR(sSpread, std::tan(0.5f * 3.14159265f / 180.f), 1e-6f);
        // Two, eight and thirty metres up.
        EXPECT_NEAR(2.f * sUnitsPerMetre * sSpread, 1.22f, 0.01f);
        EXPECT_NEAR(8.f * sUnitsPerMetre * sSpread, 4.89f, 0.01f);
        EXPECT_NEAR(30.f * sUnitsPerMetre * sSpread, 18.33f, 0.01f);
    }

    TEST(SunPenumbra, reads_the_height_from_stored_depth)
    {
        // A cascade spanning 6,000 units of depth.
        const float perZ = 1.f / 6000.f;
        EXPECT_NEAR(blockerHeight(0.6f, 0.6f - 140.f / 6000.f, perZ), 140.f, 0.01f);
        EXPECT_NEAR(blockerHeight(0.6f, 0.6f, perZ), 0.f, 1e-6f);
    }

    TEST(SunPenumbra, holds_the_contact_and_the_cap)
    {
        // A caster at the foot gets one compare.
        EXPECT_NEAR(penumbraTexels(0.f, 2.f, 1.f), 0.5f, 1e-6f);
        // Quarter-unit texels keep eight metres physical too.
        EXPECT_NEAR(penumbraTexels(8.f * sUnitsPerMetre, 4.f, 1.f), 0.5f * 4.89f * 4.f, 0.04f);
        // Four-unit texels keep the physical width.
        EXPECT_NEAR(penumbraTexels(8.f * sUnitsPerMetre, 0.25f, 1.f), 0.5f * 4.89f * 0.25f, 0.01f);
        // Half-unit and two-unit texels hold thirty metres.
        EXPECT_NEAR(penumbraTexels(30.f * sUnitsPerMetre, 2.f, 1.f), 0.5f * 18.33f * 2.f, 0.04f);
        EXPECT_NEAR(penumbraTexels(30.f * sUnitsPerMetre, 0.5f, 1.f), 0.5f * 18.33f * 0.5f, 0.02f);
        // Sixty metres take the same world cap in every cascade.
        for (const float dense : { 4.f, 2.f, 0.5f })
            EXPECT_NEAR(penumbraTexels(60.f * sUnitsPerMetre, dense, 1.f) / dense, 0.5f * sSpread * sTallest, 1e-3f);
        // A small map's border bounds the radius.
        EXPECT_NEAR(penumbraTexels(30.f * sUnitsPerMetre, 4.f, 1.f, 256.f), sBorder * 256.f, 1e-4f);
        // Zero width stays at the contact floor.
        EXPECT_NEAR(penumbraTexels(30.f * sUnitsPerMetre, 2.f, 0.f), 0.5f, 1e-6f);
    }

    TEST(SunPenumbra, lets_the_tallest_blockers_set_the_height)
    {
        // One wall tap among six knee-high ones.
        EXPECT_GT(weightedHeight({ 560.f, 20.f, 20.f, 20.f, 20.f, 20.f, 20.f }), 0.98f * 560.f);
        // Even heights keep their mean.
        EXPECT_NEAR(weightedHeight({ 140.f, 140.f, 140.f }), 140.f, 1e-3f);
    }

    TEST(SunPenumbra, scales_with_the_softness_setting)
    {
        const float dense = 1.f;
        const float height = 4.f * sUnitsPerMetre;
        EXPECT_NEAR(penumbraTexels(height, dense, 0.5f), 0.5f * penumbraTexels(height, dense, 1.f), 1e-5f);
        EXPECT_NEAR(penumbraTexels(height, dense, 2.f), 2.f * penumbraTexels(height, dense, 1.f), 1e-5f);
    }
}
