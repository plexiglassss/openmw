#include "preloadpool.hpp"

#include <algorithm>

#include <components/misc/thread.hpp>

namespace Terrain
{
    PreloadPool::PreloadPool(std::size_t helpers)
    {
        mThreads.reserve(helpers);
        for (std::size_t i = 0; i < helpers; ++i)
            mThreads.emplace_back([this] { serve(); });
    }

    PreloadPool::~PreloadPool()
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mWake.notify_all();
        for (std::thread& thread : mThreads)
            thread.join();
    }

    std::size_t PreloadPool::defaultHelpers()
    {
        const unsigned threads = Misc::getUsableThreadCount();
        // Idle helpers starve on busy machines and stall preloads.
        return threads > 4 ? std::min<std::size_t>((threads - 4) / 2, 4) : 0;
    }

    void PreloadPool::run(const std::function<void()>& work)
    {
        std::lock_guard<std::mutex> running(mRunMutex);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mWork = &work;
            mBusy = mThreads.size();
            ++mGeneration;
        }
        mWake.notify_all();
        work();
        std::unique_lock<std::mutex> lock(mMutex);
        mDone.wait(lock, [&] { return mBusy == 0; });
        mWork = nullptr;
    }

    void PreloadPool::serve()
    {
        // Loading and the frame threads go first.
        Misc::setCurrentThreadIdlePriority();
        std::uint64_t seen = 0;
        std::unique_lock<std::mutex> lock(mMutex);
        while (true)
        {
            mWake.wait(lock, [&] { return mStop || mGeneration != seen; });
            if (mStop)
                return;
            seen = mGeneration;
            const std::function<void()>* work = mWork;
            lock.unlock();
            (*work)();
            lock.lock();
            if (--mBusy == 0)
                mDone.notify_all();
        }
    }
}
