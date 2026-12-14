#ifndef OPENMW_COMPONENTS_SCENEUTIL_WATERWIND_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_WATERWIND_HPP
#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    // Base weather wind is blended by WeatherManager, without actor-speed gust noise.
    class WaterWindState
    {
        double mStrength = 0.0;
        double mTime = 0.0;
        bool mInitialized = false;

    public:
        void update(float baseWind, float dt, bool paused)
        {
            if (paused || !std::isfinite(dt) || dt <= 0.f)
                return;
            const double target = std::isfinite(baseWind)
                ? std::clamp(static_cast<double>(baseWind) / 0.9, 0.0, 1.0) : 0.0;
            if (!mInitialized)
            {
                mStrength = target;
                mInitialized = true;
            }
            constexpr double responseSeconds = 2.0;
            const double alpha = -std::expm1(-static_cast<double>(dt) / responseSeconds);
            // Integrate velocity rather than rescaling elapsed time when wind changes.
            const double integral = target * dt + (mStrength - target) * responseSeconds * alpha;
            mTime += 0.5 * dt + 0.8 * std::clamp(integral, 0.0, static_cast<double>(dt));
            mStrength = std::clamp(mStrength + (target - mStrength) * alpha, 0.0, 1.0);
        }
        float getStrength() const { return static_cast<float>(mStrength); }
        float getTime() const { return static_cast<float>(mTime); }
    };
}
#endif
