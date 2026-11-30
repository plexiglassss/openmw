#ifndef GAME_MWWORLD_WEATHER_H
#define GAME_MWWORLD_WEATHER_H

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <osg/Vec4f>

#include <components/esm/refid.hpp>
#include <components/fallback/fallback.hpp>
#include <components/misc/rng.hpp>
#include <components/vfs/pathutil.hpp>

#include "../mwbase/soundmanager.hpp"

#include "../mwrender/skyutil.hpp"

namespace ESM
{
    struct Region;
    struct RegionWeatherState;
    class ESMWriter;
    class ESMReader;
}

namespace MWRender
{
    class RenderingManager;
}

namespace Loading
{
    class Listener;
}

namespace Fallback
{
    class Map;
}

namespace MWWorld
{
    class TimeStamp;

    /// A strike's pulse in flash decays: flash, dark, return.
    inline constexpr float sLightningPulse = 6.f;

    float decayFlash(float brightness, float decrement, float seconds);
    osg::Vec3f lightningDirection(Misc::Rng::Generator prng);
    /// The strike's channel shape, from a copy of the generator.
    std::uint32_t lightningSeed(Misc::Rng::Generator prng);
    /// The channel's glow after a strike, zero to one.
    struct LightningStrokes
    {
        /// Every return stroke, then a short afterglow.
        float mTrunk = 0.f;
        /// The first stroke alone.
        float mBranches = 0.f;
    };

    /// Return strokes after a strike: one at each start.
    LightningStrokes lightningStrokes(std::uint32_t seed, float seconds);
    /// The bolt's pulse, with flash decays left before it ends.
    MWRender::Lightning lightningPulse(
        const osg::Vec3f& direction, float brightness, float peak, float left, const LightningStrokes& strokes);

    /// How often a weather's thunder strikes, and its sounds.
    struct Thunder
    {
        float mFrequency = 0.f;
        float mThreshold = 0.f;
        float mFlashDecrement = 0.f;
        std::array<ESM::RefId, 4> mSounds;
    };

    /// Chance of a strike over a step past the threshold.
    float thunderChance(const Thunder& thunder, float transitionRatio, float elapsedSeconds);

    /// A strike's flash colour, white or in the air's hue.
    osg::Vec4f flashColour(float brightness, const osg::Vec3f& air, bool tinted);

    /// Adds a strike's flash to the weather's colours.
    void addFlash(MWRender::WeatherResult& result, const osg::Vec4f& flash);

    struct Moon
    {
        std::string_view mName;
        MWRender::MoonState::Phase mPhase;
        unsigned int mPhaseValue;
        float mAlpha;
    };

    enum NightDayMode
    {
        Default = 0,
        ExteriorNight = 1,
        InteriorDay = 2
    };

    struct WeatherSetting
    {
        float mPreSunriseTime;
        float mPostSunriseTime;
        float mPreSunsetTime;
        float mPostSunsetTime;
    };

    struct TimeOfDaySettings
    {
        float mNightStart;
        float mNightEnd;
        float mDayStart;
        float mDayEnd;

        std::map<std::string, WeatherSetting> mSunriseTransitions;

        float mStarsPostSunsetStart;
        float mStarsPreSunriseFinish;
        float mStarsFadingDuration;

        WeatherSetting getSetting(const std::string& type) const
        {
            std::map<std::string, WeatherSetting>::const_iterator it = mSunriseTransitions.find(type);
            if (it != mSunriseTransitions.end())
            {
                return it->second;
            }
            else
            {
                return { 1.f, 1.f, 1.f, 1.f };
            }
        }

        void addSetting(const std::string& type)
        {
            WeatherSetting setting = { Fallback::Map::getFloat("Weather_" + type + "_Pre-Sunrise_Time"),
                Fallback::Map::getFloat("Weather_" + type + "_Post-Sunrise_Time"),
                Fallback::Map::getFloat("Weather_" + type + "_Pre-Sunset_Time"),
                Fallback::Map::getFloat("Weather_" + type + "_Post-Sunset_Time") };

            mSunriseTransitions[type] = setting;
        }
    };

    /// Interpolates between 4 data points (sunrise, day, sunset, night) based on the time of day.
    /// The template value could be a floating point number, or a color.
    template <typename T>
    class TimeOfDayInterpolator
    {
    public:
        explicit TimeOfDayInterpolator()
            : mSunriseValue()
            , mDayValue()
            , mSunsetValue()
            , mNightValue()
        {
        }

        TimeOfDayInterpolator(const T& sunrise, const T& day, const T& sunset, const T& night)
            : mSunriseValue(sunrise)
            , mDayValue(day)
            , mSunsetValue(sunset)
            , mNightValue(night)
        {
        }

        T getValue(const float gameHour, const TimeOfDaySettings& timeSettings, const std::string& prefix) const;

        const T& getSunriseValue() const { return mSunriseValue; }
        const T& getDayValue() const { return mDayValue; }
        const T& getSunsetValue() const { return mSunsetValue; }
        const T& getNightValue() const { return mNightValue; }

        void setSunriseValue(const T& sunriseValue) { mSunriseValue = sunriseValue; }
        void setDayValue(const T& dayValue) { mDayValue = dayValue; }
        void setSunsetValue(const T& sunsetValue) { mSunsetValue = sunsetValue; }
        void setNightValue(const T& nightValue) { mNightValue = nightValue; }

        void blank()
        {
            mSunriseValue = {};
            mDayValue = {};
            mSunsetValue = {};
            mNightValue = {};
        }

    private:
        T mSunriseValue, mDayValue, mSunsetValue, mNightValue;
    };

    /// Clear air's visibility by weather index, in perceived metres.
    constexpr std::array<float, 10> sWeatherVisibility{ 40000.f, 25000.f, 10000.f, 15000.f, 10000.f, 10000.f, 10000.f,
        10000.f, 10000.f, 10000.f };

    // Standard MWScript weather indices. Custom records can retain one of these
    // indices with their own particle models; other indices have no implicit
    // ash, blight or snow rendering classification.
    inline constexpr int sAshstormWeather = 6;
    inline constexpr int sBlightWeather = 7;
    inline constexpr int sSnowWeather = 8;
    inline constexpr int sBlizzardWeather = 9;

    /// Defines a single weather setting (according to INI)
    class Weather
    {
    public:
        static std::string_view getRecordType() { return "Weather"; }

        static osg::Vec3f defaultDirection();

        ESM::RefId mId;
        std::string mName;
        VFS::Path::Normalized mCloudTexture;
        VFS::Path::Normalized mParticleEffect;
        VFS::Path::Normalized mRainEffect;

        // Sound effects
        // This is used for Blight, Ashstorm and Blizzard (Bloodmoon)
        ESM::RefId mAmbientLoopSoundID;
        // This is used for Rain and Thunderstorm
        ESM::RefId mRainLoopSoundID;

        std::array<ESM::RefId, 4> mThunderSoundID;

        // Sky (atmosphere) color
        TimeOfDayInterpolator<osg::Vec4f> mSkyColor;
        // Fog color
        TimeOfDayInterpolator<osg::Vec4f> mFogColor;
        // Ambient lighting color
        TimeOfDayInterpolator<osg::Vec4f> mAmbientColor;
        // Sun (directional) lighting color
        TimeOfDayInterpolator<osg::Vec4f> mSunColor;

        // Fog depth/density
        TimeOfDayInterpolator<float> mLandFogDepth;

        // Color modulation for the sun itself during sunset
        osg::Vec4f mSunDiscSunsetColor;

        osg::Vec3f mStormDirection;
        osg::Vec3f mStormParticleRotation;
        int mScriptId;

        // Used by scripts to animate signs, etc based on the wind (GetWindSpeed)
        float mWindSpeed;

        // Cloud animation speed multiplier
        float mCloudSpeed;

        // Value between 0 and 1, defines the strength of the sun glare effect.
        // Also appears to modify how visible the sun, moons, and stars are for various weather effects.
        float mGlareView;

        // Clear air's visibility in perceived metres.
        float mVisibility = 0.f;

        // Fog factor and offset used with distant land rendering.
        struct
        {
            float FogFactor;
            float FogOffset;
        } mDL;

        // How fast does rain travel down?
        // In Morrowind.ini this is set globally, but we may want to change it per weather later.
        float mRainSpeed;

        // How often does a new rain mesh spawn?
        float mRainEntranceSpeed;

        // Maximum count of rain particles
        int mRainMaxRaindrops;

        // Radius of rain effect
        float mRainDiameter;

        // Transition threshold to spawn rain
        float mRainThreshold;

        // Height of rain particles spawn
        float mRainMinHeight;
        float mRainMaxHeight;

        float mCloudsMaximumPercent;
        float mTransitionDelta;

        // Note: In MW, only thunderstorms support these attributes, but in the interest of making weather more
        // flexible, these settings are imported for all weather types. Only thunderstorms will normally have any
        // non-zero values.
        float mThunderFrequency;
        float mThunderThreshold;
        float mFlashDecrement;

        // Note: For Weather Blight, there is a "Disease Chance" (=0.1) setting. But according to MWSFD this feature
        // is broken in the vanilla game and was disabled.

        float transitionDelta() const;
        float cloudBlendFactor(const float transitionRatio) const;

        MWRender::Lightning calculateThunder(
            float transitionRatio, float elapsedSeconds, bool isPaused, std::vector<ESM::RefId>& sounds);

        /// The current record's thunder, including live Lua changes.
        Thunder thunder() const;

        /// Clear-air visibility for the renderer, with the stock weather fallback.
        float visibility() const;

        /// Whether the flash takes the storm air's hue.
        bool tintsFlash() const;

        void blank();

    private:
        float mFlashBrightness;
        /// Vanilla's flash just after the latest strike.
        float mFlashPeak = 0.f;
        /// Flash decays until the pulse hands the sun back.
        float mPulseLeft = 0.f;
        osg::Vec3f mLightningDirection{ 0.f, 0.f, 1.f };
        /// The latest strike's channel seed and age.
        std::uint32_t mStrikeSeed = 0;
        float mStrikeSeconds = 0.f;

        void flashDecrement(float decrement, float elapsedSeconds);
        ESM::RefId lightningAndThunder(const Thunder& thunder);

    public:
        // Is this an ash storm / blight storm? If so, the following will happen:
        // - The particles and clouds will be oriented so they appear to come from the Red Mountain.
        // - Characters will animate their hand to protect eyes from the storm when looking in its direction (idlestorm
        // animation)
        // - Slower movement when walking against the storm (fStromWalkMult)
        bool mIsStorm;
        bool mRipplesEnabled;
        bool mUseTorches;
        bool mOcclusionEnabled;
    };

    class WeatherStore;

    /// A class for storing a region's weather.
    class RegionWeather
    {
    public:
        explicit RegionWeather(const ESM::Region& region);
        explicit RegionWeather(const ESM::RegionWeatherState& state);

        operator ESM::RegionWeatherState() const;

        void setChances(const std::map<ESM::RefId, uint8_t>& chances, const WeatherStore& store);
        const std::map<ESM::RefId, uint8_t>& getChances() const { return mChances; }
        uint8_t getChance(ESM::RefId weather) const;

        void setWeather(ESM::RefId weatherID);

        /// Rolls a weather from the chances when none is chosen.
        ESM::RefId getWeather(const WeatherStore& store, Misc::Rng::Generator& prng);

        /// The chosen weather, or none until the game rolls one.
        const Weather* findWeather(const WeatherStore& store) const;

    private:
        ESM::RefId mWeather;
        std::map<ESM::RefId, uint8_t> mChances;

        void chooseNewWeather(const WeatherStore& store, Misc::Rng::Generator& prng);
    };

    /// A class that acts as a model for the moons.
    class MoonModel
    {
    public:
        MoonModel(const std::string& name);
        MoonModel(float fadeInStart, float fadeInFinish, float fadeOutStart, float fadeOutFinish, float axisOffset,
            float speed, float dailyIncrement, float fadeStartAngle, float fadeEndAngle, float moonShadowEarlyFadeAngle,
            float sunriseHour, float sunsetHour);

        MWRender::MoonState calculateState(const TimeStamp& gameTime) const;

    private:
        struct CycleDay
        {
            float mRiseHour{};
            float mHandoverHour{};
        };

        // Time constant for Morrowind parity.
        static constexpr float sOneMinute = 0.0167f;

        static constexpr float sRiseHourEpsilon = 1e-4f;

        // The moon repeats itself over this cycle.
        static constexpr int sDaysPerPhase = 3;
        static constexpr int sPhasesPerCycle = 8;
        static constexpr int sDaysPerCycle = sDaysPerPhase * sPhasesPerCycle;

        // This arises from the start date of 16 Last Seed, 427 (with 17 increments).
        // TODO: Find an alternate formula that doesn't rely on this day being fixed.
        static constexpr int sStartIncrements = 17;

        float mFadeInStart;
        float mFadeInFinish;
        float mFadeOutStart;
        float mFadeOutFinish;
        float mAxisOffset;
        float mSpeed;
        float mDegreesPerHour;
        float mDailyIncrement;
        float mFadeStartAngle;
        float mFadeEndAngle;
        float mMoonShadowEarlyFadeAngle;
        float mSunriseHour;
        float mSunsetHour;

        CycleDay mCycle[sDaysPerCycle];

        static float hourOfDay(float hours);
        static int dayOfCycle(int gameDay);
        static MWRender::MoonState::Phase phase(int gameDay, bool postHandover);

        void calculateSettings();
        void buildCycle();

        float hoursUntilVisible() const;
        float hoursUntilInvisible() const;
        float riseHour(int gameDay) const;
        float handoverHour(float prevRiseHour, float nextRiseHour) const;
        float rotation(float hours) const;
        float angle(float gameHour, float riseHour) const;
        float shadowBlend(float angle) const;
        float hourlyAlpha(float gameHour) const;
        float earlyMoonShadowAlpha(float angle) const;
    };

    class WeatherStore
    {
        std::vector<Weather> mInitial;
        std::unordered_map<ESM::RefId, Weather> mStatic;
        std::vector<Weather*> mShared;

    public:
        WeatherStore() = default;
        WeatherStore(const WeatherStore&) = delete;
        WeatherStore& operator=(const WeatherStore&) = delete;

        void reset();

        size_t getSize() const { return mShared.size(); }
        const Weather* at(size_t index) const { return mShared.at(index); }

        const Weather* search(ESM::RefId id) const;
        const Weather* find(ESM::RefId id) const;
        Weather* search(ESM::RefId id);

        Weather* insertStatic(const Weather& item);
        void eraseStatic(ESM::RefId id);

        auto begin() const { return mShared.begin(); }
        auto end() const { return mShared.end(); }
    };

    /// Interface for weather settings
    class WeatherManager
    {
    public:
        // Have to pass fallback and Store, can't use singleton since World isn't fully constructed yet at the time
        WeatherManager(
            MWRender::RenderingManager& rendering, MWWorld::ESMStore& store, MWWorld::WeatherStore& weatherStore);
        ~WeatherManager();

        /**
         * Change the weather in the specified region by id of the weather
         * @param region that should be changed
         * @param ID of the weather setting to shift to
         */
        void changeWeather(ESM::RefId regionID, ESM::RefId weatherID);
        void modRegion(ESM::RefId regionID, const std::map<ESM::RefId, uint8_t>& chances);
        const std::map<ESM::RefId, uint8_t>& getRegionChances(ESM::RefId regionID) const;
        void playerTeleported(const ESM::RefId& playerRegion, bool isExterior);

        /**
         * Per-frame update
         * @param duration
         * @param paused
         */
        void update(float duration, bool paused, const TimeStamp& time, bool isExterior);

        void stopSounds();

        float getWindSpeed() const;
        NightDayMode getNightDayMode() const;

        /// Are we in an ash or blight storm?
        bool isInStorm() const;

        void advanceTime(double hours, bool incremental);

        /// The region's chosen weather; reading never rolls one.
        const Weather* getRegionWeather(ESM::RefId region) const;

        const Weather* getWeather() { return mWeatherStore->search(mCurrentWeather); }

        const Weather* getNextWeather() { return mWeatherStore->search(mNextWeather); }

        float getTransitionFactor() const { return mTransitionFactor; }

        bool useTorches(float hour) const;

        float getSunPercentage(float hour) const;

        float getSunVisibility() const;

        std::vector<Moon> getCurrentMoons(const TimeStamp& time) const;

        void write(ESM::ESMWriter& writer, Loading::Listener& progress) const;

        bool readRecord(ESM::ESMReader& reader, uint32_t type);

        void clear();

    private:
        MWWorld::ESMStore& mStore;
        MWRender::RenderingManager& mRendering;
        float mSunriseTime;
        float mSunsetTime;
        float mSunriseDuration;
        float mSunsetDuration;
        float mSunPreSunsetTime;

        TimeOfDaySettings mTimeSettings;

        // fading of night skydome
        TimeOfDayInterpolator<float> mNightFade;

        float mHoursBetweenWeatherChanges;

        // underwater fog not really related to weather, but we handle it here because it's convenient
        TimeOfDayInterpolator<float> mUnderwaterFog;

        WeatherStore* mWeatherStore;
        MoonModel mMasser;
        MoonModel mSecunda;

        float mWindSpeed;
        float mCurrentWindSpeed;
        float mNextWindSpeed;
        bool mIsStorm;
        bool mUseTorches;

        ESM::RefId mCurrentRegion;
        float mTimePassed;
        bool mFastForward;
        float mWeatherUpdateTime;
        float mTransitionFactor;
        NightDayMode mNightDayMode;
        ESM::RefId mCurrentWeather;
        ESM::RefId mNextWeather;
        ESM::RefId mQueuedWeather;
        std::map<ESM::RefId, RegionWeather> mRegions;

        MWBase::Sound* mAmbientSound{ nullptr };
        ESM::RefId mPlayingAmbientSoundID;
        MWBase::Sound* mRainSound{ nullptr };
        ESM::RefId mPlayingRainSoundID;

        struct ThunderSound
        {
            ESM::RefId mId;
            float mDelay;
        };
        std::vector<ThunderSound> mThunderSounds;

        void importRegions();

        void regionalWeatherChanged(const ESM::RefId& regionID, RegionWeather& region);
        bool updateWeatherTime();
        bool updateWeatherRegion(const ESM::RefId& playerRegion);
        void updateWeatherTransitions(const float elapsedRealSeconds);
        void forceWeather(ESM::RefId weatherID);

        bool inTransition() const;
        void addWeatherTransition(ESM::RefId weatherID);

        MWRender::WeatherResult calculateWeatherResult(
            float gameHour, float elapsedSeconds, bool isPaused, std::vector<ESM::RefId>& sounds) const;
        MWRender::WeatherResult calculateResult(const Weather& weather, const float gameHour) const;
        MWRender::WeatherResult calculateTransitionResult(
            const Weather& currentWeather, const Weather& nextWeather, const float factor, const float gameHour) const;
        float calculateWindSpeed(const Weather& weather, float currentSpeed) const;
    };
}

#endif // GAME_MWWORLD_WEATHER_H
