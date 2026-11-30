#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_WEATHERLIGHT_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_WEATHERLIGHT_H

#include "surfaceweather.hpp"

#include <osg/Image>
#include <osg/Matrixf>
#include <osg/Vec2d>
#include <osg/Vec2f>
#include <osg/Vec3d>
#include <osg/Vec3f>
#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace MWRender
{
    struct Lightning;
}

namespace MWRender::Clockwork
{
    /// The weather light settings; zero is vanilla's look.
    struct WeatherAmounts
    {
        float mCloudShadows = 0.f;
        float mSkyLight = 0.f;
        float mBacklitFoliage = 0.f;
        float mSkyVisibility = 0.f;
        float mRainbow = 0.f;
        /// The sun's penumbra in discs, and its weather scale.
        float mSunSoftness = 0.f;
        float mSunWeather = 0.f;
        float mCaustics = 0.f;
        float mUnderwaterShafts = 0.f;
    };

    /// One cloud layer the sky draws.
    struct CloudLayer
    {
        osg::ref_ptr<const osg::Image> mImage;
        /// Where the layer's mesh faces, level.
        osg::Vec3f mDirection{ 0.f, 1.f, 0.f };
        float mOpacity = 0.f;
    };

    /// What the sky and the sun drive the light with.
    struct WeatherSky
    {
        std::array<CloudLayer, 2> mLayers;
        /// The sky's cloud scroll, in texture tiles.
        float mScroll = 0.f;
        /// Toward the sunlight, in the world.
        osg::Vec3f mSun{ 0.f, 0.f, 1.f };
        /// Zero with the sun down, one a tenth up.
        float mDay = 0.f;
        osg::Vec4f mSkyColour;
        /// Toward the sky's sun disc, in the world.
        osg::Vec3f mSkySun{ 0.f, 0.f, 1.f };
        /// The sun's visibility through the weather, and falling rain.
        float mGlare = 0.f;
        float mRain = 0.f;
        /// Vanilla's land fog depth for the weather.
        float mFogDepth = 0.f;
        /// The lightning pulse's hold on the sun, zero to one.
        float mFlash = 0.f;
        /// The bolt's own light, which may pass white.
        float mBolt = 0.f;
        /// Toward the drawn channel's top, and its glow.
        osg::Vec3f mBoltTop{ 0.f, 0.f, 1.f };
        float mBoltGlow = 0.f;
        /// The storm air's colour; zero keeps the violet glow.
        osg::Vec3f mBoltTint{ 0.f, 0.f, 0.f };
        /// The branches' glow, and the clouds' around the top.
        float mBranchGlow = 0.f;
        float mCloudGlow = 0.f;
        bool mExterior = false;
    };

    /// Both layers' cloud cover, one channel each, every level.
    struct CloudTexels
    {
        std::uint32_t mSide = 0;
        std::uint32_t mLevels = 0;
        /// Levels in order, two bytes a texel.
        std::vector<std::uint8_t> mBytes;
    };

    /// Clear sky's widest penumbra, in eighths of the reach.
    inline constexpr float sSunSoftest = 8.f;

    /// Penumbra width per unit of caster height, per sun disc.
    inline constexpr float sSunSpread = 0.008727f;

    /// Caster height past which the sun's penumbra stops widening.
    inline constexpr float sSunTallest = 2100.f;

    /// Texels the sun's blocker search always covers.
    inline constexpr float sSunNearest = 2.f;

    /// The weather's terms a frame hands the shaders.
    struct WeatherLightState
    {
        std::shared_ptr<const CloudTexels> mTexels;
        /// World xy to each layer's texture, two rows each.
        std::array<osg::Vec4f, 2> mCloudAxes{};
        /// Each layer's texture coordinates at the world origin.
        std::array<osg::Vec2d, 2> mCloudOrigins{};
        osg::Vec3f mSun{ 0.f, 0.f, 1.f };
        /// Each layer's darkest shade.
        osg::Vec2f mCloudShade;
        /// The ambient's gain facing straight up, less one.
        osg::Vec3f mSkyLight;
        /// Sunlight backlit leaves pass.
        float mFoliage = 0.f;
        /// How far hidden sky dims the ambient.
        float mSkyVisibility = 0.f;
        /// Away from the sky's sun, then the bow's strength.
        osg::Vec4f mRainbow;
        /// What exposed surfaces carry, and its setting.
        SurfaceCover mSurface;
        std::shared_ptr<const SurfaceGrid> mSurfaceGrid;
        const std::vector<SurfaceCover>* mSurfaceCovers = nullptr;
        const Footprints* mFootprints = nullptr;
        float mFootprintEnd = 0.f;
        float mSurfaceStrength = 0.f;
        /// Falling rain, zero to one.
        float mRainNow = 0.f;
        /// The sky dome's colour, which still water mirrors.
        osg::Vec4f mSkyColour;
        /// Sun discs, widest eighths of the reach, fade, far discs.
        osg::Vec4f mSunSoft{ 0.f, sSunSoftest, 0.f, 0.f };
        /// Caustic and shaft strengths, zero with the sun hidden.
        osg::Vec4f mWater;
        /// The lightning bolt's own light.
        float mBolt = 0.f;
        /// Toward the drawn channel's top, then its glow.
        osg::Vec4f mBoltSky;
        /// The storm air's colour the glow leans to.
        osg::Vec4f mBoltTint;
        /// The branches' glow, and the clouds'.
        float mBranchGlow = 0.f;
        float mCloudGlow = 0.f;
    };

    /// lib/light/sun.glsl's weather member, in std140.
    struct WeatherBlock
    {
        float mCloudAxes[2][4];
        float mCloudOrigin[4];
        float mCloudSun[4];
        float mCloudShade[4];
        float mSkyLight[4];
        float mLevels[4];
        float mRainbow[4];
        float mSurface[4];
        float mRoofScale[4];
        float mRoofOffset[4];
        float mSkyColour[4];
        float mSunSoft[4];
        float mWater[4];
        float mFlash[4];
        float mBoltSky[4];
        float mBoltTint[4];
        std::uint64_t mFootprints = 0;
        float mFootprintEnd = 0.f;
        float mFootprintPadding = 0.f;
        std::int32_t mSurfaceBounds[4]{};
        std::uint64_t mSurfaceCells = 0;
        std::uint64_t mSurfaceCovers = 0;
        /// Falloff cap, relief depth, backlit foliage amount.
        float mMaterial[4]{};
    };

    /// World units one cloud texture tile spans.
    inline constexpr double sCloudTile = 16384.0;

    /// The cover image's side and its levels.
    inline constexpr std::uint32_t sCloudSide = 256;
    inline constexpr std::uint32_t sCloudLevels = 9;

    /// Cloud cover at the shadow's side, and its mean.
    struct CloudCover
    {
        std::vector<std::uint8_t> mAlpha;
        float mMean = 0.f;
    };

    /// Widest eighths at the top setting in the haziest weather.
    inline constexpr float sSunWidest = sSunSoftest * 2.f / 3.f;

    /// The top of the sun shadow weather setting.
    inline constexpr float sSunWeatherTop = 2.f;

    struct LightningLight
    {
        osg::Vec4f mPosition{ 0.f, 0.f, 1.f, 0.f };
        osg::Vec4f mAmbient;
        osg::Vec4f mDiffuse;
        osg::Vec4f mSpecular;
        float mStrength = 0.f;
        /// The bolt's own light, which may pass white.
        float mBolt = 0.f;
    };

    /// The scene light during a lightning pulse.
    LightningLight lightningLight(const osg::Vec4f& sun, const osg::Vec4f& ambient, const osg::Vec4f& diffuse,
        const osg::Vec4f& specular, const Lightning& lightning, float strength);

    /// Sun penumbra from the settings, cover and fog depth.
    osg::Vec4f sunSoftness(float width, float weather, float cover, float fogDepth);

    /// Alpha box-filtered to a square side.
    CloudCover makeCloudCover(const osg::Image& image, std::uint32_t side);

    /// Two covers packed as two channels with mips.
    CloudTexels packCloudTexels(const CloudCover& current, const CloudCover& next, std::uint32_t side);

    /// The block a view with its eye reads.
    /// @param roof The precipitation depth space, or none.
    WeatherBlock weatherBlock(
        const WeatherLightState& state, const osg::Vec3d& eye, const osg::Matrixf* roof = nullptr);

    /// Cloud shadows from the sky's own layers.
    class WeatherLight
    {
    public:
        /// Takes the sky's layers and builds changed cover.
        /// @param seconds Real time since the last call; zero paused.
        void advance(const WeatherAmounts& amounts, const WeatherSky& sky, float seconds);

        void write(WeatherLightState& state) const;

    private:
        WeatherAmounts mAmounts;
        WeatherSky mSky;
        /// Each layer's image and its cover.
        std::array<osg::ref_ptr<const osg::Image>, 2> mBuilt;
        std::array<CloudCover, 2> mCovers;
        std::shared_ptr<const CloudTexels> mTexels;
        /// Rain lately fallen, fading after it stops.
        float mWet = 0.f;
    };
}

#endif
