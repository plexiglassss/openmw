#include "tracerecorder.hpp"

#include "json.hpp"

#include <algorithm>
#include <span>
#include <utility>

namespace Diagnostics
{
    namespace
    {
        /// An id past a frame's instance extent.
        constexpr std::uint32_t sAbsentReason = 255;

        struct ReasonChange
        {
            std::uint32_t mId = 0;
            std::uint32_t mFrom = 0;
            std::uint32_t mTo = 0;
        };

        /// Appends each id whose code changed.
        void diffReasons(std::span<const std::uint32_t> previous, std::span<const std::uint32_t> current,
            std::vector<ReasonChange>& changes)
        {
            const std::size_t extent = std::max(previous.size(), current.size());
            for (std::size_t id = 0; id < extent; ++id)
            {
                const std::uint32_t from = id < previous.size() ? previous[id] : sAbsentReason;
                const std::uint32_t to = id < current.size() ? current[id] : sAbsentReason;
                if (from != to)
                    changes.push_back(ReasonChange{ static_cast<std::uint32_t>(id), from, to });
            }
        }

        void writeMatrix(Json& json, std::string_view name, const std::array<double, 16>& matrix)
        {
            json.key(name).beginArray();
            for (const double term : matrix)
                json.value(term);
            json.endArray();
        }
    }

    TraceRecorder::TraceRecorder(std::size_t queueLimit)
        : mQueueLimit(queueLimit)
    {
    }

    TraceRecorder::~TraceRecorder()
    {
        stop();
    }

    void TraceRecorder::start()
    {
        const std::lock_guard lock(mMutex);
        if (recording())
            return;
        mRecording = true;
        mThread = std::thread([this] { run(); });
    }

    void TraceRecorder::post(Priority priority, std::function<void(TraceFiles&)> work)
    {
        {
            const std::lock_guard lock(mMutex);
            if (!recording())
                return;
            if (mQueue.size() >= mQueueLimit)
            {
                const auto queued = std::find_if(
                    mQueue.begin(), mQueue.end(), [](const Item& item) { return item.mPriority == Priority::P2; });
                if (priority == Priority::P2 || queued == mQueue.end())
                {
                    ++(priority == Priority::P2 ? mResult.mDroppedP2 : mResult.mDroppedP1);
                    return;
                }
                mQueue.erase(queued);
                ++mResult.mDroppedP2;
            }
            mQueue.push_back(Item{ priority, std::move(work) });
        }
        mWake.notify_one();
    }

    void TraceRecorder::frame(const TraceFrame& frame)
    {
        if (!recording())
            return;
        post(Priority::P1, [frame](TraceFiles& files) {
            Json json;
            json.beginObject();
            json.key("frame").value(static_cast<double>(frame.mFrame));
            json.key("wall_time").value(frame.mWallTime);
            writeMatrix(json, "view", frame.mView);
            writeMatrix(json, "projection", frame.mProjection);
            json.endObject();
            std::string& lines = files["trace/frames.jsonl"];
            lines += json.text();
            lines += '\n';
        });
    }

    void TraceRecorder::event(std::uint32_t frame, double wallTime, std::string_view kind, std::string_view text)
    {
        if (!recording())
            return;
        post(Priority::P1, [frame, wallTime, kind = std::string(kind), text = std::string(text)](TraceFiles& files) {
            Json json;
            json.beginObject();
            json.key("frame").value(static_cast<double>(frame));
            json.key("wall_time").value(wallTime);
            json.pair("kind", kind);
            json.pair("text", text);
            json.endObject();
            std::string& lines = files["trace/events.jsonl"];
            lines += json.text();
            lines += '\n';
        });
    }

    std::vector<std::uint32_t> TraceRecorder::reasonBuffer()
    {
        const std::lock_guard lock(mMutex);
        if (mPool.empty())
            return {};
        std::vector<std::uint32_t> buffer = std::move(mPool.back());
        mPool.pop_back();
        return buffer;
    }

    void TraceRecorder::visibility(std::uint32_t frame, std::vector<std::uint32_t> reasons)
    {
        if (!recording())
            return;
        post(Priority::P1, [this, frame, reasons = std::move(reasons)](TraceFiles& files) mutable {
            const bool baseline = !std::exchange(mBaseline, true);
            std::vector<ReasonChange> changes;
            if (!baseline)
                diffReasons(mPrevious, reasons, changes);
            for (const ReasonChange& change : changes)
            {
                if (mTouched.size() <= change.mId)
                    mTouched.resize(change.mId + 1);
                mTouched[change.mId] = true;
            }
            if (baseline || !changes.empty())
            {
                Json json;
                json.beginObject();
                json.key("frame").value(static_cast<double>(frame));
                json.key("extent").value(static_cast<double>(reasons.size()));
                // The first frame lists every id in runs.
                json.key(baseline ? "runs" : "changes").beginArray();
                for (std::size_t first = 0; baseline && first < reasons.size();)
                {
                    std::size_t last = first + 1;
                    while (last < reasons.size() && reasons[last] == reasons[first])
                        ++last;
                    json.beginArray();
                    json.value(static_cast<double>(first));
                    json.value(static_cast<double>(last - first));
                    json.value(static_cast<double>(reasons[first]));
                    json.endArray();
                    first = last;
                }
                for (const ReasonChange& change : changes)
                {
                    json.beginArray();
                    json.value(static_cast<double>(change.mId));
                    json.value(static_cast<double>(change.mFrom));
                    json.value(static_cast<double>(change.mTo));
                    json.endArray();
                }
                json.endArray();
                json.endObject();
                std::string& lines = files["trace/visibility.jsonl"];
                lines += json.text();
                lines += '\n';
            }
            std::swap(mPrevious, reasons);
            const std::lock_guard lock(mMutex);
            mPool.push_back(std::move(reasons));
        });
    }

    TraceResult TraceRecorder::stop()
    {
        {
            const std::lock_guard lock(mMutex);
            if (!recording())
                return {};
            mRecording = false;
        }
        mWake.notify_one();
        mThread.join();

        TraceResult result = std::exchange(mResult, TraceResult{});
        for (std::size_t id = 0; id < mTouched.size(); ++id)
            if (mTouched[id])
                result.mTouched.push_back(static_cast<std::uint32_t>(id));
        mTouched.clear();
        mPrevious.clear();
        mBaseline = false;
        {
            const std::lock_guard lock(mMutex);
            mPool.clear();
        }
        Json json;
        json.beginObject();
        json.key("items").value(static_cast<double>(result.mItems));
        json.key("queue_limit").value(static_cast<double>(mQueueLimit));
        json.key("dropped").beginObject();
        json.key("P1").value(static_cast<double>(result.mDroppedP1));
        json.key("P2").value(static_cast<double>(result.mDroppedP2));
        json.endObject();
        json.pair("frames", "frame, wall_time, view and projection in OpenGL element order");
        json.pair("events", "frame, wall_time, kind, text");
        json.pair(
            "visibility", "frame, extent, runs [first, count, code] on the first frame, then changes [id, from, to]");
        json.key("absent_code").value(static_cast<double>(sAbsentReason));
        json.endObject();
        result.mFiles["trace/recorder.json"] = json.text();
        return result;
    }

    void TraceRecorder::run()
    {
        std::unique_lock lock(mMutex);
        while (true)
        {
            mWake.wait(lock, [this] { return !recording() || !mQueue.empty(); });
            if (mQueue.empty())
                return;
            std::deque<Item> items;
            items.swap(mQueue);
            lock.unlock();
            for (Item& item : items)
                item.mWork(mResult.mFiles);
            lock.lock();
            mResult.mItems += items.size();
        }
    }
}
