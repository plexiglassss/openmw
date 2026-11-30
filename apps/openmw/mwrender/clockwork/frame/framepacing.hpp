#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAMEPACING_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAMEPACING_H

#include <algorithm>
#include <optional>

namespace MWRender::Clockwork
{
    /// GPU frame share kept as slack before submission.
    inline constexpr double sStartShare = 0.1;
    /// Seconds kept as slack before submission.
    inline constexpr double sStartSlack = 0.001;
    /// GPU-bound frames in a row before input waits.
    inline constexpr unsigned sBoundFrames = 3;
    /// Display intervals this far over the period miss vblanks.
    inline constexpr double sLateShare = 1.5;
    inline constexpr unsigned sLateFrames = 3;

    /// Input wait after the previous frame's GPU work, else nothing.
    inline std::optional<double> startDelay(double gpu, double chain, double period, bool pacing = false)
    {
        // Chain: input sample to submission; period zero without vsync.
        if (gpu <= period)
            return std::nullopt;
        const double slack = gpu * sStartShare + sStartSlack;
        const double delay = gpu - slack - chain;
        // Pacing frames hold on while half the slack is left.
        if (delay <= (pacing ? -slack / 2 : 0))
            return std::nullopt;
        return std::max(delay, 0.0);
    }

    /// Input wait given up while a cell load is predicted.
    inline double startLead(double lead, double gpu, double delay, bool load)
    {
        // Slack-sized steps keep input intervals even.
        const double step = gpu * sStartShare + sStartSlack;
        return std::clamp(load ? lead + step : lead - step, 0.0, delay);
    }

    /// What the record thread waits for after a vsync present.
    enum class DisplayWait
    {
        /// This frame reaches the display.
        Shown,
        /// The previous frame reaches the display.
        PreviousShown,
        /// The device goes idle.
        Idle,
        /// The previous frame's GPU work ends.
        PreviousDone,
    };

    /// Deep frames wait one frame back; fences replace display waits.
    inline DisplayWait displayWait(bool presentWait, bool deep)
    {
        if (presentWait)
            return deep ? DisplayWait::PreviousShown : DisplayWait::Shown;
        return deep ? DisplayWait::PreviousDone : DisplayWait::Idle;
    }

    /// Whether culling overlaps recording after a deep wait.
    inline bool cullsAhead(DisplayWait wait)
    {
        // A fence returns earlier; one frame on the GPU suffices.
        return wait == DisplayWait::PreviousShown;
    }

    /// Counts intervals that miss vblanks; true when frames queue deeper.
    inline bool missedVblanks(unsigned& count, double interval, double period)
    {
        count = interval > sLateShare * period ? count + 1 : 0;
        if (count < sLateFrames)
            return false;
        count = 0;
        return true;
    }
}

#endif
