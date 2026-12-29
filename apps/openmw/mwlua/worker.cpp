#include <components/diagnostics/postload.hpp>
#include <components/diagnostics/streaming.hpp>
#include <components/diagnostics/timing.hpp>
#include "worker.hpp"

#include "luamanagerimp.hpp"

#include "apps/openmw/profile.hpp"

#include <components/debug/debuglog.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/settings/values.hpp>

namespace MWLua
{
    namespace
    {
        // Step size (roughly KBytes of GC work) per background-loop lua_gc call.
        // Small enough that finishGc() never waits long for the step in flight.
        constexpr int sGcStepSize = 10;
    }

    Worker::Worker(LuaManager& manager)
        : mManager(manager)
        , mFrameLua(Misc::useFrameLua())
    {
        if (Settings::lua().mLuaNumThreads > 0)
            mThread = std::thread([this] { run(); });
    }

    Worker::~Worker()
    {
        if (mThread && mThread->joinable())
        {
            Log(Debug::Error)
                << "Unexpected destruction of LuaWorker; likely there is an unhandled exception in the main thread.";
            join();
        }
    }

    void Worker::allowUpdate(Misc::FrameClock::time_point statsEpoch, unsigned frameNumber, Misc::FrameStats& stats)
    {
        if (!mThread)
            return;
        {
            std::lock_guard<std::mutex> lk(mMutex);
            mUpdateRequest = UpdateRequest{ .mStatsEpoch = statsEpoch, .mFrameNumber = frameNumber, .mStats = &stats };
        }
        mCV.notify_one();
    }

    void Worker::finishUpdate(Misc::FrameClock::time_point statsEpoch, unsigned frameNumber, Misc::FrameStats& stats)
    {
        Diagnostics::Scope timing("wait", "LuaWorker", "finishUpdate");
        if (mThread)
        {
            Diagnostics::AssetObservation barrier("LuaWorker", "updateBarrier", "lua-sync");
            std::unique_lock<std::mutex> lk(mMutex);
            mCV.wait(lk, [&] { return !mUpdateRequest.has_value(); });
        }
        else
        {
            Diagnostics::AssetObservation execution("LuaWorker", "inlineUpdate", "lua-sync");
            update(statsEpoch, frameNumber, stats);
        }
        // Both synchronized and worker callbacks for this frame have finished. GC has not started yet.
        mManager.reportActiveSpellReads(frameNumber, stats);
    }

    void Worker::gc()
    {
        const int steps = Settings::lua().mGcStepsPerFrame;
        if (steps <= 0)
            return;
        if (!mThread)
        {
            mManager.gcStep(steps);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mMutex);
            if (mFrameLua)
                mContinueGc = true;
            mGcRequest = true;
        }
        mCV.notify_one();
    }

    void Worker::finishGc()
    {
        Diagnostics::Scope timing("wait", "LuaWorker", "finishGc");
        if (!mThread)
            return;
        Diagnostics::AssetObservation barrier("LuaWorker", "gcBarrier", "lua-sync");
        if (mFrameLua)
            mContinueGc = false;
        std::unique_lock<std::mutex> lk(mMutex);
        mGcRequest = false;
        mCV.wait(lk, [&] { return !mGcInProgress; });
    }

    void Worker::join()
    {
        if (mThread)
        {
            if (mFrameLua)
                mContinueGc = false;
            {
                std::lock_guard<std::mutex> lk(mMutex);
                mJoinRequest = true;
            }
            mCV.notify_one();
            mThread->join();
        }
    }

    void Worker::update(Misc::FrameClock::time_point statsEpoch, unsigned frameNumber, Misc::FrameStats& stats)
    {
        Diagnostics::setFrame(frameNumber);
        Diagnostics::Scope timing("phase", "LuaWorker", "update");
        Diagnostics::PostLoad::Scope postLoadPhase(Diagnostics::PostLoad::Phase::LuaExecution);
        OMW::ScopedProfile<OMW::UserStatsType::Lua> profile(statsEpoch, frameNumber, stats);

        mManager.update();
    }

    void Worker::run() noexcept
    {
        while (true)
        {
            std::unique_lock<std::mutex> lk(mMutex);
            mCV.wait(lk, [&] { return mUpdateRequest.has_value() || mGcRequest || mJoinRequest; });
            if (mJoinRequest)
                break;

            if (!mUpdateRequest.has_value())
            {
                // GC step with the lock dropped: finishGc() can post its stop request
                // while the step runs. The mutex guards only the flags.
                mGcInProgress = true;
                lk.unlock();
                bool cycleFinished = false;
                try
                {
                    if (mFrameLua)
                    {
                        // No mutex round trip between steps. finishGc and join can cancel
                        // immediately, but still wait for any step already in progress.
                        while (mContinueGc && !mManager.gcStep(sGcStepSize))
                        {
                        }
                        cycleFinished = true;
                    }
                    else
                        cycleFinished = mManager.gcStep(sGcStepSize);
                }
                catch (const std::exception& e)
                {
                    Log(Debug::Error) << "Failed to run Lua GC step: " << e.what();
                    cycleFinished = true;
                }
                lk.lock();
                mGcInProgress = false;
                if (cycleFinished)
                    mGcRequest = false;
                if (!mGcRequest)
                {
                    lk.unlock();
                    mCV.notify_one();
                }
                continue;
            }

            try
            {
                update(mUpdateRequest->mStatsEpoch, mUpdateRequest->mFrameNumber, *mUpdateRequest->mStats);
            }
            catch (const std::exception& e)
            {
                Log(Debug::Error) << "Failed to update LuaManager: " << e.what();
            }

            mUpdateRequest.reset();
            lk.unlock();
            mCV.notify_one();
        }
    }
}
