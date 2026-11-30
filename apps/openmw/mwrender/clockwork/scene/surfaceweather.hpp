#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_SURFACEWEATHER_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_SURFACEWEATHER_H

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include <osg/Vec4f>

#include <components/esm/refid.hpp>

namespace MWRender::Clockwork
{
    struct WeatherLightState;

    /// What falls from the sky, each zero to one.
    struct Precipitation
    {
        float mRain = 0.f;
        float mAsh = 0.f;
        float mBlight = 0.f;
        float mSnow = 0.f;
        /// The weather record's wind speed.
        float mWind = 0.f;
    };

    /// What exposed surfaces carry, each zero to one.
    struct SurfaceCover
    {
        float mWet = 0.f;
        float mAsh = 0.f;
        float mBlight = 0.f;
        float mSnow = 0.f;

        bool any() const { return mWet > 0.f || mAsh > 0.f || mBlight > 0.f || mSnow > 0.f; }
    };

    struct Footprint
    {
        osg::Vec4f mCentre;
        osg::Vec4f mAxes;
        osg::Vec4f mPlane{ 0.f, 0.f, 1.f, 0.f };
    };

    inline constexpr std::size_t sFootprintBuckets = 64;
    inline constexpr std::size_t sFootprintWays = 4;
    inline constexpr float sFootprintCell = 64.f;
    inline constexpr float sFootprintLife = 90.f;
    using Footprints = std::array<Footprint, sFootprintBuckets * sFootprintWays>;

    struct SurfaceHistory
    {
        SurfaceCover mCover;
        Precipitation mOutside;
        std::optional<double> mClock;
        bool mSettled = false;
        /// The region's weather is unknown; cover and clock wait.
        bool mHeld = false;

        void advance(const Precipitation& now, bool exterior, double hours, float dryMinutes);
        void hold() { mHeld = true; }
        /// Continues from the held cover, skipping the unknown span.
        void resume(double hours);
    };

    struct SurfaceGrid
    {
        std::array<int, 4> mBounds{};
        std::vector<std::uint32_t> mCells;
        std::vector<ESM::RefId> mRegions;
    };

    /// Wet, dusty or snowy ground by game time.
    class SurfaceWeather
    {
    public:
        /// Steps to the clock in hours; indoors, outdoor weather continues.
        void advance(const Precipitation& now, bool exterior, double hours, float dryMinutes);

        /// The next exterior frame starts from its weather.
        void reset();

        /// The next exterior region came by teleport and catches up.
        void arrive() { mArrived = true; }

        const SurfaceCover& cover() const;
        const SurfaceCover& cover(const osg::Vec3f& point) const;
        void select(ESM::RefId region);
        std::map<ESM::RefId, SurfaceHistory>& regions() { return mRegions; }
        const std::shared_ptr<const SurfaceGrid>& grid() const { return mGrid; }
        void setGrid(std::shared_ptr<const SurfaceGrid> grid) { mGrid = std::move(grid); }
        void refresh();
        const SurfaceCover& maximum() const { return mMaximum; }
        void imprint(const Footprint& print);
        const Footprints& footprints() const { return mFootprints; }

        static std::size_t footprintBucket(int x, int y);

        /// Fills the frame's terms; zero strength writes none.
        void write(WeatherLightState& state, float strength) const;

    private:
        SurfaceHistory mLocal;
        std::map<ESM::RefId, SurfaceHistory> mRegions;
        ESM::RefId mCurrent;
        std::shared_ptr<const SurfaceGrid> mGrid;
        std::vector<SurfaceCover> mCovers;
        SurfaceCover mMaximum;
        Footprints mFootprints{};
        float mFootprintEnd = 0.f;
        bool mExterior = false;
        bool mArrived = false;
    };

    /// Wetting drops per second at full intensity: a thunderstorm's.
    inline constexpr float sStormRainRate = 2600.f;
}

#endif
