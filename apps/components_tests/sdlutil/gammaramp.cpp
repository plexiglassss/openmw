#include <components/sdlutil/gammaramp.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <gtest/gtest.h>

namespace
{
    using namespace SDLUtil;

    /// Transcribes applyGamma in lib/core/gamma.glsl for one level.
    int presentLevel(int level, float gamma, float contrast)
    {
        float k = static_cast<float>(level) / 256.f;
        k = (k - 0.5f) * contrast + 0.5f;
        k = std::pow(std::max(k, 0.f), 1.f / gamma);
        return static_cast<int>(std::lround(std::min(k * 256.f, 255.f)));
    }

    TEST(SDLUtilGammaRamp, identity_settings_keep_every_level)
    {
        for (int level = 0; level < 256; ++level)
            EXPECT_EQ(presentLevel(level, 1.f, 1.f), level);
    }

    TEST(SDLUtilGammaRamp, blit_matches_the_ramp_within_one_level)
    {
        for (const float gamma : { 0.5f, 0.7f, 1.f, 1.2f, 1.5f, 2.2f, 3.f })
            for (const float contrast : { 0.5f, 0.8f, 1.f, 1.2f, 1.5f, 2.f })
            {
                const std::array<std::uint16_t, 256> ramp = gammaRamp(gamma, contrast);
                for (int level = 0; level < 256; ++level)
                {
                    // The display takes the ramp's 16 bits as 8.
                    const long fromRamp = std::lround(ramp[level] / 257.0);
                    const int fromBlit = presentLevel(level, gamma, contrast);
                    EXPECT_LE(std::abs(fromRamp - fromBlit), 1)
                        << "gamma " << gamma << " contrast " << contrast << " level " << level;
                }
            }
    }
}
