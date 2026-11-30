#include "surfaceweather.hpp"

#include "weatherlight.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace MWRender::Clockwork
{
    namespace
    {
        /// Soaking per game minute of a thunderstorm's rain.
        constexpr double sWetRate = 0.2;
        /// Dust settling per game minute of a full storm.
        constexpr double sDustRate = 0.1;
        /// Dust a thunderstorm washes off per game minute.
        constexpr double sWashRate = 0.25;
        /// Dust outlasts the wet: thinning takes this many drying times.
        constexpr double sDustLife = 4.0;
        /// Snow settling per game minute of a blizzard.
        constexpr double sSnowRate = 0.05;
        /// Snow melts over this many drying times; rain quarters that.
        constexpr double sSnowLife = 3.0;

        /// What a long spell of this weather leaves.
        SurfaceCover lasting(const Precipitation& now)
        {
            SurfaceCover result;
            result.mWet = now.mRain > 0.f ? 1.f : 0.f;
            const float storm = now.mAsh + now.mBlight;
            if (storm > 0.f)
            {
                result.mAsh = now.mAsh / storm;
                result.mBlight = now.mBlight / storm;
            }
            result.mSnow = now.mSnow > 0.f ? 1.f : 0.f;
            return result;
        }
    }

    void SurfaceHistory::advance(const Precipitation& now, bool exterior, double hours, float dryMinutes)
    {
        if (exterior)
            mOutside = now;
        const double previous = mClock.value_or(hours);
        mClock = hours;
        if (!mSettled)
        {
            // Indoors after a load, the weather is unknown.
            if (!exterior)
                return;
            mCover = lasting(now);
            mSettled = true;
            return;
        }
        // A paused or rewound clock keeps the cover.
        const double minutes = (hours - previous) * 60.0;
        if (minutes <= 0.0)
            return;
        const Precipitation& falling = mOutside;
        if (falling.mRain > 0.f)
            mCover.mWet = static_cast<float>(1.0 - (1.0 - mCover.mWet) * std::exp(-sWetRate * falling.mRain * minutes));
        else
            mCover.mWet = static_cast<float>(std::max(mCover.mWet - minutes / dryMinutes, 0.0));

        // A storm's dust covers what lay before, share by share.
        const double settling = sDustRate * (falling.mAsh + falling.mBlight);
        // Wind and time thin it; rain washes it off.
        const double thinning = (1.0 + 3.0 * falling.mWind) / (sDustLife * dryMinutes) + sWashRate * falling.mRain;
        // Each share eases to where settling and thinning balance.
        const double left = std::exp(-(settling + thinning) * minutes);
        const auto ease = [&](float cover, float falls) {
            const double balance = sDustRate * falls / (settling + thinning);
            return static_cast<float>(balance + (cover - balance) * left);
        };
        mCover.mAsh = ease(mCover.mAsh, falling.mAsh);
        mCover.mBlight = ease(mCover.mBlight, falling.mBlight);

        if (falling.mSnow > 0.f)
            mCover.mSnow
                = static_cast<float>(1.0 - (1.0 - mCover.mSnow) * std::exp(-sSnowRate * falling.mSnow * minutes));
        else if (mCover.mSnow > 0.f)
        {
            const double melt = minutes * (1.0 + 3.0 * falling.mRain) / (sSnowLife * dryMinutes);
            mCover.mSnow = static_cast<float>(std::max(mCover.mSnow - melt, 0.0));
            // Melting snow leaves the ground wet.
            mCover.mWet = std::max(mCover.mWet, mCover.mSnow);
        }
    }

    void SurfaceHistory::resume(double hours)
    {
        if (!mHeld)
            return;
        mHeld = false;
        // A history never settled stays bare.
        mSettled = true;
        mClock = hours;
    }

    void SurfaceWeather::advance(const Precipitation& now, bool exterior, double hours, float dryMinutes)
    {
        mExterior = exterior;
        auto found = mRegions.find(mCurrent);
        SurfaceHistory& history = found == mRegions.end() ? mLocal : found->second;
        if (exterior)
        {
            // Walking in keeps the drawn cover; a teleport catches up.
            if (!mArrived)
                history.resume(hours);
            mArrived = false;
        }
        history.advance(now, exterior, hours, dryMinutes);
    }

    void SurfaceWeather::select(ESM::RefId region)
    {
        mCurrent = region;
        mRegions.try_emplace(region);
    }

    const SurfaceCover& SurfaceWeather::cover() const
    {
        const auto found = mRegions.find(mCurrent);
        return found == mRegions.end() ? mLocal.mCover : found->second.mCover;
    }

    const SurfaceCover& SurfaceWeather::cover(const osg::Vec3f& point) const
    {
        if (mGrid == nullptr)
            return cover();
        const int x = static_cast<int>(std::floor(point.x() / 8192.f)) - mGrid->mBounds[0];
        const int y = static_cast<int>(std::floor(point.y() / 8192.f)) - mGrid->mBounds[1];
        if (x < 0 || y < 0 || x >= mGrid->mBounds[2] || y >= mGrid->mBounds[3])
            return cover();
        return mCovers[mGrid->mCells[y * mGrid->mBounds[2] + x]];
    }

    void SurfaceWeather::refresh()
    {
        mMaximum = cover();
        if (mGrid == nullptr)
            return;
        mCovers.resize(mGrid->mRegions.size());
        for (std::size_t i = 0; i < mCovers.size(); ++i)
        {
            const auto found = mRegions.find(mGrid->mRegions[i]);
            const SurfaceCover value = found == mRegions.end() ? SurfaceCover{} : found->second.mCover;
            mCovers[i] = value;
            mMaximum.mWet = std::max(mMaximum.mWet, value.mWet);
            mMaximum.mAsh = std::max(mMaximum.mAsh, value.mAsh);
            mMaximum.mBlight = std::max(mMaximum.mBlight, value.mBlight);
            mMaximum.mSnow = std::max(mMaximum.mSnow, value.mSnow);
        }
    }

    std::size_t SurfaceWeather::footprintBucket(int x, int y)
    {
        return (static_cast<std::uint32_t>(x) * 73856093u ^ static_cast<std::uint32_t>(y) * 19349663u)
            % sFootprintBuckets;
    }

    void SurfaceWeather::imprint(const Footprint& print)
    {
        const SurfaceCover& surface = cover(osg::Vec3f(print.mCentre.x(), print.mCentre.y(), print.mCentre.z()));
        if (!mExterior || surface.mSnow + surface.mAsh + surface.mBlight <= 0.f)
            return;
        const osg::Vec2f across(print.mAxes.x(), print.mAxes.y());
        const osg::Vec2f along(print.mAxes.z(), print.mAxes.w());
        const float radius = 1.f / across.length() + 1.f / along.length();
        const int left = static_cast<int>(std::floor((print.mCentre.x() - radius) / sFootprintCell));
        const int right = static_cast<int>(std::floor((print.mCentre.x() + radius) / sFootprintCell));
        const int bottom = static_cast<int>(std::floor((print.mCentre.y() - radius) / sFootprintCell));
        const int top = static_cast<int>(std::floor((print.mCentre.y() + radius) / sFootprintCell));
        for (int y = bottom; y <= top; ++y)
        {
            for (int x = left; x <= right; ++x)
            {
                auto first = mFootprints.begin() + footprintBucket(x, y) * sFootprintWays;
                auto oldest = std::min_element(first, first + sFootprintWays,
                    [](const Footprint& a, const Footprint& b) { return a.mCentre.w() < b.mCentre.w(); });
                // One eviction removes every piece of the print.
                if (oldest->mCentre.w() > 0.f)
                {
                    const osg::Vec4f centre = oldest->mCentre;
                    for (Footprint& copy : mFootprints)
                    {
                        if (copy.mCentre == centre)
                            copy.mCentre.w() = 0.f;
                    }
                }
                *oldest = print;
            }
        }
        mFootprintEnd = std::max(mFootprintEnd, print.mCentre.w());
    }

    void SurfaceWeather::reset()
    {
        mLocal = {};
        mRegions.clear();
        mCurrent = {};
        mGrid.reset();
        mCovers.clear();
        mMaximum = {};
        mFootprints = {};
        mFootprintEnd = 0.f;
        mExterior = false;
        mArrived = false;
    }

    void SurfaceWeather::write(WeatherLightState& state, float strength) const
    {
        if (!mExterior || strength <= 0.f)
            return;
        state.mSurface = cover();
        state.mSurfaceStrength = strength;
        const auto found = mRegions.find(mCurrent);
        state.mRainNow = (found == mRegions.end() ? mLocal : found->second).mOutside.mRain;
        state.mSurfaceGrid = mGrid;
        state.mSurfaceCovers = &mCovers;
        if (mFootprintEnd > 0.f)
        {
            state.mFootprints = &mFootprints;
            state.mFootprintEnd = mFootprintEnd;
        }
    }
}
