#include "weatherlight.hpp"

#include <osg/Quat>

#include <algorithm>
#include <cmath>
#include <cstddef>

#include <components/vulkan/blockdecode.hpp>

#include "../../skyutil.hpp"

namespace MWRender::Clockwork
{
    namespace
    {
        /// Sunlight a fully covered sky takes at 1.
        constexpr float sCloudShade = 0.4f;
        /// The sky's overhead motion matches here: apex over tile.
        constexpr double sCloudHeight = sCloudTile * 306.7 / 400.0;
        /// Sky light at 1: the split, then the hue.
        constexpr float sSkySplit = 0.2f;
        constexpr float sSkyHue = 0.25f;
        const osg::Vec3f sLuminance(0.2126f, 0.7152f, 0.0722f);
        /// Sunlight straight through a leaf at 1.
        constexpr float sFoliage = 0.5f;
        /// Below this share clear skies skip the horizon reads.
        constexpr float sSkyVisibilityFloor = 0.1f;
        /// Seconds the drops' memory takes to fall to a third.
        constexpr float sWetSeconds = 120.f;
        /// A clearing sky's rain and sun peak near a quarter.
        constexpr float sRainbowGain = 4.f;
        /// The steepest sun slope the projection takes.
        constexpr float sLowestRise = 0.05f;

        /// Extra base widths per unit of haze times setting.
        constexpr float sSunHazeGain = 3.f;
        /// Vanilla's clear skies keep this land fog depth.
        constexpr float sClearFogDepth = 0.7f;
        constexpr float sFogDepthSpan = 0.3f;
        /// Past this cover the sun's disc is hidden.
        constexpr float sHiddenCover = 0.85f;
        /// Shadow share a hidden sun's scattered light keeps.
        constexpr float sHiddenShadow = 0.6f;

        /// The flash's share the bolt takes from cloud light.
        constexpr float sFlashShare = 0.9f;
        /// The dimmer tail's share.
        constexpr float sBoltShare = 0.15f;
        /// Faces average a quarter; four keeps the mean.
        constexpr float sBoltGain = 4.f;

        float smoothStep(float edge0, float edge1, float value)
        {
            const float t = std::clamp((value - edge0) / (edge1 - edge0), 0.f, 1.f);
            return t * t * (3.f - 2.f * t);
        }

        /// The dome faces north unless a storm turns it.
        const osg::Vec3f sDomeFacing(0.f, 1.f, 0.f);

        double wrap(double value)
        {
            return value - std::floor(value);
        }
    }

    CloudCover makeCloudCover(const osg::Image& image, std::uint32_t side)
    {
        CloudCover result;
        result.mAlpha.assign(std::size_t{ side } * side, 0);
        const unsigned width = static_cast<unsigned>(std::max(image.s(), 0));
        const unsigned height = static_cast<unsigned>(std::max(image.t(), 0));
        if (width == 0 || height == 0 || image.data() == nullptr)
            return result;
        const bool bc7 = image.getPixelFormat() == GL_COMPRESSED_RGBA_BPTC_UNORM
            || image.getPixelFormat() == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
        std::vector<std::byte> decoded;
        if (bc7)
            decoded = Vulkan::decodeBlocks(
                VK_FORMAT_BC7_UNORM_BLOCK, reinterpret_cast<const std::byte*>(image.data()), width, height, 1);
        const bool direct = bc7
            || (image.getDataType() == GL_UNSIGNED_BYTE
                && (image.getPixelFormat() == GL_RGBA || image.getPixelFormat() == GL_BGRA));
        double total = 0;
        for (std::uint32_t y = 0; y < side; ++y)
        {
            const unsigned top = y * height / side;
            const unsigned bottom = std::max(top + 1, (y + 1) * height / side);
            for (std::uint32_t x = 0; x < side; ++x)
            {
                const unsigned left = x * width / side;
                const unsigned right = std::max(left + 1, (x + 1) * width / side);
                double sum = 0;
                unsigned count = 0;
                if (direct)
                {
                    for (unsigned row = top; row < bottom; ++row)
                    {
                        const unsigned char* texel = bc7 ? reinterpret_cast<const unsigned char*>(decoded.data())
                                + (std::size_t{ row } * width + left) * 4
                                                         : image.data(left, row);
                        for (unsigned column = left; column < right; ++column, texel += 4)
                            sum += texel[3];
                        count += right - left;
                    }
                    sum /= 255.0;
                }
                else
                {
                    // Four samples bound the cost of decoding blocks.
                    for (const unsigned row : { top + (bottom - top) / 4, top + 3 * (bottom - top) / 4 })
                        for (const unsigned column : { left + (right - left) / 4, left + 3 * (right - left) / 4 })
                        {
                            sum += std::clamp(image.getColor(column, row).a(), 0.f, 1.f);
                            ++count;
                        }
                }
                const double mean = sum / count;
                total += mean;
                result.mAlpha[std::size_t{ y } * side + x] = static_cast<std::uint8_t>(std::lround(mean * 255.0));
            }
        }
        result.mMean = static_cast<float>(total / (static_cast<double>(side) * side));
        return result;
    }

    CloudTexels packCloudTexels(const CloudCover& current, const CloudCover& next, std::uint32_t side)
    {
        CloudTexels result;
        result.mSide = side;
        std::vector<std::uint8_t> level(std::size_t{ side } * side * 2, 0);
        for (std::size_t index = 0; index < std::size_t{ side } * side; ++index)
        {
            level[index * 2] = index < current.mAlpha.size() ? current.mAlpha[index] : 0;
            level[index * 2 + 1] = index < next.mAlpha.size() ? next.mAlpha[index] : 0;
        }
        for (std::uint32_t size = side;; size /= 2)
        {
            result.mBytes.insert(result.mBytes.end(), level.begin(), level.end());
            ++result.mLevels;
            if (size == 1)
                break;
            const std::uint32_t half = size / 2;
            std::vector<std::uint8_t> smaller(std::size_t{ half } * half * 2);
            for (std::uint32_t y = 0; y < half; ++y)
                for (std::uint32_t x = 0; x < half; ++x)
                    for (std::uint32_t channel = 0; channel < 2; ++channel)
                    {
                        const auto at = [&](std::uint32_t column, std::uint32_t row) {
                            return static_cast<unsigned>(level[(std::size_t{ row } * size + column) * 2 + channel]);
                        };
                        const unsigned sum
                            = at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1);
                        smaller[(std::size_t{ y } * half + x) * 2 + channel] = static_cast<std::uint8_t>((sum + 2) / 4);
                    }
            level = std::move(smaller);
        }
        return result;
    }

    WeatherBlock weatherBlock(const WeatherLightState& state, const osg::Vec3d& eye, const osg::Matrixf* roof)
    {
        WeatherBlock block{};
        for (std::size_t layer = 0; layer < 2; ++layer)
        {
            const osg::Vec4f& axes = state.mCloudAxes[layer];
            for (int index = 0; index < 4; ++index)
                block.mCloudAxes[layer][index] = axes[index];
            // The eye's coordinates, wrapped in double.
            const osg::Vec2d& origin = state.mCloudOrigins[layer];
            block.mCloudOrigin[layer * 2]
                = static_cast<float>(wrap(axes.x() * eye.x() + axes.y() * eye.y() + origin.x()));
            block.mCloudOrigin[layer * 2 + 1]
                = static_cast<float>(wrap(axes.z() * eye.x() + axes.w() * eye.y() + origin.y()));
        }
        osg::Vec3f sun = state.mSun;
        sun.normalize();
        const float rise = std::max(sun.z(), sLowestRise);
        block.mCloudSun[0] = sun.x() / rise;
        block.mCloudSun[1] = sun.y() / rise;
        block.mCloudSun[2] = static_cast<float>(sCloudHeight - eye.z());
        block.mCloudShade[0] = state.mCloudShade.x();
        block.mCloudShade[1] = state.mCloudShade.y();
        for (int channel = 0; channel < 3; ++channel)
            block.mSkyLight[channel] = state.mSkyLight[channel];
        block.mLevels[0] = state.mFoliage;
        block.mLevels[1] = state.mSkyVisibility;
        for (int index = 0; index < 4; ++index)
            block.mRainbow[index] = state.mRainbow[index];
        block.mLevels[2] = state.mRainNow;
        block.mLevels[3] = state.mSurfaceStrength;
        block.mSurface[0] = state.mSurface.mWet;
        block.mSurface[1] = state.mSurface.mAsh;
        block.mSurface[2] = state.mSurface.mBlight;
        block.mSurface[3] = state.mSurface.mSnow;
        for (int index = 0; index < 4; ++index)
            block.mSkyColour[index] = state.mSkyColour[index];
        for (int index = 0; index < 4; ++index)
            block.mWater[index] = state.mWater[index];
        block.mFlash[0] = state.mBolt;
        block.mFlash[1] = state.mBranchGlow;
        block.mFlash[2] = state.mCloudGlow;
        for (int index = 0; index < 4; ++index)
            block.mBoltSky[index] = state.mBoltSky[index];
        for (int index = 0; index < 4; ++index)
            block.mBoltTint[index] = state.mBoltTint[index];
        // The roof map from above: each axis scales alone.
        if (roof != nullptr && state.mSurfaceStrength > 0.f)
        {
            const osg::Matrixf& space = *roof;
            for (int axis = 0; axis < 3; ++axis)
            {
                block.mRoofScale[axis] = space(axis, axis);
                // Relative to the eye, in double.
                block.mRoofOffset[axis] = static_cast<float>(eye[axis] * space(axis, axis) + space(3, axis));
            }
            block.mRoofScale[3] = 1.f;
        }
        return block;
    }

    LightningLight lightningLight(const osg::Vec4f& sun, const osg::Vec4f& ambient, const osg::Vec4f& diffuse,
        const osg::Vec4f& specular, const Lightning& lightning, float strength)
    {
        LightningLight result{ sun, ambient, diffuse, specular, 0.f, 0.f };
        const float enabled = std::clamp(strength, 0.f, 1.f);
        // Past one the light grows but turns no further.
        const float gain = std::max(strength, 0.f);
        // Brightness scales the light, not its direction.
        const float turn = enabled * lightning.mTurn;
        // The dark is as deep as the turn is wide.
        const float direct = 1.f - enabled * (1.f - lightning.mDirect);
        if (turn <= 0.f && direct >= 1.f)
            return result;
        if (turn > 0.f)
        {
            osg::Vec3f sunlight(sun.x(), sun.y(), sun.z());
            sunlight.normalize();
            osg::Vec3f flashDirection = lightning.mDirection;
            flashDirection.normalize();
            sunlight = sunlight * (1.f - turn) + flashDirection * turn;
            sunlight.normalize();
            result.mPosition = osg::Vec4f(sunlight, 0.f);
        }
        result.mStrength = enabled * lightning.mHold;
        // The ambient never drops below the storm's own.
        const float taken = sFlashShare * lightning.mBrightness * enabled;
        // The bright part, then the dimmer tail.
        const float tail = std::min(lightning.mTail, lightning.mBolt);
        const float flash = lightning.mBolt - tail;
        const float bolt = sBoltGain * (sFlashShare * flash + sBoltShare * tail) * gain;
        result.mBolt = bolt * direct;
        const float maximum = 1.f + std::max(gain, 1.f);
        for (int channel = 0; channel < 3; ++channel)
        {
            result.mAmbient[channel] = ambient[channel] - taken * lightning.mFlashHue[channel];
            result.mDiffuse[channel] = std::min(diffuse[channel] + bolt, maximum) * direct;
            result.mSpecular[channel] = std::min(specular[channel] + bolt, maximum) * direct;
        }
        return result;
    }

    osg::Vec4f sunSoftness(float width, float weather, float cover, float fogDepth)
    {
        if (weather <= 0.f)
            return { width, sSunSoftest, 0.f, width };
        // Thin cloud and haze spread the disc into an aureole.
        const float cloud = smoothStep(0.25f, 0.8f, cover);
        const float fog = std::clamp((fogDepth - sClearFogDepth) / sFogDepthSpan, 0.f, 1.f);
        // Thick overcast scatters the whole disc.
        const float hidden = smoothStep(sHiddenCover, 1.f, cover);
        const float haze = 1.f - (1.f - 0.5f * cloud) * (1.f - fog) * (1.f - hidden);
        const float wide = width * (1.f + sSunHazeGain * weather * haze);
        const float widest = sSunSoftest - (sSunSoftest - sSunWidest) * std::min(weather / sSunWeatherTop, 1.f) * haze;
        // Scattered sunlight still casts a faint, diffuse shadow.
        const float fade = (1.f - sHiddenShadow) * hidden * std::min(weather, 1.f);
        return { wide, widest, fade, width };
    }

    void WeatherLight::advance(const WeatherAmounts& amounts, const WeatherSky& sky, float seconds)
    {
        mAmounts = amounts;
        mSky = sky;
        mWet = std::max(std::clamp(sky.mRain, 0.f, 1.f), mWet * std::exp(-seconds / sWetSeconds));
        // Sky visibility and the sun's penumbra read the cover's mean.
        if (amounts.mCloudShadows <= 0.f && amounts.mSkyVisibility <= 0.f && amounts.mSunWeather <= 0.f)
            return;
        if (mTexels != nullptr && mBuilt[0] == sky.mLayers[0].mImage && mBuilt[1] == sky.mLayers[1].mImage)
            return;
        std::array<CloudCover, 2> covers;
        for (std::size_t layer = 0; layer < covers.size(); ++layer)
        {
            const osg::Image* const image = sky.mLayers[layer].mImage.get();
            if (image == nullptr)
                continue;
            // A transition's end hands the next layer's cover on.
            const auto built = std::find(mBuilt.begin(), mBuilt.end(), image);
            if (built != mBuilt.end())
                covers[layer] = mCovers[static_cast<std::size_t>(built - mBuilt.begin())];
            else
                covers[layer] = makeCloudCover(*image, sCloudSide);
        }
        mCovers = std::move(covers);
        mTexels = std::make_shared<const CloudTexels>(packCloudTexels(mCovers[0], mCovers[1], sCloudSide));
        mBuilt = { sky.mLayers[0].mImage, sky.mLayers[1].mImage };
    }

    void WeatherLight::write(WeatherLightState& state) const
    {
        state = WeatherLightState{};
        state.mTexels = mTexels;
        state.mSun = mSky.mSun;
        const osg::Vec4f clear = sunSoftness(mAmounts.mSunSoftness, 0.f, 0.f, 0.f);
        state.mSunSoft = clear;
        if (!mSky.mExterior)
            return;
        state.mSkyColour = mSky.mSkyColour;
        state.mFoliage = sFoliage * mAmounts.mBacklitFoliage;
        // Strongest under a fully covered sky, faint in clear.
        float overcast = 0.f;
        for (std::size_t layer = 0; layer < mCovers.size(); ++layer)
            overcast += mCovers[layer].mMean * mSky.mLayers[layer].mOpacity;
        // The bolt flashes below the cloud hiding the sun.
        state.mSunSoft
            = sunSoftness(mAmounts.mSunSoftness, mAmounts.mSunWeather, overcast, mSky.mFogDepth) * (1.f - mSky.mFlash)
            + clear * mSky.mFlash;
        state.mBolt = mSky.mBolt;
        state.mBoltSky = osg::Vec4f(mSky.mBoltTop, mSky.mBoltGlow);
        state.mBoltTint = osg::Vec4f(mSky.mBoltTint, 0.f);
        state.mBranchGlow = mSky.mBranchGlow;
        state.mCloudGlow = mSky.mCloudGlow;
        const float visibility = mAmounts.mSkyVisibility * overcast * overcast;
        state.mSkyVisibility = visibility >= sSkyVisibilityFloor ? visibility : 0.f;
        // Sun out while rain passes; the bow faces away.
        const float bow = std::min(sRainbowGain * mWet * std::clamp(mSky.mGlare, 0.f, 1.f), 1.f)
            * std::clamp(mSky.mDay, 0.f, 1.f) * mAmounts.mRainbow;
        if (bow > 0.f)
        {
            osg::Vec3f away = -mSky.mSkySun;
            away.normalize();
            state.mRainbow = osg::Vec4f(away, bow);
        }
        // Direct sun through the weather, gone at night.
        const float sunlit = std::clamp(mSky.mGlare, 0.f, 1.f) * std::clamp(mSky.mDay, 0.f, 1.f);
        state.mWater.x() = mAmounts.mCaustics * sunlit;
        state.mWater.y() = mAmounts.mUnderwaterShafts * sunlit;
        const osg::Vec3f sky(mSky.mSkyColour.x(), mSky.mSkyColour.y(), mSky.mSkyColour.z());
        const float grey = sky * sLuminance;
        if (mAmounts.mSkyLight > 0.f && grey > 0.f)
        {
            // Above leans to the sky; below keeps the mean.
            const float split = sSkySplit * mAmounts.mSkyLight;
            const float hue = sSkyHue * mAmounts.mSkyLight;
            // Past one, below would go negative and break the mean.
            for (int channel = 0; channel < 3; ++channel)
                state.mSkyLight[channel]
                    = std::clamp((1.f + split) * (1.f + hue * (sky[channel] / grey - 1.f)) - 1.f, -1.f, 1.f);
        }
        if (mAmounts.mCloudShadows <= 0.f)
            return;
        for (std::size_t layer = 0; layer < 2; ++layer)
        {
            // SkyManager::update turns each layer's mesh so.
            osg::Quat turn;
            turn.makeRotate(sDomeFacing, mSky.mLayers[layer].mDirection);
            // The world's axes in the dome's frame.
            const osg::Quat back = turn.inverse();
            const osg::Vec3f east = back * osg::Vec3f(1.f, 0.f, 0.f);
            const osg::Vec3f north = back * osg::Vec3f(0.f, 1.f, 0.f);
            const float scale = static_cast<float>(1.0 / sCloudTile);
            // The dome's u runs east, its v south, then scrolls.
            state.mCloudAxes[layer] = { east.x() * scale, north.x() * scale, -east.y() * scale, -north.y() * scale };
            state.mCloudOrigins[layer] = { 0.0, mSky.mScroll };
            const float shade = sCloudShade * mAmounts.mCloudShadows * mCovers[layer].mMean
                * mSky.mLayers[layer].mOpacity * std::clamp(mSky.mDay, 0.f, 1.f);
            state.mCloudShade[static_cast<int>(layer)] = shade;
        }
    }
}
