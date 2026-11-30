#ifndef OPENMW_COMPONENTS_SDLUTIL_GAMMARAMP_H
#define OPENMW_COMPONENTS_SDLUTIL_GAMMARAMP_H

#include <array>
#include <cstdint>

namespace SDLUtil
{
    /// The window ramp for a gamma and contrast setting.
    std::array<std::uint16_t, 256> gammaRamp(float gamma, float contrast);
}

#endif
