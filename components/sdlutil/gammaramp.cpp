#include "gammaramp.hpp"

#include <algorithm>
#include <cmath>

namespace SDLUtil
{
    std::array<std::uint16_t, 256> gammaRamp(float gamma, float contrast)
    {
        std::array<std::uint16_t, 256> ramp{};
        for (std::size_t i = 0; i < ramp.size(); i++)
        {
            float k = static_cast<float>(i) / 256.0f;
            k = (k - 0.5f) * contrast + 0.5f;
            k = std::pow(std::max(k, 0.f), 1.f / gamma);
            k *= 256;
            float value = k * 256;
            if (value > 65535)
                value = 65535;
            else if (value < 0)
                value = 0;
            ramp[i] = static_cast<std::uint16_t>(value);
        }
        return ramp;
    }
}
