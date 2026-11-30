#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_BLACKBOX_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_BLACKBOX_H

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Diagnostics
{
    enum class ScopeThread
    {
        Main,
        Update,
        Record,
        Gpu,
    };

    enum class ScopeKind
    {
        Cpu,
        Gpu,
    };

    struct ScopeRecord
    {
        std::string mName;
        std::string mFile;
        int mLine = 0;
        ScopeThread mThread = ScopeThread::Main;
        ScopeKind mKind = ScopeKind::Cpu;
    };

    inline constexpr std::size_t sMaxScopes = 128;
    inline constexpr std::size_t sMaxCounters = 40;
    inline constexpr std::size_t sRowCapacity = 600;
    inline constexpr std::size_t sEventCapacity = 256;
    inline constexpr std::size_t sEventTextLimit = 120;

    /// One bit per scope slot.
    using ScopeMask = std::bitset<sMaxScopes>;

    /// True for a scope that times a wait, not work.
    bool isWaitScope(std::string_view name);

    // Gives every scope a stable row slot.
    class ScopeRegistry
    {
    public:
        std::size_t add(std::string_view name, std::string_view file, int line, ScopeThread thread, ScopeKind kind);

        std::vector<ScopeRecord> scopes() const;

        std::size_t count() const;

        std::string toJson() const;

    private:
        mutable std::mutex mMutex;
        std::vector<ScopeRecord> mScopes;
    };

    // Gives every counter a stable row slot.
    class CounterRegistry
    {
    public:
        std::size_t add(std::string_view name);

        std::vector<std::string> names() const;

        std::size_t count() const;

    private:
        mutable std::mutex mMutex;
        std::vector<std::string> mNames;
    };

    struct TimingRow
    {
        std::uint32_t mFrame = 0;
        float mFrameUs = 0;
        std::array<float, sMaxScopes> mScopes{};
        std::array<float, sMaxCounters> mCounters{};
    };

    /// One JSON object per row; marks the leading pre-roll rows.
    std::string timingsToJsonl(const std::vector<TimingRow>& rows, const std::vector<ScopeRecord>& scopes,
        const std::vector<std::string>& counters, std::size_t preRoll = 0);

    struct Event
    {
        std::uint32_t mFrame = 0;
        double mWallTime = 0;
        std::string mKind;
        std::string mText;
    };

    /// One event as a crash capture stores it.
    struct RawEvent
    {
        std::uint32_t mFrame = 0;
        std::uint32_t mPadding = 0;
        double mWallTime = 0;
        std::array<char, 32> mKind{};
        std::array<char, 128> mText{};
    };

    struct BlackBoxContents
    {
        std::vector<TimingRow> mRows;
        std::vector<Event> mEvents;
    };

    // Holds the last frames and events.
    class BlackBox
    {
    public:
        BlackBox();

        void push(const TimingRow& row);

        void event(std::uint32_t frame, double wallTime, std::string_view kind, std::string_view text);

        BlackBoxContents snapshot() const;

        /// @return False before the first row.
        bool latest(TimingRow& row) const;

        /// One scope's median over the newest rows that timed it.
        std::optional<float> scopeMedian(std::size_t slot, std::size_t rows) const;

        /// The row's scope furthest over its ring median.
        std::optional<std::pair<std::size_t, float>> largestExcess(
            const TimingRow& row, std::size_t scopes, const ScopeMask& skip = {}) const;

        std::vector<Event> lastEvents(std::size_t count) const;

        /// Raw rows, oldest first; allocates nothing.
        std::size_t copyRows(std::span<char> room) const;

        /// Raw events, oldest first; allocates nothing.
        std::size_t copyEvents(std::span<char> room) const;

    private:
        mutable std::mutex mMutex;
        std::vector<TimingRow> mRows;
        std::size_t mOldest = 0;
        std::deque<Event> mEvents;
    };

    inline constexpr float sHitchUs = 33000;
    inline constexpr float sHitchRatio = 2;

    // Rolling median of recent frame times; allocates nothing.
    class FrameMedian
    {
    public:
        void add(float frameUs);

        /// Zero before the first frame.
        float median() const;

        /// Over twice the median, or over 33 ms.
        bool isHitch(float frameUs) const;

    private:
        static constexpr std::size_t sBuckets = 256;

        std::array<std::uint16_t, sBuckets> mCounts{};
        std::array<std::uint8_t, sRowCapacity> mRing{};
        std::size_t mSize = 0;
        std::size_t mNext = 0;
        std::size_t mMedian = 0;
        /// Frames in the buckets below the median bucket.
        std::size_t mBelow = 0;
    };

    // Picks the hitch frames worth an event.
    class HitchWatch
    {
    public:
        /// True for a hitch worse than the run before it.
        bool add(float frameUs);

        float median() const { return mMedian.median(); }

    private:
        FrameMedian mMedian;
        float mRunWorst = 0;
    };

    struct TraceVerdict
    {
        std::size_t mHitches = 0;
        float mWorstUs = 0;
        /// sMaxScopes when no scope timed the worst frame.
        std::size_t mWorstScope = sMaxScopes;
    };

    /// Replays the hitch rule; names the worst frame's slowest scope.
    TraceVerdict traceVerdict(const std::vector<TimingRow>& rows, std::size_t scopes, const ScopeMask& skip = {});

    /// For example "12 hitches, worst 41 ms, gpu.shadow".
    std::string verdictLine(const TraceVerdict& verdict, const std::vector<ScopeRecord>& scopes);

    // A trace's rows, starting with the black box rows.
    class TraceRows
    {
    public:
        /// The rows recorded before the trace started.
        void start(std::vector<TimingRow> preRoll);

        void push(const TimingRow& row) { mRows.push_back(row); }

        /// The pre-roll count stays until the next start.
        std::vector<TimingRow> take() { return std::exchange(mRows, {}); }

        std::size_t preRoll() const { return mPreRoll; }

    private:
        std::vector<TimingRow> mRows;
        std::size_t mPreRoll = 0;
    };
}

#endif
