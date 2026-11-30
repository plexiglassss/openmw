#include "blackbox.hpp"

#include "crasharena.hpp"
#include "json.hpp"

#include <algorithm>
#include <cmath>

namespace Diagnostics
{
    namespace
    {
        constexpr std::string_view sWaitScopes[] = { "clockwork.latency", "clockwork.gpu_begin", "clockwork.acquire",
            "clockwork.present", "device/frame/begin", "device/frame/poll", "clockwork.wait", "clockwork.gate",
            "clockwork.display", "clockwork.interval", "clockwork.interval.display" };

        std::string_view threadName(ScopeThread thread)
        {
            switch (thread)
            {
                case ScopeThread::Main:
                    return "main";
                case ScopeThread::Update:
                    return "update";
                case ScopeThread::Record:
                    return "record";
                case ScopeThread::Gpu:
                    return "gpu";
            }
            return "main";
        }

        // Cuts a source path to its root.
        std::string shortSourcePath(std::string_view file)
        {
            for (const std::string_view root : { "apps/", "components/", "files/" })
            {
                const std::size_t at = file.rfind(root);
                if (at != std::string_view::npos)
                    return std::string(file.substr(at));
            }
            const std::size_t slash = file.find_last_of("/\\");
            return std::string(slash == std::string_view::npos ? file : file.substr(slash + 1));
        }
    }

    std::size_t ScopeRegistry::add(
        std::string_view name, std::string_view file, int line, ScopeThread thread, ScopeKind kind)
    {
        const std::lock_guard lock(mMutex);
        for (std::size_t i = 0; i < mScopes.size(); ++i)
            if (mScopes[i].mName == name)
                return i;
        if (mScopes.size() >= sMaxScopes)
            return sMaxScopes;
        mScopes.push_back(ScopeRecord{ std::string(name), shortSourcePath(file), line, thread, kind });
        return mScopes.size() - 1;
    }

    std::vector<ScopeRecord> ScopeRegistry::scopes() const
    {
        const std::lock_guard lock(mMutex);
        return mScopes;
    }

    std::size_t ScopeRegistry::count() const
    {
        const std::lock_guard lock(mMutex);
        return mScopes.size();
    }

    std::string ScopeRegistry::toJson() const
    {
        const std::vector<ScopeRecord> scopes = this->scopes();
        Json json;
        json.beginObject().key("scopes").beginArray();
        for (const ScopeRecord& scope : scopes)
        {
            json.beginObject();
            json.pair("name", scope.mName);
            json.pair("file", scope.mFile);
            json.key("line").value(static_cast<double>(scope.mLine));
            json.pair("thread", threadName(scope.mThread));
            json.pair("kind", scope.mKind == ScopeKind::Gpu ? "gpu" : "cpu");
            json.endObject();
        }
        json.endArray().endObject();
        return json.text();
    }

    std::string timingsToJsonl(const std::vector<TimingRow>& rows, const std::vector<ScopeRecord>& scopes,
        const std::vector<std::string>& counters, std::size_t preRoll)
    {
        std::string out;
        for (std::size_t index = 0; index < rows.size(); ++index)
        {
            const TimingRow& row = rows[index];
            Json json;
            json.beginObject();
            json.key("frame").value(static_cast<double>(row.mFrame));
            json.key("frame_us").value(row.mFrameUs);
            if (index < preRoll)
                json.key("pre_roll").value(true);
            json.key("scopes").beginObject();
            for (std::size_t i = 0; i < scopes.size() && i < sMaxScopes; ++i)
                json.key(scopes[i].mName).value(row.mScopes[i]);
            json.endObject();
            for (std::size_t i = 0; i < counters.size() && i < sMaxCounters; ++i)
                json.key(counters[i]).value(row.mCounters[i]);
            json.endObject();
            out += json.text();
            out.push_back('\n');
        }
        return out;
    }

    std::size_t CounterRegistry::add(std::string_view name)
    {
        const std::lock_guard lock(mMutex);
        for (std::size_t i = 0; i < mNames.size(); ++i)
            if (mNames[i] == name)
                return i;
        if (mNames.size() >= sMaxCounters)
            return sMaxCounters;
        mNames.emplace_back(name);
        return mNames.size() - 1;
    }

    std::vector<std::string> CounterRegistry::names() const
    {
        const std::lock_guard lock(mMutex);
        return mNames;
    }

    std::size_t CounterRegistry::count() const
    {
        const std::lock_guard lock(mMutex);
        return mNames.size();
    }

    BlackBox::BlackBox()
    {
        mRows.reserve(sRowCapacity);
    }

    void BlackBox::push(const TimingRow& row)
    {
        const std::lock_guard lock(mMutex);
        if (mRows.size() < sRowCapacity)
        {
            mRows.push_back(row);
            return;
        }
        mRows[mOldest] = row;
        mOldest = (mOldest + 1) % sRowCapacity;
    }

    void BlackBox::event(std::uint32_t frame, double wallTime, std::string_view kind, std::string_view text)
    {
        const std::lock_guard lock(mMutex);
        if (mEvents.size() == sEventCapacity)
            mEvents.pop_front();
        mEvents.push_back(Event{
            frame, wallTime, std::string(kind), std::string(text.substr(0, std::min(text.size(), sEventTextLimit))) });
    }

    BlackBoxContents BlackBox::snapshot() const
    {
        const std::lock_guard lock(mMutex);
        BlackBoxContents contents;
        contents.mRows.reserve(mRows.size());
        const auto split = mRows.begin() + static_cast<std::ptrdiff_t>(mOldest);
        contents.mRows.insert(contents.mRows.end(), split, mRows.end());
        contents.mRows.insert(contents.mRows.end(), mRows.begin(), split);
        contents.mEvents.assign(mEvents.begin(), mEvents.end());
        return contents;
    }

    bool BlackBox::latest(TimingRow& row) const
    {
        const std::lock_guard lock(mMutex);
        if (mRows.empty())
            return false;
        row = mRows[(mOldest + mRows.size() - 1) % mRows.size()];
        return true;
    }

    std::optional<float> BlackBox::scopeMedian(std::size_t slot, std::size_t rows) const
    {
        if (slot >= sMaxScopes)
            return std::nullopt;
        std::vector<float> times;
        {
            const std::lock_guard lock(mMutex);
            const std::size_t count = std::min(rows, mRows.size());
            times.reserve(count);
            for (std::size_t newest = 0; newest < count; ++newest)
            {
                const float time = mRows[(mOldest + mRows.size() - 1 - newest) % mRows.size()].mScopes[slot];
                if (time != 0)
                    times.push_back(time);
            }
        }
        if (times.empty())
            return std::nullopt;
        const auto middle = times.begin() + static_cast<std::ptrdiff_t>(times.size() / 2);
        std::nth_element(times.begin(), middle, times.end());
        return *middle;
    }

    bool isWaitScope(std::string_view name)
    {
        return std::find(std::begin(sWaitScopes), std::end(sWaitScopes), name) != std::end(sWaitScopes);
    }

    std::optional<std::pair<std::size_t, float>> BlackBox::largestExcess(
        const TimingRow& row, std::size_t scopes, const ScopeMask& skip) const
    {
        std::optional<std::pair<std::size_t, float>> largest;
        std::array<float, sRowCapacity> times;
        const std::lock_guard lock(mMutex);
        for (std::size_t slot = 0; slot < std::min(scopes, sMaxScopes); ++slot)
        {
            if (row.mScopes[slot] <= 0 || skip[slot])
                continue;
            std::size_t count = 0;
            for (const TimingRow& old : mRows)
                if (old.mScopes[slot] != 0)
                    times[count++] = old.mScopes[slot];
            float median = 0;
            if (count > 0)
            {
                const auto middle = times.begin() + static_cast<std::ptrdiff_t>(count / 2);
                std::nth_element(times.begin(), middle, times.begin() + static_cast<std::ptrdiff_t>(count));
                median = *middle;
            }
            const float excess = row.mScopes[slot] - median;
            if (excess > 0 && (!largest || excess > largest->second))
                largest = std::make_pair(slot, excess);
        }
        return largest;
    }

    std::vector<Event> BlackBox::lastEvents(std::size_t count) const
    {
        const std::lock_guard lock(mMutex);
        const std::size_t first = mEvents.size() > count ? mEvents.size() - count : 0;
        return { mEvents.begin() + static_cast<std::ptrdiff_t>(first), mEvents.end() };
    }

    std::size_t BlackBox::copyRows(std::span<char> room) const
    {
        const std::lock_guard lock(mMutex);
        const std::size_t size = mRows.size();
        return writeRaw<TimingRow>(room, size, static_cast<std::uint32_t>(size),
            [&](std::size_t index, TimingRow& record) { record = mRows[(mOldest + index) % size]; });
    }

    std::size_t BlackBox::copyEvents(std::span<char> room) const
    {
        const std::lock_guard lock(mMutex);
        return writeRaw<RawEvent>(
            room, mEvents.size(), static_cast<std::uint32_t>(mEvents.size()), [&](std::size_t index, RawEvent& record) {
                const Event& event = mEvents[index];
                record.mFrame = event.mFrame;
                record.mWallTime = event.mWallTime;
                copyText(record.mKind, event.mKind);
                copyText(record.mText, event.mText);
            });
    }

    namespace
    {
        constexpr float sBucketsPerOctave = 16;
        // Bucket zero starts at 32 us, 2 to the fifth.
        constexpr float sFirstBucket = 5 * sBucketsPerOctave;
        // The ratio rule waits for a settled median.
        constexpr std::size_t sHitchMinFrames = 30;

        std::size_t frameBucket(float frameUs)
        {
            const float bucket = std::log2(std::max(frameUs, 1.f)) * sBucketsPerOctave - sFirstBucket;
            return static_cast<std::size_t>(std::clamp(bucket, 0.f, 255.f));
        }
    }

    void FrameMedian::add(float frameUs)
    {
        if (mSize == sRowCapacity)
        {
            const std::size_t old = mRing[mNext];
            --mCounts[old];
            if (old < mMedian)
                --mBelow;
        }
        else
            ++mSize;
        const std::size_t bucket = frameBucket(frameUs);
        mRing[mNext] = static_cast<std::uint8_t>(bucket);
        mNext = (mNext + 1) % sRowCapacity;
        ++mCounts[bucket];
        if (bucket < mMedian)
            ++mBelow;
        // Walk the median bucket to the middle rank.
        const std::size_t rank = (mSize - 1) / 2;
        while (rank < mBelow)
        {
            --mMedian;
            mBelow -= mCounts[mMedian];
        }
        while (rank >= mBelow + mCounts[mMedian])
        {
            mBelow += mCounts[mMedian];
            ++mMedian;
        }
    }

    float FrameMedian::median() const
    {
        if (mSize == 0)
            return 0;
        return std::exp2((static_cast<float>(mMedian) + 0.5f + sFirstBucket) / sBucketsPerOctave);
    }

    bool FrameMedian::isHitch(float frameUs) const
    {
        return frameUs > sHitchUs || (mSize >= sHitchMinFrames && frameUs > sHitchRatio * median());
    }

    bool HitchWatch::add(float frameUs)
    {
        const bool hitch = mMedian.isHitch(frameUs);
        mMedian.add(frameUs);
        if (!hitch)
        {
            mRunWorst = 0;
            return false;
        }
        if (frameUs <= mRunWorst)
            return false;
        mRunWorst = frameUs;
        return true;
    }

    TraceVerdict traceVerdict(const std::vector<TimingRow>& rows, std::size_t scopes, const ScopeMask& skip)
    {
        TraceVerdict verdict;
        FrameMedian median;
        std::size_t worst = rows.size();
        for (std::size_t index = 0; index < rows.size(); ++index)
        {
            const float frameUs = rows[index].mFrameUs;
            if (median.isHitch(frameUs))
                ++verdict.mHitches;
            median.add(frameUs);
            if (frameUs > verdict.mWorstUs)
            {
                verdict.mWorstUs = frameUs;
                worst = index;
            }
        }
        if (worst == rows.size())
            return verdict;
        // Medians over a ring's length around the worst frame.
        const std::size_t first = worst > sRowCapacity / 2 ? worst - sRowCapacity / 2 : 0;
        const std::size_t last = std::min(rows.size(), first + sRowCapacity);
        std::vector<float> times;
        times.reserve(last - first);
        float largest = 0;
        for (std::size_t slot = 0; slot < std::min(scopes, sMaxScopes); ++slot)
        {
            const float time = rows[worst].mScopes[slot];
            if (time <= 0 || skip[slot])
                continue;
            times.clear();
            for (std::size_t index = first; index < last; ++index)
                if (rows[index].mScopes[slot] != 0)
                    times.push_back(rows[index].mScopes[slot]);
            const auto middle = times.begin() + static_cast<std::ptrdiff_t>(times.size() / 2);
            std::nth_element(times.begin(), middle, times.end());
            const float excess = time - *middle;
            if (excess > largest)
            {
                verdict.mWorstScope = slot;
                largest = excess;
            }
        }
        return verdict;
    }

    std::string verdictLine(const TraceVerdict& verdict, const std::vector<ScopeRecord>& scopes)
    {
        std::string line;
        if (verdict.mHitches == 0)
            line = "no hitches";
        else
            line = std::to_string(verdict.mHitches) + (verdict.mHitches == 1 ? " hitch" : " hitches");
        line += ", worst " + std::to_string(static_cast<int>(std::lround(verdict.mWorstUs / 1000))) + " ms";
        if (verdict.mWorstScope < scopes.size())
            line += ", " + scopes[verdict.mWorstScope].mName;
        return line;
    }

    void TraceRows::start(std::vector<TimingRow> preRoll)
    {
        mPreRoll = preRoll.size();
        mRows = std::move(preRoll);
    }
}
