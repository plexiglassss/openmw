#ifndef OPENMW_COMPONENTS_RESOURCE_STATSOVERLAY_H
#define OPENMW_COMPONENTS_RESOURCE_STATSOVERLAY_H

#include "stats.hpp"

#include <osg/Image>
#include <osg/Timer>
#include <osg/ref_ptr>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics
{
    class BlackBox;
    class ScopeRegistry;
    struct TimingRow;
}

namespace osg
{
    class Stats;
}

namespace osgText
{
    class Font;
}

namespace osgViewer
{
    class Viewer;
}

namespace Resource
{
    /// The classic camera a row belongs to.
    enum class StatsLayer : std::uint8_t
    {
        Profiler,
        Resources,
    };

    /// What a rectangle draws from the rings.
    enum class StatsFill : std::uint8_t
    {
        Solid,
        /// One timeline row's bars.
        Blocks,
        Markers,
        Graph,
    };

    /// A glyph or a filled rectangle, in stats units.
    struct StatsQuad
    {
        /// Left, bottom, right, top; a glyph's pen and baseline.
        float mRect[4];
        /// RGBA, one byte each.
        std::uint32_t mColour;
        /// Character, layer, fill and its row, a byte each.
        std::uint32_t mGlyph;
    };

    /// Pixels from the bottom left: (unit - origin) * scale.
    struct StatsProjection
    {
        float mX = 0;
        float mY = 0;
        float mScale = 1;
    };

    class StatsGrid;

    StatsProjection profilerProjection(const ProfilerLayout& layout, int width, int height);

    StatsProjection resourceProjection(const ResourceLayout& layout, int width, int height);

    std::uint32_t packColour(const osg::Vec4f& colour);

    /// Timeline units for a time, as classic places bars.
    double blockUnits(const ProfilerLayout& layout, double seconds);

    /// Where a scope shows on the detail levels.
    struct StatsScopeGroup
    {
        std::string_view mGroup;
        std::string_view mLabel;
    };

    /// @return "Other" and the name for an unlisted scope.
    StatsScopeGroup statsScopeGroup(std::string_view scope);

    /// The detail level's timelines, top down.
    enum class StatsTrack : std::uint8_t
    {
        Gpu,
        Record,
        Main,
        /// Ranked, but drawn on no track.
        None,
    };

    /// One scope over the detail window, in microseconds.
    struct FrameScope
    {
        std::string_view mLabel;
        StatsTrack mTrack = StatsTrack::None;
        /// Median offsets from its track's frame start.
        float mBegin = 0;
        float mEnd = 0;
        /// Median time, the block's width.
        float mP50 = 0;
        /// Time less nested scopes on its track, per frame.
        float mOwnP50 = 0;
        float mOwnP95 = 0;
        /// Drawn dim and left out of the ranking.
        bool mWait = false;
        /// Ran in too few frames for a track.
        bool mEvent = false;
        float mLast = 0;
        /// Seconds since it last ran.
        float mAge = 0;
    };

    /// Where the frame view's parts ended, in units.
    struct FramePlacement
    {
        /// The ranking's header baseline.
        float mRanking = 0;
        float mBottom = 0;
    };

    /// Tracks, then events, then the ranking, top down.
    FramePlacement layOutFrame(StatsGrid& grid, const ProfilerLayout& layout, float top, float right, float advance,
        std::span<FrameScope> scopes);

    /// Scope times for the offline stats file, not the display.
    class ScopeStats
    {
    public:
        /// Each timed non-classic scope as "<name> time taken", seconds.
        void write(const Diagnostics::TimingRow& row, const Diagnostics::ScopeRegistry& registry, osg::Stats& stats,
            unsigned frame);

    private:
        /// Per scope slot, empty for classic scopes.
        std::vector<std::string> mKeys;
    };

    /// ASCII 32 to 127 in a grid of equal cells.
    struct StatsAtlas
    {
        static constexpr int sColumns = 16;
        static constexpr int sRows = 6;

        /// One byte of coverage per texel, rows top down.
        osg::ref_ptr<osg::Image> mImage;
        int mCellWidth = 0;
        int mCellHeight = 0;
        /// Rows above the baseline.
        int mAscent = 0;
        /// Columns left of the pen.
        int mPad = 0;
        float mAdvance = 0;
        int mPixels = 0;
    };

    /// Rasterises the font once at a pixel size.
    StatsAtlas bakeStatsAtlas(osgText::Font& font, int pixels);

    /// Rows of text cells and rectangles, fixed in size.
    class StatsGrid
    {
    public:
        static constexpr std::size_t sRows = 192;
        static constexpr std::size_t sColumns = 64;
        static constexpr std::size_t sRects = 192;

        struct Row
        {
            float mX = 0;
            float mY = 0;
            std::uint32_t mColour = 0;
            StatsLayer mLayer = StatsLayer::Profiler;
        };

        void clear();

        /// @return The row, or sRows when the grid is full.
        std::size_t addRow(float x, float y, std::uint32_t colour, StatsLayer layer, std::string_view text = {});

        /// @return The rectangle, or sRects when the grid is full.
        std::size_t addRect(float left, float bottom, float right, float top, std::uint32_t colour, StatsLayer layer,
            StatsFill fill = StatsFill::Solid, std::size_t index = 0);

        /// Sets the extent of an earlier rectangle.
        void setRect(std::size_t rect, float left, float bottom, float right, float top);

        /// Writes text, blanking the field; zero width reaches row end.
        void write(std::size_t row, std::size_t column, std::string_view text, std::size_t width = 0);

        /// Fixed decimals, padded on the left to a minimum width.
        void writeValue(std::size_t row, std::size_t column, double value, int decimals, std::size_t minWidth,
            std::size_t width = 0);

        char cell(std::size_t row, std::size_t column) const { return mCells[row * sColumns + column]; }

        const Row& row(std::size_t index) const { return mRows[index]; }

        std::size_t rows() const { return mUsedRows; }

        /// Changes whenever a cell or rectangle does.
        std::uint64_t version() const { return mVersion; }

        /// Rectangles, then one quad per glyph.
        std::size_t quadCount() const;

        /// @param advance Units from one cell to the next.
        void writeQuads(std::span<StatsQuad> out, float advance) const;

    private:
        std::array<Row, sRows> mRows{};
        std::array<char, sRows * sColumns> mCells{};
        std::array<StatsQuad, sRects> mRects{};
        std::size_t mUsedRows = 0;
        std::size_t mUsedRects = 0;
        std::uint64_t mVersion = 0;
    };

    /// Timeline and graph samples, laid out as stats.frag reads.
    class StatsRings
    {
    public:
        static constexpr std::size_t sFrames = 32;
        static constexpr std::size_t sRows = 128;
        /// Rows from here hold scope slots.
        static constexpr std::size_t sScopeRows = 64;
        static constexpr std::size_t sSeries = 24;
        static constexpr std::size_t sSamples = 2048;
        static constexpr std::size_t sBlockWords = 4;
        static constexpr std::size_t sBlockBase = sFrames * 2;
        static constexpr std::size_t sSampleBase = sBlockBase + sRows * sFrames * sBlockWords;
        static constexpr std::size_t sWords = sSampleBase + sSeries * sSamples;

        /// The frame, then its step from the previous one.
        static std::size_t stepWord(unsigned frame) { return frame % sFrames * 2; }

        /// The frame, begin, end, and end at the top.
        static std::size_t blockWord(std::size_t row, unsigned frame)
        {
            return sBlockBase + (row * sFrames + frame % sFrames) * sBlockWords;
        }

        static std::size_t sampleWord(std::size_t series, std::uint32_t sample)
        {
            return sSampleBase + series * sSamples + sample % sSamples;
        }

        /// @param words Memory of sWords words, written only.
        void attach(std::span<std::uint32_t> words) { mWords = words; }

        bool attached() const { return !mWords.empty(); }

        /// @param units From the previous frame's reference time.
        void setStep(unsigned frame, float units);

        /// Units from the frame's reference time.
        void setBlock(std::size_t row, unsigned frame, float begin, float end, float top);

        /// One sample per series, a fraction of its top.
        void pushSamples(std::span<const float> fractions);

        /// Samples pushed so far, wrapping.
        std::uint32_t samples() const { return mSamples; }

    private:
        std::span<std::uint32_t> mWords;
        std::uint32_t mSamples = 0;
    };

    /// Frame spans a renderer measures outside osg::Stats.
    enum class StatsSeries : std::uint8_t
    {
        Cull,
        Draw,
        Gpu,
    };

    /// The main thread's single grid for F3 and F4.
    class StatsOverlay
    {
    public:
        /// Lays out on change, fills values; true while shown.
        bool update(const Profiler& profiler, const StatsHandler& resources, osgViewer::Viewer& viewer, int width,
            int height, osg::Timer_t now);

        /// Level two and up show the frame's spans.
        bool wantsSpans() const { return mLevel >= 2; }

        /// Level three and up show the GPU scene's counts.
        bool wantsCounts() const { return mLevel >= 3; }

        /// The detail levels read its newest row.
        void setBlackBox(const Diagnostics::BlackBox* box) { mBlackBox = box; }

        StatsRings& rings() { return mRings; }

        /// The newest frame the timeline shows.
        unsigned timelineFrame() const { return mFrame > sTimelineLag ? mFrame - sTimelineLag : 0; }

        /// @param begin Seconds since the viewer started.
        void addSpan(StatsSeries series, unsigned frame, double begin, double end);

        const StatsGrid& grid() const { return mGrid; }

        const StatsAtlas& atlas() const { return mAtlas; }

        /// Counts every bake.
        std::uint64_t atlasVersion() const { return mAtlasVersion; }

        /// Profiler, then resources.
        const std::array<StatsProjection, 2>& projections() const { return mProjections; }

    private:
        enum class SlotKind : std::uint8_t
        {
            FrameRate,
            TimeLine,
            CameraScene,
            ViewScene,
            Resource,
            Count,
        };

        struct Slot
        {
            std::size_t mRow = 0;
            std::size_t mColumn = 0;
            SlotKind mKind = SlotKind::FrameRate;
            std::size_t mIndex = 0;
        };

        struct Span
        {
            unsigned mFrame = 0;
            double mBegin = 0;
            double mEnd = 0;
            /// Not yet in the rings.
            bool mPending = false;
        };

        /// Where a graph series reads its value.
        struct GraphSeries
        {
            /// The window column, or the span series.
            std::size_t mSource = 0;
            bool mSpan = false;
            float mMax = 0;
        };

        static constexpr std::size_t sSpanHistory = 32;
        static constexpr std::size_t sSeries = 3;
        /// osg::Stats keeps the last 25 frames.
        static constexpr std::size_t sWindow = 25;
        /// Late GPU spans land before their frame shows.
        static constexpr unsigned sTimelineLag = 8;

        void layOutProfiler(const Profiler& profiler, osgViewer::Viewer& viewer);

        void takeLines(const Profiler& profiler);

        float timelineRight() const;

        /// Millisecond ticks and frame markers, base to top.
        void addTimeline(float base, float top);

        /// Needs the lines and scopes read first.
        void layOutDetail();

        /// Reads names, labels and tracks of unread scopes.
        void readScopes();

        /// Window statistics of every scope that ran.
        void measureScopes();

        /// One column's own times, from tracked spans.
        void subtractNested(std::size_t column);

        /// The black box row and the drained spans.
        void takeScopes(std::size_t column);

        void layOutResources(const StatsHandler& resources);

        void fill(osgViewer::Viewer& viewer, osg::Timer_t now);

        void sample(osgViewer::Viewer& viewer);

        std::optional<double> reference(osg::Stats& stats, unsigned frame);

        /// The mean span over the stats window, in seconds.
        bool averageSpan(StatsSeries series, unsigned latest, double& value, bool inverse = false) const;

        StatsGrid mGrid;
        StatsAtlas mAtlas;
        std::uint64_t mAtlasVersion = 0;
        std::array<StatsProjection, 2> mProjections{};
        std::vector<StatsLine> mLines;
        std::vector<Slot> mSlots;
        std::span<const std::string> mNames;
        std::array<std::array<Span, sSpanHistory>, sSeries> mSpans{};
        StatsRings mRings;
        std::vector<GraphSeries> mGraph;
        std::vector<float> mFractions;
        struct Reference
        {
            unsigned mFrame = 0;
            double mTime = 0;
            bool mKnown = false;
        };

        ProfilerLayout mLayout;
        /// Reference times by frame, for late spans.
        std::array<Reference, StatsRings::sFrames> mReferences{};
        /// Seconds taken per window column, frame rate first.
        std::array<std::array<double, sWindow>, StatsRings::sSeries> mTaken{};
        /// One past the frame, zero when empty.
        std::array<unsigned, sWindow> mTakenFrames{};
        const Diagnostics::BlackBox* mBlackBox = nullptr;

        /// What the detail level keeps per scope slot.
        struct ScopeSlot
        {
            std::string mName;
            std::string mLabel;
            StatsTrack mTrack = StatsTrack::None;
            bool mWait = false;
            /// The classic totals the header shows.
            bool mHidden = false;
            /// On a track; leaves below 40% of frames.
            bool mTracked = false;
        };

        std::vector<ScopeSlot> mScopeSlots;
        /// Microseconds, one row of all slots per window column.
        std::vector<float> mScopeTimes;
        std::vector<float> mScopeBegins;
        std::vector<float> mScopeEnds;
        /// Time less nested scopes, laid out as the times.
        std::vector<float> mScopeOwn;
        /// Tracked slots, in the last measured frame's order.
        std::vector<std::size_t> mNestOrder;
        /// Nested time per slot, one column at a time.
        std::vector<float> mNested;
        /// Each slot's last cost and when, for the events line.
        std::vector<float> mLastCost;
        std::vector<osg::Timer_t> mLastTick;
        /// The scope slot of each classic line.
        std::vector<std::size_t> mLineSlots;
        std::vector<FrameScope> mFrameScopes;
        osg::Timer_t mNow = 0;
        osg::Timer_t mFrameShown = 0;
        std::size_t mRegistered = 0;
        /// Attribute names, kept to avoid a string per read.
        std::array<std::string, 7> mCountNames;
        int mDetail = 0;
        unsigned mFrame = 0;
        std::size_t mFirstCamera = 0;
        osg::Timer_t mFast = 0;
        osg::Timer_t mCamera = 0;
        osg::Timer_t mView = 0;
        int mLevel = 0;
        std::size_t mPage = 0;
        int mWidth = 0;
        int mHeight = 0;
        bool mStale = true;
    };
}

#endif
