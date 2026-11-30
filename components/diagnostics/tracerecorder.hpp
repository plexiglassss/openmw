#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_TRACERECORDER_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_TRACERECORDER_H

#include "capturewriter.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Diagnostics
{
    /// A trace's files by path; the worker appends.
    using TraceFiles = std::map<std::string, std::string>;

    /// The main view of one frame.
    struct TraceFrame
    {
        std::uint32_t mFrame = 0;
        double mWallTime = 0;
        /// OpenGL element order: translation at 12 to 14.
        std::array<double, 16> mView{};
        std::array<double, 16> mProjection{};
    };

    struct TraceResult
    {
        TraceFiles mFiles;
        std::size_t mItems = 0;
        std::size_t mDroppedP1 = 0;
        std::size_t mDroppedP2 = 0;
        /// Ids with a visibility change, ascending.
        std::vector<std::uint32_t> mTouched;
    };

    // Owns a trace on its own thread.
    class TraceRecorder
    {
    public:
        /// @param queueLimit Items waiting before drops start.
        explicit TraceRecorder(std::size_t queueLimit = 128);
        ~TraceRecorder();

        void start();

        bool recording() const { return mRecording.load(std::memory_order_relaxed); }

        /// Never waits; a full queue drops P2 first.
        void post(Priority priority, std::function<void(TraceFiles&)> work);

        void frame(const TraceFrame& frame);

        void event(std::uint32_t frame, double wallTime, std::string_view kind, std::string_view text);

        /// A recycled buffer for visibility.
        std::vector<std::uint32_t> reasonBuffer();

        /// The main view's reason code per instance.
        void visibility(std::uint32_t frame, std::vector<std::uint32_t> reasons);

        /// Drains and joins the worker.
        TraceResult stop();

    private:
        struct Item
        {
            Priority mPriority = Priority::P1;
            std::function<void(TraceFiles&)> mWork;
        };

        void run();

        const std::size_t mQueueLimit;
        std::mutex mMutex;
        std::condition_variable mWake;
        std::deque<Item> mQueue;
        /// Written under the mutex; read without it.
        std::atomic<bool> mRecording{ false };
        TraceResult mResult;
        std::vector<std::vector<std::uint32_t>> mPool;
        /// Worker state: the last frame's codes.
        std::vector<std::uint32_t> mPrevious;
        bool mBaseline = false;
        std::vector<bool> mTouched;
        std::thread mThread;
    };
}

#endif
