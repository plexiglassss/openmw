#include "gameplaycompile.hpp"

#include <components/diagnostics/timing.hpp>
#include <components/misc/combinedperformance.hpp>

#include <osg/FrameStamp>
#include <osg/GLObjects>
#include <osg/Timer>
#include <OpenThreads/ScopedLock>

#include <algorithm>
#include <iterator>

namespace SceneUtil
{
    namespace
    {
        // A worker without a frame would otherwise accumulate all GL work at
        // frame -1. Never flush an active scope (its counters live in rows).
        struct CompileFrame
        {
            Diagnostics::ThreadState* mWorker = nullptr;

            explicit CompileFrame(const osg::FrameStamp* stamp)
            {
                if (!stamp || !Diagnostics::enabled())
                    return;
                auto& state = Diagnostics::state();
                if (state.frame == -1 && !state.active)
                {
                    Diagnostics::setFrame(stamp->getFrameNumber());
                    mWorker = &state;
                }
            }

            ~CompileFrame()
            {
                if (mWorker)
                {
                    mWorker->flush();
                    mWorker->frame = -1;
                }
            }
        };
    }

    GameplayCompileOperation::GameplayCompileOperation(osg::Stats* stats, double target)
        : mStats(stats)
        , mGameplayBudget(std::min(0.001, 0.06 / std::max(1.0, target)))
    {
        setTargetFrameRate(std::max(1.0, target));
        setMinimumTimeAvailableForGLCompileAndDeletePerFrame(mGameplayBudget);
        // OSG counts already-compiled dependencies as operations too. Two per
        // frame can indefinitely delay the completion of a shared-resource set.
        setMaximumNumOfObjectsToCompilePerFrame(256);
    }

    void GameplayCompileOperation::operator()(osg::GraphicsContext* context)
    {
        osg::Timer clock;
        const auto* stamp = context->getState()->getFrameStamp();
        const CompileFrame frame(stamp);
        if (mLoading.load(std::memory_order_relaxed))
        {
            mBoundedPasses.store(0, std::memory_order_relaxed);
            osgUtil::IncrementalCompileOperation::operator()(context);
        }
        else
        {
            // Copying hundreds of ref_ptrs under the submission lock can use
            // the whole GL budget before even one request reaches the driver.
            // Start with OSG's full snapshot. After a saturated pass, sample
            // only the front in its existing order. Never splice live lists,
            // inspect a context's mutable compile map or bypass completion.
            constexpr unsigned prefix = 32;
            const bool adaptive = Misc::useFrameUploads();
            const unsigned remaining = adaptive ? mBoundedPasses.exchange(0, std::memory_order_relaxed) : 0;
            CompileInfo info(context, this);
            info.compileAll = false;
            const auto limit = getMaximumNumOfObjectsToCompilePerFrame();
            info.maxNumObjectsToCompile = limit;
            info.allocatedTime = mGameplayBudget;
            CompileSets pending;
            std::size_t depth;
            {
                Diagnostics::Scope timing("graphics", "preparation", "queue snapshot");
                const OpenThreads::ScopedLock<OpenThreads::Mutex> lock(_toCompileMutex);
                depth = _toCompile.size();
                if (remaining && depth > prefix)
                    pending.assign(_toCompile.begin(), std::next(_toCompile.begin(), prefix));
                else
                    pending = _toCompile;
            }
            const auto sampled = pending.size();
            // Flush and compile share one elapsed-time allowance. Checking the
            // deadline between operations cannot preempt an individual driver call.
            double flushTime = std::max(0.0, std::min(mGameplayBudget * 0.1,
                mGameplayBudget - info.timer.elapsedTime()));
            if (flushTime > 0)
            {
                Diagnostics::Scope timing("graphics", "preparation", "deletion");
                osg::flushDeletedGLObjects(context->getState()->getContextID(),
                    stamp ? stamp->getReferenceTime() : 0.0, flushTime);
            }
            {
                Diagnostics::Scope timing("graphics", "preparation", "queue execution");
                compileSets(pending, info);
            }
            // Immediately resume full snapshots on a drained prefix or spare
            // budget. Refresh at least every 16 passes even under sustained
            // pressure, including lists waiting for other graphics contexts.
            if (adaptive && depth > prefix && !pending.empty() && !info.okToCompile())
                mBoundedPasses.store(remaining ? remaining - 1 : 15, std::memory_order_relaxed);
            if (stamp && mStats && mStats->collectStats("resource"))
            {
                const auto n = stamp->getFrameNumber();
                mStats->setAttribute(n, "GL compile queue depth", static_cast<double>(depth));
                mStats->setAttribute(n, "GL compile queue sampled", static_cast<double>(sampled));
                mStats->setAttribute(n, "GL compile operations", static_cast<double>(limit - info.maxNumObjectsToCompile));
            }
        }
        if (stamp && mStats && mStats->collectStats("resource"))
            mStats->setAttribute(stamp->getFrameNumber(), "GL incremental compile operation time", clock.time_s());
    }
}
