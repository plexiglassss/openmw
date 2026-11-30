#ifndef OPENMW_COMPONENTS_TERRAIN_PRELOADPOOL_H
#define OPENMW_COMPONENTS_TERRAIN_PRELOADPOOL_H

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace Terrain
{
    /// Idle-priority helpers that share one preload's chunk builds.
    class PreloadPool
    {
    public:
        explicit PreloadPool(std::size_t helpers);
        ~PreloadPool();

        PreloadPool(const PreloadPool&) = delete;
        PreloadPool& operator=(const PreloadPool&) = delete;

        /// Helpers for this machine; none on four threads or fewer.
        static std::size_t defaultHelpers();

        /// Calls work on the caller and every helper, then waits.
        void run(const std::function<void()>& work);

        std::size_t getHelperCount() const { return mThreads.size(); }

    private:
        void serve();

        std::mutex mRunMutex;
        std::mutex mMutex;
        std::condition_variable mWake;
        std::condition_variable mDone;
        const std::function<void()>* mWork = nullptr;
        std::uint64_t mGeneration = 0;
        std::size_t mBusy = 0;
        bool mStop = false;
        std::vector<std::thread> mThreads;
    };
}

#endif
