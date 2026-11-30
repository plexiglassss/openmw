#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_FOGGLOOM_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_FOGGLOOM_H

#include <osg/Vec3d>
#include <osg/Vec3f>
#include <osg/Vec4f>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace MWRender::Clockwork
{
    struct SceneState;

    /// The fog structure's settings, zero is off.
    struct GloomAmounts
    {
        float mHeight = 0.f;
        float mWisps = 0.f;
        float mSkyLight = 0.f;
        float mStorms = 0.f;
    };

    /// What the weather drives the structure with.
    struct GloomWeather
    {
        /// The weather record's wind speed.
        float mWindSpeed = 0.f;
        /// Where the wind blows, level.
        osg::Vec3f mWind{ 0.f, 1.f, 0.f };
        /// Share of a storm, zero to one.
        float mStorm = 0.f;
        /// The sky's sun, and how much of its disc shows.
        osg::Vec3f mSun{ 0.f, 0.f, 1.f };
        float mSunDisc = 0.f;
    };

    /// Noise bands the wisps sum, coarse first.
    inline constexpr std::size_t sGloomBands = 3;

    /// Height, wisps, sky light and storms of the fog volume.
    class FogGloom
    {
    public:
        /// Moves the wisps with the wind.
        void advance(const GloomAmounts& amounts, const GloomWeather& weather, float seconds);

        /// Writes the fog block's structure terms.
        void write(SceneState& state) const;

    private:
        GloomAmounts mAmounts;
        GloomWeather mWeather;
        /// Each band's offset, in its own tiles.
        std::array<osg::Vec3d, sGloomBands> mOffsets{};
    };

    /// Noise texture side for this machine.
    std::uint32_t fogNoiseSide();

    /// Tiling gradient noise, one field per band in RGBA8.
    std::vector<std::uint8_t> makeFogNoise(std::uint32_t side);
}

#endif
