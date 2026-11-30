#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_FRAMEDUMP_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_FRAMEDUMP_H

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace MWRender::Clockwork
{
    struct FrameDumpRequest
    {
        std::filesystem::path mDirectory;
        /// The rate the clip plays at.
        double mRate = 60;
        /// Zero dumps until the leg ends.
        double mSeconds = 0;
        /// Zero writes PNG, else JPEG quality.
        int mQuality = 0;
        bool mWatermark = true;
        /// Reads the frame after the GUI draws.
        bool mGui = false;
    };

    /// Samples presented frames against the clock.
    class DumpClock
    {
    public:
        explicit DumpClock(double rate);

        /// True when this frame is due.
        bool due(double stamp);

        unsigned taken() const { return mTaken; }

    private:
        double mStep = 0;
        double mNext = 0;
        unsigned mTaken = 0;
    };

    /// Writes presented frames as numbered images.
    class FrameDump
    {
    public:
        explicit FrameDump(const FrameDumpRequest& request);

        ~FrameDump();

        FrameDump(const FrameDump&) = delete;

        FrameDump& operator=(const FrameDump&) = delete;

        /// The record thread offers every frame.
        void offer(
            const void* bytes, std::uint32_t width, std::uint32_t height, bool swap, unsigned frame, double stamp);

        /// True once the dump takes no more.
        bool closed() const { return mClosed.load(std::memory_order_relaxed); }

        const std::filesystem::path& directory() const { return mRequest.mDirectory; }

        bool withGui() const { return mRequest.mGui; }

        unsigned taken() const;

        /// Frames the writers could not take.
        unsigned skipped() const;

    private:
        struct Job
        {
            std::vector<std::byte> mBytes;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            unsigned mFrame = 0;
            unsigned mIndex = 0;
            double mElapsed = 0;
            bool mSwap = false;
        };

        void run();

        void write(Job& job);

        void writeManifest();

        const FrameDumpRequest mRequest;
        const std::string mExtension;
        std::array<std::string, 3> mLines;
        DumpClock mClock;
        double mFirst = 0;
        bool mStarted = false;

        mutable std::mutex mMutex;
        std::condition_variable mQueued;
        std::deque<Job> mQueue;
        std::vector<std::vector<std::byte>> mFree;
        std::vector<unsigned> mEngineFrames;
        std::vector<std::thread> mWriters;
        std::size_t mLimit = 0;
        std::size_t mActive = 0;
        unsigned mIndex = 0;
        unsigned mSkipped = 0;
        unsigned mWritten = 0;
        double mFirstStamp = 0;
        double mLastStamp = 0;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        int mMarkX = 0;
        int mMarkY = 0;
        int mMarkWidth = 0;
        int mMarkHeight = 0;
        bool mManifest = false;
        bool mStop = false;
        std::atomic<bool> mClosed{ false };
    };
}

#endif
