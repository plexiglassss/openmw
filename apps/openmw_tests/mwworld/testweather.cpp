#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "apps/openmw/mwbase/environment.hpp"
#include "apps/openmw/mwworld/timestamp.hpp"
#include "apps/openmw/mwworld/weather.hpp"

#include "components/diagnostics/identity.hpp"
#include "components/esm3/loadregn.hpp"
#include "components/fallback/fallback.hpp"
#include "components/misc/rng.hpp"
#include "components/resource/resourcesystem.hpp"
#include "components/settings/values.hpp"
#include "components/vfs/manager.hpp"

namespace MWWorld
{
    namespace
    {
        TEST(MWWorldWeatherTest, clearAirVisibilityFollowsTheWeather)
        {
            // Clear, cloudy, foggy, overcast, rain, thunderstorm, ash, blight, snow, blizzard.
            constexpr std::array<float, 10> expected{ 40000.f, 25000.f, 10000.f, 15000.f, 10000.f, 10000.f, 10000.f,
                10000.f, 10000.f, 10000.f };
            EXPECT_EQ(sWeatherVisibility, expected);
        }

        TEST(MWWorldWeatherTest, lightningFollowsFade)
        {
            EXPECT_FLOAT_EQ(decayFlash(1.f, 4.f, 0.f), 1.f);
            EXPECT_FLOAT_EQ(decayFlash(1.f, 4.f, 0.0625f), 0.75f);
            EXPECT_FLOAT_EQ(decayFlash(0.25f, 4.f, 0.0625f), 0.f);
            EXPECT_FLOAT_EQ(decayFlash(0.25f, 4.f, 1.f), 0.f);
        }

        TEST(MWWorldWeatherTest, lightningTailOutlastsFlash)
        {
            // Vanilla's decrement of 4, a channel lit half a second.
            const auto pulseAt = [](float peak, float seconds) {
                const LightningStrokes strokes = seconds < 0.5f ? LightningStrokes{ 1.f, 1.f } : LightningStrokes{};
                return lightningPulse(osg::Vec3f(0.f, 0.f, 1.f), decayFlash(peak, 4.f, seconds), peak,
                    decayFlash(sLightningPulse, 4.f, seconds), strokes);
            };
            EXPECT_EQ(pulseAt(1.f, 0.f).mBolt, 1.f);
            float previous = 1.f;
            for (int step = 0; step <= 112; ++step)
            {
                const float seconds = static_cast<float>(step) / 64.f;
                const MWRender::Lightning pulse = pulseAt(1.f, seconds);
                // The whole strike while the channel glows, past vanilla's flash.
                if (seconds < 0.5f)
                {
                    EXPECT_EQ(pulse.mBolt, 1.f) << seconds;
                    EXPECT_EQ(pulse.mTail, 0.f) << seconds;
                }
                EXPECT_LE(pulse.mBolt, previous) << seconds;
                previous = pulse.mBolt;
                // Overlapping strikes stay under vanilla's combined flash.
                EXPECT_LE(pulseAt(1.75f, seconds).mBolt, 1.75f) << seconds;
            }
            EXPECT_EQ(pulseAt(1.f, 0.5f).mBrightness, 0.f);
            // The tail keeps fading after the channel ends.
            EXPECT_NEAR(pulseAt(1.f, 0.75f).mBolt, 1.f / 6.f, 1e-6f);
            EXPECT_EQ(pulseAt(1.f, 0.75f).mTail, pulseAt(1.f, 0.75f).mBolt);
            EXPECT_EQ(pulseAt(1.f, 0.75f).mHold, 1.f);
            EXPECT_EQ(pulseAt(1.f, 0.75f).mDirect, 1.f);
            EXPECT_GT(pulseAt(1.75f, 0.875f).mBolt, 0.f);
            EXPECT_LT(pulseAt(1.75f, 0.875f).mBolt, pulseAt(1.75f, 0.75f).mBolt);
            EXPECT_EQ(pulseAt(1.f, 0.875f).mDirect, 0.f);
            EXPECT_EQ(pulseAt(1.f, 0.875f).mTurn, 1.f);
            // Dark, it turns back to the sun, then fades in.
            for (const float peak : { 1.f, 1.75f })
            {
                EXPECT_EQ(pulseAt(peak, 1.f).mBolt, 0.f);
                EXPECT_EQ(pulseAt(peak, 1.f).mHold, 0.f);
                EXPECT_EQ(pulseAt(peak, 1.f).mTurn, 0.f);
                EXPECT_EQ(pulseAt(peak, 1.f).mDirect, 0.f);
            }
            EXPECT_NEAR(pulseAt(1.f, 1.25f).mDirect, 0.5f, 1e-6f);
            EXPECT_EQ(pulseAt(1.f, 1.5f).mDirect, 1.f);
            EXPECT_EQ(pulseAt(1.f, 1.5f).mTurn, 0.f);
        }

        TEST(MWWorldWeatherTest, returnStrokesFlickerThenEnd)
        {
            for (std::uint32_t seed = 0; seed < 200; ++seed)
            {
                EXPECT_EQ(lightningStrokes(seed, 0.f).mTrunk, 1.f) << seed;
                std::vector<float> starts{ 0.f };
                float previous = 1.f;
                for (int step = 1; step <= 700; ++step)
                {
                    const float seconds = static_cast<float>(step) / 1000.f;
                    const float level = lightningStrokes(seed, seconds).mTrunk;
                    if (level > previous)
                        starts.push_back(seconds);
                    previous = level;
                }
                // Three to five strokes tens of milliseconds apart.
                EXPECT_GE(starts.size(), 3u) << seed;
                EXPECT_LE(starts.size(), 5u) << seed;
                for (std::size_t stroke = 1; stroke < starts.size(); ++stroke)
                {
                    EXPECT_GE(starts[stroke] - starts[stroke - 1], 0.029f) << seed;
                    EXPECT_LE(starts[stroke] - starts[stroke - 1], 0.071f) << seed;
                }
                // A short afterglow, dark by 0.7 s.
                EXPECT_GT(lightningStrokes(seed, starts.back() + 0.1f).mTrunk, 0.f) << seed;
                EXPECT_EQ(previous, 0.f) << seed;
            }
        }

        TEST(MWWorldWeatherTest, branchesFadeBeforeTheTrunk)
        {
            for (std::uint32_t seed = 0; seed < 200; ++seed)
            {
                EXPECT_EQ(lightningStrokes(seed, 0.f).mBranches, 1.f) << seed;
                float previous = 1.f;
                float branchesEnd = 0.f;
                float trunkEnd = 0.f;
                for (int step = 1; step <= 700; ++step)
                {
                    const float seconds = static_cast<float>(step) / 1000.f;
                    const LightningStrokes strokes = lightningStrokes(seed, seconds);
                    // Later strokes follow the trunk alone.
                    EXPECT_LE(strokes.mBranches, previous) << seed << ' ' << seconds;
                    previous = strokes.mBranches;
                    branchesEnd = strokes.mBranches > 0.f ? seconds : branchesEnd;
                    trunkEnd = strokes.mTrunk > 0.f ? seconds : trunkEnd;
                }
                // Long enough to catch, gone before the trunk.
                EXPECT_GE(branchesEnd, 0.25f) << seed;
                EXPECT_LE(branchesEnd, 0.3f) << seed;
                EXPECT_GT(trunkEnd, branchesEnd) << seed;
            }
        }

        TEST(MWWorldWeatherTest, channelAndLightShareTheStrokes)
        {
            for (std::uint32_t seed = 0; seed < 100; ++seed)
            {
                const auto pulseAt = [seed](float seconds) {
                    return lightningPulse(osg::Vec3f(0.f, 0.f, 1.f), decayFlash(1.f, 4.f, seconds), 1.f,
                        decayFlash(sLightningPulse, 4.f, seconds), lightningStrokes(seed, seconds));
                };
                MWRender::Lightning previous = pulseAt(0.f);
                EXPECT_EQ(previous.mChannel, 1.f) << seed;
                EXPECT_EQ(previous.mBranches, 1.f) << seed;
                EXPECT_EQ(previous.mCloud, 1.f) << seed;
                EXPECT_EQ(previous.mBolt, 1.f) << seed;
                int lit = 0;
                for (int step = 1; step <= 1750; ++step)
                {
                    const float seconds = static_cast<float>(step) / 1000.f;
                    const MWRender::Lightning pulse = pulseAt(seconds);
                    const float trunk = lightningStrokes(seed, seconds).mTrunk;
                    if (trunk > lightningStrokes(seed, seconds - 0.001f).mTrunk)
                    {
                        // Each stroke lights the channel, and the scene early on.
                        EXPECT_GT(pulse.mChannel, previous.mChannel) << seed << ' ' << seconds;
                        lit += pulse.mBolt > previous.mBolt ? 1 : 0;
                    }
                    else
                    {
                        EXPECT_LE(pulse.mChannel, previous.mChannel) << seed << ' ' << seconds;
                        EXPECT_LE(pulse.mBolt, previous.mBolt) << seed << ' ' << seconds;
                        EXPECT_LE(pulse.mCloud, previous.mCloud) << seed << ' ' << seconds;
                    }
                    EXPECT_EQ(pulse.mChannel, trunk) << seed << ' ' << seconds;
                    // The clouds glow at least while the light lasts.
                    EXPECT_TRUE(pulse.mCloud > 0.f || pulse.mBolt <= 0.f) << seed << ' ' << seconds;
                    EXPECT_GE(pulse.mCloud, pulse.mChannel) << seed << ' ' << seconds;
                    previous = pulse;
                }
                EXPECT_GE(lit, 1) << seed;
                // The channel is dark long before the tail ends.
                EXPECT_EQ(pulseAt(0.75f).mChannel, 0.f) << seed;
                EXPECT_NEAR(pulseAt(0.75f).mCloud, 1.f / 6.f, 1e-6f) << seed;
                EXPECT_NEAR(pulseAt(0.75f).mBolt, 1.f / 6.f, 1e-6f) << seed;
                // The clouds fade on through the light's return.
                EXPECT_EQ(pulseAt(1.f).mBolt, 0.f) << seed;
                EXPECT_GT(pulseAt(1.125f).mCloud, 0.f) << seed;
                EXPECT_LT(pulseAt(1.125f).mCloud, pulseAt(0.75f).mCloud) << seed;
                EXPECT_EQ(pulseAt(1.5f).mCloud, 0.f) << seed;
            }
            // Overlapping flashes add light but draw one bolt.
            const MWRender::Lightning overlapping
                = lightningPulse(osg::Vec3f(0.f, 0.f, 1.f), 1.75f, 1.75f, sLightningPulse, lightningStrokes(0, 0.f));
            EXPECT_EQ(overlapping.mBolt, 1.75f);
            EXPECT_EQ(overlapping.mChannel, 1.f);
            EXPECT_EQ(overlapping.mBranches, 1.f);
            EXPECT_EQ(overlapping.mCloud, 1.f);
        }

        TEST(MWWorldWeatherTest, directionPreservesWeatherRng)
        {
            Misc::Rng::Generator prng(1701);
            const Misc::Rng::Generator before = prng;
            const osg::Vec3f first = lightningDirection(prng);
            const osg::Vec3f second = lightningDirection(prng);
            EXPECT_EQ(lightningSeed(prng), lightningSeed(prng));
            EXPECT_EQ(prng, before);
            EXPECT_EQ(first, second);
            EXPECT_NEAR(first.length(), 1.f, 1e-6f);
            EXPECT_GE(first.z(), 0.35f);
            EXPECT_LE(first.z(), 0.8f);
        }

        /// Vanilla thunderstorm keys only; restores fallbacks, entry and strength.
        struct ScopedThunder
        {
            using Floats = std::map<std::string, float, std::less<>>;
            using Strings = std::map<std::string, std::string, std::less<>>;
            Floats& mFloats = const_cast<Floats&>(Fallback::Map::getFloatFallbackMap());
            Strings& mStrings = const_cast<Strings&>(Fallback::Map::getNonNumericFallbackMap());
            Floats mSavedFloats;
            Strings mSavedStrings;
            std::string mEntry = Diagnostics::runtime().mRendererEntry;
            float mStrength = Settings::weather().mLightningStrength.get();
            bool mUpgrades = Settings::weather().mUpgrades.get();
            // Weather corrects its cloud path through the VFS.
            VFS::Manager mVfs;
            Resource::ResourceSystem mResources{ &mVfs, 0, nullptr };
            MWBase::Environment mEnvironment;

            ScopedThunder()
            {
                Settings::weather().mUpgrades.set(true);
                mEnvironment.setResourceSystem(mResources);
                mSavedFloats.swap(mFloats);
                mSavedStrings.swap(mStrings);
                Fallback::Map::init({ { "Weather_Thunderstorm_Thunder_Frequency", ".4" },
                    { "Weather_Thunderstorm_Thunder_Threshold", "0.6" },
                    { "Weather_Thunderstorm_Flash_Decrement", "4" },
                    { "Weather_Thunderstorm_Thunder_Sound_ID_0", "Thunder0" },
                    { "Weather_Thunderstorm_Thunder_Sound_ID_1", "Thunder1" },
                    { "Weather_Thunderstorm_Thunder_Sound_ID_2", "Thunder2" },
                    { "Weather_Thunderstorm_Thunder_Sound_ID_3", "Thunder3" } });
            }

            ~ScopedThunder()
            {
                mSavedFloats.swap(mFloats);
                mSavedStrings.swap(mStrings);
                Diagnostics::runtime().mRendererEntry = mEntry;
                Settings::weather().mLightningStrength.set(mStrength);
                Settings::weather().mUpgrades.set(mUpgrades);
            }

            ScopedThunder(const ScopedThunder&) = delete;
            ScopedThunder& operator=(const ScopedThunder&) = delete;
        };

        Weather makeWeather(const std::string& name)
        {
            Weather weather;
            weather.blank();
            weather.mName = name;
            const std::string prefix = "Weather_" + name + "_";
            weather.mThunderFrequency = Fallback::Map::getFloat(prefix + "Thunder_Frequency");
            weather.mThunderThreshold = Fallback::Map::getFloat(prefix + "Thunder_Threshold");
            weather.mFlashDecrement = Fallback::Map::getFloat(prefix + "Flash_Decrement");
            for (std::size_t i = 0; i < weather.mThunderSoundID.size(); ++i)
                weather.mThunderSoundID[i]
                    = ESM::RefId::stringRefId(Fallback::Map::getString(prefix + "Thunder_Sound_ID_" + std::to_string(i)));
            return weather;
        }

        TEST(MWWorldWeatherTest, regionQueryLeavesTheRoll)
        {
            const ScopedThunder scope;
            const std::array<std::string, ESM::Weather::Length> names{ "Clear", "Cloudy", "Foggy", "Overcast", "Rain",
                "Thunderstorm", "Ashstorm", "Blight", "Snow", "Blizzard" };
            // West Gash odds.
            const std::array<uint8_t, ESM::Weather::Length> chances{ 15, 30, 15, 20, 10, 10, 0, 0, 0, 0 };
            WeatherStore store;
            ESM::Region record;
            for (int index = 0; index < ESM::Weather::Length; ++index)
            {
                const ESM::RefId id = ESM::Weather::indexToRefId(index);
                Weather weather = makeWeather(names[index]);
                weather.mId = id;
                weather.mScriptId = index;
                store.insertStatic(std::move(weather));
                record.mData.mProbabilities[id] = chances[index];
            }
            RegionWeather region(record);
            Misc::Rng::Generator prng(1701);
            const ESM::RefId rolled = region.getWeather(store, prng);
            ASSERT_NE(region.findWeather(store), nullptr);
            EXPECT_EQ(region.findWeather(store)->mId, rolled);

            // The update timer expires every region's weather.
            region.setWeather({});
            const Misc::Rng::Generator before = prng;
            EXPECT_EQ(region.findWeather(store), nullptr);
            EXPECT_EQ(prng, before);
            // The game's next roll draws as if nobody asked.
            RegionWeather control(record);
            Misc::Rng::Generator untouched = before;
            EXPECT_EQ(region.getWeather(store, prng), control.getWeather(store, untouched));
            EXPECT_EQ(prng, untouched);
        }

        /// Strikes over ten minutes of 60 Hz frames.
        int strikes(const Thunder& thunder)
        {
            constexpr float step = 1.f / 60.f;
            Misc::Rng::Generator prng(1701);
            int count = 0;
            for (int frame = 0; frame < 36000; ++frame)
                if (thunder.mFrequency > 0.f && Misc::Rng::rollProbability(prng) <= thunderChance(thunder, 1.f, step))
                    ++count;
            return count;
        }

        TEST(MWWorldWeatherTest, rendererKeepsConfiguredThunder)
        {
            const ScopedThunder scope;
            const Weather thunderstorm = makeWeather("Thunderstorm");
            for (const std::string name : { "Ashstorm", "Blight" })
            {
                Weather storm = makeWeather(name);
                Diagnostics::runtime().mRendererEntry = "vulkan 1.2";
                Settings::weather().mLightningStrength.set(1.f);
                // Renderer upgrades must not add thunder to a record that disables it.
                EXPECT_EQ(strikes(storm.thunder()), 0) << name;
                storm.mThunderFrequency = thunderstorm.mThunderFrequency / 2.f;
                storm.mThunderThreshold = thunderstorm.mThunderThreshold;
                storm.mFlashDecrement = thunderstorm.mFlashDecrement;
                storm.mThunderSoundID = thunderstorm.mThunderSoundID;
                const int vulkan = strikes(storm.thunder());
                EXPECT_GT(vulkan, 0) << name;
                EXPECT_LT(vulkan, strikes(thunderstorm.thunder())) << name;
                EXPECT_EQ(storm.thunder().mSounds, thunderstorm.thunder().mSounds) << name;
                Settings::weather().mLightningStrength.set(0.f);
                EXPECT_EQ(strikes(storm.thunder()), vulkan) << name;
                Settings::weather().mLightningStrength.set(1.f);
                Diagnostics::runtime().mRendererEntry = "opengl";
                EXPECT_EQ(strikes(storm.thunder()), vulkan) << name;
            }
            // The thunderstorm strikes the same on both entries.
            const int opengl = strikes(thunderstorm.thunder());
            Diagnostics::runtime().mRendererEntry = "vulkan 1.2";
            EXPECT_EQ(strikes(thunderstorm.thunder()), opengl);
        }

        TEST(MWWorldWeatherTest, stormsFlashInTheirAir)
        {
            const ScopedThunder scope;
            const Weather ash = makeWeather("Ashstorm");
            const Weather thunderstorm = makeWeather("Thunderstorm");
            Diagnostics::runtime().mRendererEntry = "vulkan 1.2";
            Settings::weather().mLightningStrength.set(1.f);
            EXPECT_TRUE(ash.tintsFlash());
            EXPECT_FALSE(thunderstorm.tintsFlash());
            // The air's hue, no channel above the white flash.
            const osg::Vec3f air(0.49f, 0.29f, 0.23f);
            const osg::Vec4f tinted = flashColour(0.8f, air, true);
            EXPECT_NEAR(tinted.r(), 0.8f, 1e-5f);
            EXPECT_NEAR(tinted.r() / tinted.g(), air.x() / air.y(), 1e-5f);
            EXPECT_NEAR(tinted.b() / tinted.g(), air.z() / air.y(), 1e-5f);
            EXPECT_EQ(flashColour(0.8f, air, false), osg::Vec4f(0.8f, 0.8f, 0.8f, 0.f));
            Settings::weather().mLightningStrength.set(0.f);
            EXPECT_FALSE(ash.tintsFlash());
            Settings::weather().mLightningStrength.set(1.f);
            Diagnostics::runtime().mRendererEntry = "opengl";
            EXPECT_FALSE(ash.tintsFlash());
        }

        TEST(MWWorldWeatherTest, skyFlashesWithTheFog)
        {
            const ScopedThunder scope;
            // Vanilla's ash storm at night, blight by day.
            const auto colour = [](float r, float g, float b) { return osg::Vec4f(r, g, b, 255.f) / 255.f; };
            MWRender::WeatherResult ash{};
            ash.mFogColor = ash.mSkyColor = colour(20.f, 21.f, 22.f);
            ash.mAmbientColor = colour(32.f, 31.f, 30.f);
            ash.mSunColor = colour(40.f, 38.f, 36.f);
            MWRender::WeatherResult blight = ash;
            blight.mFogColor = colour(128.f, 19.f, 19.f);
            blight.mSkyColor = colour(90.f, 35.f, 35.f);
            const osg::Vec4f flash = flashColour(0.7f, osg::Vec3f(0.49f, 0.29f, 0.23f), true);
            const auto struck = [](MWRender::WeatherResult result, const osg::Vec4f& added) {
                addFlash(result, added);
                return result;
            };
            const auto gap = [](const MWRender::WeatherResult& result) { return result.mFogColor - result.mSkyColor; };
            Diagnostics::runtime().mRendererEntry = "vulkan 1.2";
            Settings::weather().mLightningStrength.set(1.f);
            for (const MWRender::WeatherResult& rest : { ash, blight })
            {
                // Fogged terrain meets the sky as it does between strikes.
                const MWRender::WeatherResult lit = struck(rest, flash);
                EXPECT_LT((gap(lit) - gap(rest)).length(), 1e-6f);
                EXPECT_EQ(lit.mSkyColor, rest.mSkyColor + flash);
            }
            // Vanilla's flash adds to fog, ambient and sun only.
            for (const auto& [entry, strength] : { std::pair{ "vulkan 1.2", 0.f }, std::pair{ "opengl", 1.f } })
            {
                Diagnostics::runtime().mRendererEntry = entry;
                Settings::weather().mLightningStrength.set(strength);
                const MWRender::WeatherResult lit = struck(ash, flash);
                EXPECT_EQ(lit.mSkyColor, ash.mSkyColor) << entry;
                EXPECT_EQ(lit.mFogColor, ash.mFogColor + flash) << entry;
                EXPECT_EQ(lit.mAmbientColor, ash.mAmbientColor + flash) << entry;
                EXPECT_EQ(lit.mSunColor, ash.mSunColor + flash) << entry;
            }
        }

        TEST(MWWorldWeatherTest, contentThunderWins)
        {
            const ScopedThunder scope;
            Fallback::Map::init({ { "Weather_Ashstorm_Thunder_Frequency", "1" },
                { "Weather_Ashstorm_Flash_Decrement", "4" }, { "Weather_Blight_Thunder_Frequency", "0" } });
            const Weather ash = makeWeather("Ashstorm");
            const Weather blight = makeWeather("Blight");
            Diagnostics::runtime().mRendererEntry = "vulkan 1.2";
            Settings::weather().mLightningStrength.set(1.f);
            // Explicit content values survive the renderer change, including zero.
            EXPECT_FLOAT_EQ(ash.thunder().mFrequency, 1.f);
            EXPECT_FLOAT_EQ(ash.thunder().mFlashDecrement, 4.f);
            EXPECT_EQ(strikes(blight.thunder()), 0);
            // OpenGL strikes at content's frequency too.
            const int vulkan = strikes(ash.thunder());
            Diagnostics::runtime().mRendererEntry = "opengl";
            EXPECT_EQ(strikes(ash.thunder()), vulkan);
            EXPECT_GT(vulkan, 0);
        }

        TEST(MWWorldWeatherTest, liveThunderRecordChangesApplyImmediately)
        {
            const ScopedThunder scope;
            Weather weather = makeWeather("Thunderstorm");
            ASSERT_GT(strikes(weather.thunder()), 0);
            weather.mThunderFrequency = 0.f;
            EXPECT_EQ(strikes(weather.thunder()), 0);

            weather.mThunderFrequency = 1.f;
            weather.mThunderThreshold = 0.25f;
            weather.mFlashDecrement = 2.f;
            weather.mThunderSoundID[0] = ESM::RefId::stringRefId("CustomThunder");
            const Thunder changed = weather.thunder();
            EXPECT_FLOAT_EQ(changed.mFrequency, 1.f);
            EXPECT_FLOAT_EQ(changed.mThreshold, 0.25f);
            EXPECT_FLOAT_EQ(changed.mFlashDecrement, 2.f);
            EXPECT_EQ(changed.mSounds[0], ESM::RefId::stringRefId("CustomThunder"));
            EXPECT_GT(strikes(changed), 0);
        }

        TEST(MWWorldWeatherTest, weatherRecordVisibilityDefaultsAndOverrides)
        {
            Weather weather;
            weather.blank();
            for (std::size_t i = 0; i < sWeatherVisibility.size(); ++i)
            {
                weather.mScriptId = static_cast<int>(i);
                EXPECT_FLOAT_EQ(weather.visibility(), sWeatherVisibility[i]);
            }
            weather.mScriptId = -1;
            EXPECT_FLOAT_EQ(weather.visibility(), sWeatherVisibility.front());
            weather.mScriptId = 42;
            EXPECT_FLOAT_EQ(weather.visibility(), sWeatherVisibility.front());
            weather.mVisibility = 12345.f;
            EXPECT_FLOAT_EQ(weather.visibility(), 12345.f);
            weather.blank();
            EXPECT_FLOAT_EQ(weather.visibility(), sWeatherVisibility.front());
        }

        TEST(MWWorldWeatherTest, weatherParticleClassificationUsesTheLiveRecord)
        {
            Weather weather;
            weather.blank();
            weather.mParticleEffect = VFS::Path::Normalized("meshes/custom/weather.nif");
            osg::ref_ptr<osgParticle::ParticleSystem> particles = new osgParticle::ParticleSystem;
            particles->getDefaultParticleTemplate().setSizeRange(osgParticle::rangef(150.f, 150.f));
            weather.mScriptId = sSnowWeather;
            EXPECT_TRUE(MWRender::wrapsWeather(*particles, weather.mScriptId, false, false));
            weather.mScriptId = sBlizzardWeather;
            EXPECT_TRUE(MWRender::wrapsWeather(*particles, weather.mScriptId, false, true));
            EXPECT_FALSE(MWRender::wrapsWeather(*particles, weather.mScriptId, false, false));
            // A custom script index does not silently become snow from its model path.
            weather.mScriptId = 42;
            EXPECT_FALSE(MWRender::wrapsWeather(*particles, weather.mScriptId, false, true));
            EXPECT_TRUE(MWRender::wrapsWeather(*particles, weather.mScriptId, true, true));
            // Blizzard mist keeps its original placement while flakes wrap.
            weather.mScriptId = sBlizzardWeather;
            particles->getDefaultParticleTemplate().setSizeRange(osgParticle::rangef(500.f, 500.f));
            EXPECT_FALSE(MWRender::wrapsWeather(*particles, weather.mScriptId, false, true));
        }

        TEST(MWWorldWeatherTest, moonPhasesHaveMwscriptCompatibleValues)
        {
            using Phase = MWRender::MoonState::Phase;

            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::New), 0);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::WaxingCrescent), 1);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::WaningCrescent), 1);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::FirstQuarter), 2);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::ThirdQuarter), 2);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::WaxingGibbous), 3);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::WaningGibbous), 3);
            EXPECT_EQ(MWRender::MoonState::phaseToInt(Phase::Full), 4);
        }

        // MASSER PHASES

        TEST(MWWorldWeatherTest, masserPhasesFullToWaningGibbousAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 2 and 9626, 11:57
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 2 + 11.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 2 + 11.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9626 + 11.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9626 + 11.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(1));
        }

        TEST(MWWorldWeatherTest, masserPhasesWaningGibbousToThirdQuarterAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 5 and 9629, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 4 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 5 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9628 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9629 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
        }

        TEST(MWWorldWeatherTest, masserPhasesThirdQuarterToWaningCrescentAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 8 and 9632, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 7 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 8 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9631 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9632 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(3));
        }

        TEST(MWWorldWeatherTest, masserPhasesWaningCrescentToNewAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 11 and 9635, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 10 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 11 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9634 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9635 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(4));
        }

        TEST(MWWorldWeatherTest, masserPhasesNewToWaxingCrescentAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 14 and 9638, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 13 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 14 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9637 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9638 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(5));
        }

        TEST(MWWorldWeatherTest, masserPhasesWaxingCrescentToFirstQuarterAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 17 and 9641, 2:57
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 17 + 2.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 17 + 2.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9641 + 2.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9641 + 2.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(6));
        }

        TEST(MWWorldWeatherTest, masserPhasesFirstQuarterToWaxingGibbousAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 20 and 9644, 5:57
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 20 + 5.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 20 + 5.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9644 + 5.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9644 + 5.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(7));
        }

        TEST(MWWorldWeatherTest, masserPhasesWaxingGibbousToFullAtCorrectTimes)
        {
            float dailyIncrement = 1.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 23 and 9647, 8:57
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 23 + 8.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 23 + 8.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9647 + 8.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9647 + 8.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(0));
        }

        // SECUNDA PHASES

        TEST(MWWorldWeatherTest, secundaPhasesFullToWaningGibbousAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 2 and 9626, 14:19
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 2 + 14.0f + 18.0f / 60.0f);
            timeStampAfter += (24.0f * 2 + 14.0f + 20.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9626 + 14.0f + 18.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9626 + 14.0f + 20.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(1));
        }

        TEST(MWWorldWeatherTest, secundaPhasesWaningGibbousToThirdQuarterAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 5 and 9629, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 4 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 5 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9628 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9629 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
        }

        TEST(MWWorldWeatherTest, secundaPhasesThirdQuarterToWaningCrescentAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 8 and 9632, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 7 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 8 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9631 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9632 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(3));
        }

        TEST(MWWorldWeatherTest, secundaPhasesWaningCrescentToNewAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 11 and 9635, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 10 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 11 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9634 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9635 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(4));
        }

        TEST(MWWorldWeatherTest, secundaPhasesNewToWaxingCrescentAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 14 and 9638, 0:00
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 13 + 23.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 14 + 0.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9637 + 23.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9638 + 0.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(4));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(5));
        }

        TEST(MWWorldWeatherTest, secundaPhasesWaxingCrescentToFirstQuarterAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 17 and 9641, 3:31
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 17 + 3.0f + 30.0f / 60.0f);
            timeStampAfter += (24.0f * 17 + 3.0f + 32.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9641 + 3.0f + 30.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9641 + 3.0f + 32.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(6));
        }

        TEST(MWWorldWeatherTest, secundaPhasesFirstQuarterToWaxingGibbousAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 20 and 9644, 7:07
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 20 + 7.0f + 6.0f / 60.0f);
            timeStampAfter += (24.0f * 20 + 7.0f + 8.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9644 + 7.0f + 6.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9644 + 7.0f + 8.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(7));
        }

        TEST(MWWorldWeatherTest, secundaPhasesWaxingGibbousToFullAtCorrectTimes)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 23 and 9647, 10:43
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 23 + 10.0f + 42.0f / 60.0f);
            timeStampAfter += (24.0f * 23 + 10.0f + 44.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 9647 + 10.0f + 42.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 9647 + 10.0f + 44.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(0));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(7));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(0));
        }

        // 24-DAY LOOP

        TEST(MWWorldWeatherTest, moonShouldApplySkippedIncrementsAfterFirstLoop)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 8 and 32, 3:16
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 8 + 3.0f + 15.0f / 60.0f);
            timeStampAfter += (24.0f * 8 + 3.0f + 17.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 32 + 3.0f + 15.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 32 + 3.0f + 17.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_LE(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_LE(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWithoutAHandoverShouldNotJumpAtTheEndOfTheLoop)
        {
            float dailyIncrement = 0.4f;
            float speed = 0.15f;
            float fadeEndAngle = 10.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 5.0f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 24 and 48, 23:59. Visible at midnight on the last day of the cycle, so no handover.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0 * 24 + 23.0 + 59.0 / 60.0);
            timeStampAfter += (24.0 * 25);
            timeStampBeforePostLoop += (24.0 * 48 + 23.0 + 59.0 / 60.0);
            timeStampAfterPostLoop += (24.0 * 49);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            // Under minimum speed, so 7.83 degrees an hour.
            float oneMinuteOfRotation = 180.0f / 23.0f / 60.0f;

            EXPECT_NEAR(afterState.mRotationFromHorizon, beforeState.mRotationFromHorizon, oneMinuteOfRotation);
            EXPECT_NEAR(
                afterStatePostLoop.mRotationFromHorizon, beforeStatePostLoop.mRotationFromHorizon, oneMinuteOfRotation);

            EXPECT_GT(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_GT(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        // FIXED RISE HOURS

        TEST(MWWorldWeatherTest, moonWithHalfDayIncrementShouldRiseAtTheSameHourEveryDay)
        {
            float dailyIncrement = 12.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 3 and 27, 17:03 (a daily increment of 12 hours doesn't advance the moon rise hour)
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 3 + 17.0f + 2.0f / 60.0f);
            timeStampAfter += (24.0f * 3 + 17.0f + 4.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 27 + 17.0f + 2.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 27 + 17.0f + 4.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_LE(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_LE(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWithHalfDayIncrementShouldSetAtTheSameHourEveryDay)
        {
            float dailyIncrement = 12.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 4 and 28, 5:57 (a daily increment of 12 hours doesn't advance the moon set hour)
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 4 + 5.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 4 + 5.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 28 + 5.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 28 + 5.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_GT(beforeState.mMoonAlpha, 0.0f);
            EXPECT_LE(afterState.mMoonAlpha, 0.0f);
            EXPECT_GT(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_LE(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        // NEGATIVE INCREMENT RISE HOURS

        TEST(MWWorldWeatherTest, moonWithNegativeNonZeroIncrementRisesEarlierEachDay)
        {
            float dailyIncrement = -1.0f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            // The moon appears an hour earlier for three consecutive days
            const float appearanceTimes[] = { 2.0f + 17.0f / 60.0f, 1.0f + 17.0f / 60.0f, 0.0f + 17.0f / 60.0f };
            int day = 9;
            for (float hour : appearanceTimes)
            {
                TimeStamp before, after;
                before += (24.0f * day + hour - 1.5f / 60.0f);
                after += (24.0f * day + hour + 1.5f / 60.0f);

                EXPECT_LE(moon.calculateState(before).mMoonAlpha, 0.0f) << "day " << day;
                EXPECT_GT(moon.calculateState(after).mMoonAlpha, 0.0f) << "day " << day;
                ++day;
            }

            TimeStamp beforePostLoop, afterPostLoop;
            beforePostLoop += (24.0f * 33 + 2.0f + 15.5f / 60.0f);
            afterPostLoop += (24.0f * 33 + 2.0f + 18.5f / 60.0f);

            EXPECT_LE(moon.calculateState(beforePostLoop).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(afterPostLoop).mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWithNegativeNonZeroIncrementKeepsRisingWhenItsRiseHourCrossesMidnight)
        {
            float dailyIncrement = -1.0f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 12 and 36, 0:17
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 12 + 0.0f + 16.0f / 60.0f);
            timeStampAfter += (24.0f * 12 + 0.0f + 18.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 36 + 0.0f + 16.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 36 + 0.0f + 18.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_LE(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_LE(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWithNegativeIncrementPhasesWaxingCrescentToFirstQuarterAtCorrectTimes)
        {
            float dailyIncrement = -1.0f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 17 and 41, 8:43
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 17 + 8.0f + 42.0f / 60.0f);
            timeStampAfter += (24.0f * 17 + 8.0f + 45.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 41 + 8.0f + 42.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 41 + 8.0f + 45.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(6));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(5));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(6));
        }

        TEST(MWWorldWeatherTest, moonWithNegativeIncrementPhasesThirdQuarterToWaningCrescentAtCorrectTimes)
        {
            float dailyIncrement = -1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 8 and 32, 16:45
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 8 + 16.0f + 43.0f / 60.0f);
            timeStampAfter += (24.0f * 8 + 16.0f + 47.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 32 + 16.0f + 43.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 32 + 16.0f + 47.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(3));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(3));
        }

        // RISE HOURS THAT SKIP A DAY

        TEST(MWWorldWeatherTest, moonWithLargeIncrementSkipsTheDayItsRiseHourReachesMidnight)
        {
            float dailyIncrement = 8.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            TimeStamp dayThreeMoonSetting, dayThreeMoonDark, dayFourMoonDark, dayFourMoonVisible, dayFourMoonSetting,
                dayFourMoonDarkAgain, dayFiveMoonNight;

            // Day 3's moon rose at 08:00 and sets at 01:58.
            dayThreeMoonSetting += (24.0f * 4 + 1.0f + 57.0f / 60.0f);
            dayThreeMoonDark += (24.0f * 4 + 1.0f + 59.0f / 60.0f);

            // Day 4's moon rose at 16:00 and becomes visible at 21:03.
            dayFourMoonDark += (24.0f * 4 + 21.0f + 2.0f / 60.0f);
            dayFourMoonVisible += (24.0f * 4 + 21.0f + 4.0f / 60.0f);

            // Day 4's moon sets, but the handover is delayed until 17:57, so no new rise.
            dayFourMoonSetting += (24.0f * 5 + 9.0f + 56.0f / 60.0f);
            dayFourMoonDarkAgain += (24.0f * 5 + 9.0f + 58.0f / 60.0f);

            // Day 5's moon remains dark after the handover because it's past the new visible range.
            dayFiveMoonNight += (24.0f * 5 + 21.0f + 4.0f / 60.0f);

            TimeStamp dayThreeMoonSettingPostLoop, dayThreeMoonDarkPostLoop, dayFourMoonDarkPostLoop,
                dayFourMoonVisiblePostLoop, dayFourMoonSettingPostLoop, dayFourMoonDarkAgainPostLoop,
                dayFiveMoonNightPostLoop;
            dayThreeMoonSettingPostLoop += (24.0f * 28 + 1.0f + 57.0f / 60.0f);
            dayThreeMoonDarkPostLoop += (24.0f * 28 + 1.0f + 59.0f / 60.0f);
            dayFourMoonDarkPostLoop += (24.0f * 28 + 21.0f + 2.0f / 60.0f);
            dayFourMoonVisiblePostLoop += (24.0f * 28 + 21.0f + 4.0f / 60.0f);
            dayFourMoonSettingPostLoop += (24.0f * 29 + 9.0f + 56.0f / 60.0f);
            dayFourMoonDarkAgainPostLoop += (24.0f * 29 + 9.0f + 58.0f / 60.0f);
            dayFiveMoonNightPostLoop += (24.0f * 29 + 21.0f + 4.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            EXPECT_GT(moon.calculateState(dayThreeMoonSetting).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayThreeMoonDark).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFourMoonDark).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(dayFourMoonVisible).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(dayFourMoonSetting).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFourMoonDarkAgain).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFiveMoonNight).mMoonAlpha, 0.0f);

            EXPECT_GT(moon.calculateState(dayThreeMoonSettingPostLoop).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayThreeMoonDarkPostLoop).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFourMoonDarkPostLoop).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(dayFourMoonVisiblePostLoop).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(dayFourMoonSettingPostLoop).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFourMoonDarkAgainPostLoop).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(dayFiveMoonNightPostLoop).mMoonAlpha, 0.0f);
        }

        // RISE HOUR HANDOVER

        TEST(MWWorldWeatherTest, moonHandsOverBehindTheDaytimeFadeBeforeSunrise)
        {
            float dailyIncrement = 10.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 7.0f;
            float fadeInFinish = 8.0f;
            float fadeOutStart = 2.0f;
            float fadeOutFinish = 3.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 5 and 17, 7:00. This moon's handover should be at 2:59, so it wouldn't become visible at this point
            // unless the moon has correctly switched to Day 5's rise hour.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 5 + 6.0f + 59.0f / 60.0f);
            timeStampAfter += (24.0f * 5 + 7.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 17 + 6.0f + 59.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 17 + 7.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_LE(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_LE(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWaitsToHandOverUntilItSetsAfterSunrise)
        {
            float dailyIncrement = 10.0f;
            float speed = 0.5f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 11.0f;
            float fadeInFinish = 12.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            // Days 6 and 18, 11:57. The fade at 9:59 is after sunrise, so it isn't enough for handover. The moon keeps
            // yesterday's rise hour until it sets.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 6 + 11.0f + 56.0f / 60.0f);
            timeStampAfter += (24.0f * 6 + 11.0f + 58.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 18 + 11.0f + 56.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 18 + 11.0f + 58.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_GT(beforeState.mMoonAlpha, 0.0f);
            EXPECT_LE(afterState.mMoonAlpha, 0.0f);
            EXPECT_GT(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_LE(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonPhaseTurnsOverWithTheRiseHour)
        {
            float dailyIncrement = 10.0f;
            float speed = 1.0f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 4.0f;
            float fadeInFinish = 5.0f;
            float fadeOutStart = 2.0f;
            float fadeOutFinish = 3.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Days 5 and 29, 2:59. The moon phase should change at the same moment as the rise hour.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 5 + 2.0f + 57.0f / 60.0f);
            timeStampAfter += (24.0f * 5 + 3.0f + 1.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 29 + 2.0f + 57.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 29 + 3.0f + 1.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_EQ(beforeState.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterState.mPhase, static_cast<MWRender::MoonState::Phase>(2));
            EXPECT_EQ(beforeStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(1));
            EXPECT_EQ(afterStatePostLoop.mPhase, static_cast<MWRender::MoonState::Phase>(2));
        }

        // DAY LENGTH

        TEST(MWWorldWeatherTest, moonCrossesTheSkyAtAMultipleOfDayLength)
        {
            float dailyIncrement = 10.0f;
            float speed = 5.0f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 13.0f;
            float fadeInFinish = 14.0f;
            float fadeOutStart = 11.0f;
            float fadeOutFinish = 12.0f;
            float axisOffset = 50.0f;
            float sunriseHour = 5.0f;
            float sunsetHour = 19.0f;

            // Days 2 and 14, 14:13. A 14 hour day makes the moon slower than a 12 hour day.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 2 + 14.0f + 11.0f / 60.0f);
            timeStampAfter += (24.0f * 2 + 14.0f + 15.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 14 + 14.0f + 11.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 14 + 14.0f + 15.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_GT(beforeState.mMoonAlpha, 0.0f);
            EXPECT_LE(afterState.mMoonAlpha, 0.0f);
            EXPECT_GT(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_LE(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonHandsOverBehindTheDaytimeFadeBeforeALaterSunrise)
        {
            float dailyIncrement = 10.0f;
            float speed = 0.3f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 10.0f;
            float fadeInFinish = 11.0f;
            float fadeOutStart = 6.0f;
            float fadeOutFinish = 7.0f;
            float axisOffset = 35.0f;
            float sunriseHour = 10.0f;
            float sunsetHour = 18.0f;

            // Days 3 and 15, 10:00. The fade at 6:59 is before the sunrise, so the handover occurs.
            TimeStamp timeStampBefore, timeStampAfter, timeStampBeforePostLoop, timeStampAfterPostLoop;
            timeStampBefore += (24.0f * 3 + 9.0f + 58.0f / 60.0f);
            timeStampAfter += (24.0f * 3 + 10.0f + 2.0f / 60.0f);
            timeStampBeforePostLoop += (24.0f * 15 + 9.0f + 58.0f / 60.0f);
            timeStampAfterPostLoop += (24.0f * 15 + 10.0f + 2.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            MWRender::MoonState beforeState = moon.calculateState(timeStampBefore);
            MWRender::MoonState afterState = moon.calculateState(timeStampAfter);
            MWRender::MoonState beforeStatePostLoop = moon.calculateState(timeStampBeforePostLoop);
            MWRender::MoonState afterStatePostLoop = moon.calculateState(timeStampAfterPostLoop);

            EXPECT_LE(beforeState.mMoonAlpha, 0.0f);
            EXPECT_GT(afterState.mMoonAlpha, 0.0f);
            EXPECT_LE(beforeStatePostLoop.mMoonAlpha, 0.0f);
            EXPECT_GT(afterStatePostLoop.mMoonAlpha, 0.0f);
        }

        // SPEED LIMITS

        TEST(MWWorldWeatherTest, moonSlowerThanTheMinimumCrossesTheSkyAtTheMinimumRate)
        {
            float dailyIncrement = 10.0f;
            float speed = 0.1f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 10.0f;
            float fadeInFinish = 11.0f;
            float fadeOutStart = 6.0f;
            float fadeOutFinish = 7.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Day 2, 17:04. The moon needs minimum speed to become visible in the evening.
            TimeStamp timeStampBefore, timeStampAfter;
            timeStampBefore += (24.0f * 2 + 17.0f + 2.0f / 60.0f);
            timeStampAfter += (24.0f * 2 + 17.0f + 5.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            EXPECT_LE(moon.calculateState(timeStampBefore).mMoonAlpha, 0.0f);
            EXPECT_GT(moon.calculateState(timeStampAfter).mMoonAlpha, 0.0f);
        }

        TEST(MWWorldWeatherTest, moonWithNegativeSpeedNeverRises)
        {
            float dailyIncrement = 1.2f;
            float speed = -15.0f;
            float fadeEndAngle = 30.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            // A moon with negative non-zero speed never rises throughout the day.
            for (int minute = 0; minute < 24 * 60; ++minute)
            {
                TimeStamp time;
                time += (24.0f * 3 + minute / 60.0f);
                EXPECT_LE(moon.calculateState(time).mMoonAlpha, 0.0f) << "minute " << minute;
            }
        }

        TEST(MWWorldWeatherTest, moonWithZeroSpeedRisesAtMinimumButNegativeZeroSpeedDoesNot)
        {
            float dailyIncrement = 1.0f;
            float fadeEndAngle = 40.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 0.5f;
            float fadeInStart = 14.0f;
            float fadeInFinish = 15.0f;
            float fadeOutStart = 7.0f;
            float fadeOutFinish = 10.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 35.0f;

            // Day 3, 02:00. Morrowind treats -0.0 speed differently than 0.0
            TimeStamp time;
            time += (24.0f * 3 + 2.0f);

            MWWorld::MoonModel noSpeed
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, 0.0f,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);
            MWWorld::MoonModel negativeZeroSpeed
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, -0.0f,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            EXPECT_GT(noSpeed.calculateState(time).mMoonAlpha, 0.0f);
            EXPECT_LE(negativeZeroSpeed.calculateState(time).mMoonAlpha, 0.0f);
        }

        // FADE ANGLES

        TEST(MWWorldWeatherTest, moonWithEarlyFadeAngleGreaterThanFadeEndAngleIsNeverInvisible)
        {
            float dailyIncrement = 1.2f;
            float speed = 0.6f;
            float fadeEndAngle = 1.0f;
            float fadeStartAngle = 50.0f;
            float moonShadowEarlyFadeAngle = 10.0f;
            float fadeInStart = 0.0f;
            float fadeInFinish = 0.0f;
            float fadeOutStart = 0.0f;
            float fadeOutFinish = 0.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 50.0f;

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            // An early fade angle > fade end angle leaves no unlit angle, so this moon is never fully transparent.
            for (int minute = 0; minute < 24 * 60; ++minute)
            {
                TimeStamp time;
                time += (24.0f * 3 + minute / 60.0f);
                EXPECT_GT(moon.calculateState(time).mMoonAlpha, 0.0f) << "minute " << minute;
            }
        }

        TEST(MWWorldWeatherTest, moonAtTheHorizonIsInvisibleWithEarlyFadeAngleEqualToFadeEndAngle)
        {
            float dailyIncrement = 0.0f;
            float speed = 0.0f;
            float fadeEndAngle = 0.0f;
            float fadeStartAngle = 0.0f;
            float moonShadowEarlyFadeAngle = 0.0f;
            float fadeInStart = 0.0f;
            float fadeInFinish = 0.0f;
            float fadeOutStart = 0.0f;
            float fadeOutFinish = 0.0f;
            float sunriseHour = 6.0f;
            float sunsetHour = 18.0f;
            float axisOffset = 0.0f;

            // Day 3, 12:00 and 23:30. With every angle at zero the moon can still reach invisibility past the horizon.
            TimeStamp midCrossing, pastTheHorizon;
            midCrossing += (24.0f * 3 + 12.0f);
            pastTheHorizon += (24.0f * 3 + 23.0f + 30.0f / 60.0f);

            MWWorld::MoonModel moon
                = MWWorld::MoonModel(fadeInStart, fadeInFinish, fadeOutStart, fadeOutFinish, axisOffset, speed,
                    dailyIncrement, fadeStartAngle, fadeEndAngle, moonShadowEarlyFadeAngle, sunriseHour, sunsetHour);

            EXPECT_GT(moon.calculateState(midCrossing).mMoonAlpha, 0.0f);
            EXPECT_LE(moon.calculateState(pastTheHorizon).mMoonAlpha, 0.0f);
        }
    }
}
