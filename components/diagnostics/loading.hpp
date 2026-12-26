#ifndef OPENMW_DIAGNOSTICS_LOADING_H
#define OPENMW_DIAGNOSTICS_LOADING_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <ostream>
#include <string_view>

namespace Diagnostics::Loading
{
    using Clock = std::chrono::steady_clock;
    inline double milliseconds(Clock::duration duration)
    {
        return std::chrono::duration<double, std::milli>(duration).count();
    }

    enum class Stage : std::size_t
    {
        PlayerWorldSetup,
        PlayerBaseSetup,
        PlayerLuaSetup,
        PlayerRender,
        PlayerUi,
        PlayerMechanics,
        PlayerCamera,
        ViewReset,
        QuadTree,
        ViewSelection,
        RenderNodes,
        ProgressReporting,
        TerrainChunks,
        ObjectChunks,
        GroundcoverChunks,
        ObjectReferences,
        ObjectReferenceRead,
        ObjectSelection,
        ObjectTemplates,
        ObjectAnalysis,
        ObjectInstances,
        ObjectMerge,
        ObjectCompile,
        ObjectFinish,
        TemplateRequest,
        TemplateCache,
        TemplatePrepare,
        TemplateLoad,
        TemplateFiltering,
        TemplateShaders,
        TemplateOptimize,
        TemplateCompile,
        TemplatePublish,
        TemplateWait,
        TemplateCpu,
        PagedBatchWall,
        PagedModelCpu,
        PagedModelLoadCpu,
        PagedModelShaderCpu,
        PlayerInventoryList,
        PlayerPreviewRebuild,
        PlayerPreviewUpdate,
        PlayerSpellWindow,
        PlayerMagicEffects,
        PlayerPreviewGeometry,
        PlayerArmorCaption,
        PlayerArmorCaptionHidden,
        LuaContainerStartup,
        PagedChunkGroup,
        PagedCandidateSelection,
        CellModel,
        CellRendering,
        CellMechanics,
        CellPhysics,
        CellLua,
        CellProgress,
        LoadingDraw,
        LoadingInput,
        LoadingEvent,
        LoadingUpdate,
        LoadingRender,
        LoadingAdvance,
        CullPrepare,
        CullTraverse,
        SceneryPrepared,
        SceneryRequired,
        SceneryAhead,
        SceneryCancelled,
        Count
    };
    inline constexpr std::size_t stageCount = static_cast<std::size_t>(Stage::Count);
    inline constexpr std::array<std::string_view, stageCount> stageNames = { "playerWorldSetup", "playerBaseSetup",
        "playerLuaSetup", "playerRender", "playerUi", "playerMechanics", "playerCamera", "viewReset", "quadTree",
        "viewSelection", "renderNodes", "progressReporting", "terrainChunks", "objectChunks", "groundcoverChunks",
        "objectReferences", "objectReferenceRead", "objectSelection", "objectTemplates", "objectAnalysis",
        "objectInstances", "objectMerge", "objectCompile", "objectFinish", "templateRequest", "templateCache",
        "templatePrepare", "templateLoad", "templateFiltering", "templateShaders", "templateOptimize",
        "templateCompile", "templatePublish", "templateWait", "templateCpu", "pagedBatchWall", "pagedModelCpu",
        "pagedModelLoadCpu", "pagedModelShaderCpu", "playerInventoryList", "playerPreviewRebuild",
        "playerPreviewUpdate", "playerSpellWindow", "playerMagicEffects", "playerPreviewGeometry", "playerArmorCaption",
        "playerArmorCaptionHidden", "luaContainerStartup", "pagedChunkGroup", "pagedCandidateSelection", "cellModel",
        "cellRendering", "cellMechanics", "cellPhysics", "cellLua", "cellProgress", "loadingDraw", "loadingInput",
        "loadingEvent", "loadingUpdate", "loadingRender", "loadingAdvance", "cullPrepare", "cullTraverse",
        "sceneryPrepared", "sceneryRequired", "sceneryAhead", "sceneryCancelled" };

    enum class TemplateMissReason
    {
        PendingRegistry,
        Prepared,
        Waited,
        CacheRecheck,
    };

    struct SlowTemplate
    {
        // Fixed storage keeps both memory and a captured session's log output bounded.
        std::array<char, 256> path{};
        std::size_t pathSize = 0;
        double elapsedMs = 0;
        TemplateMissReason reason = TemplateMissReason::PendingRegistry;
        bool truncated = false;
        bool exception = false;
    };

    struct Metrics
    {
        std::array<double, stageCount> elapsedMs{};
        std::array<double, stageCount> maxElapsedMs{};
        std::array<std::uint64_t, stageCount> calls{};
        std::array<unsigned, stageCount> depth{};
        std::array<SlowTemplate, 3> slowTemplates{};
        std::size_t slowTemplateCount = 0;

        void recordTemplateMiss(std::string_view path, TemplateMissReason reason, double elapsed, bool exception) noexcept
        {
            if (!(elapsed >= 0))
                return;
            std::size_t position = 0;
            while (position < slowTemplateCount && elapsed <= slowTemplates[position].elapsedMs)
                ++position;
            if (position == slowTemplates.size())
                return;
            const auto last = std::min(slowTemplateCount, slowTemplates.size() - 1);
            for (std::size_t i = last; i > position; --i)
                slowTemplates[i] = slowTemplates[i - 1];
            auto& entry = slowTemplates[position];
            entry = {};
            entry.pathSize = std::min(path.size(), entry.path.size());
            std::copy_n(path.begin(), entry.pathSize, entry.path.begin());
            entry.elapsedMs = elapsed;
            entry.reason = reason;
            entry.truncated = path.size() > entry.pathSize;
            entry.exception = exception;
            slowTemplateCount = std::min(slowTemplateCount + 1, slowTemplates.size());
        }

        void accumulate(Stage destination, const Metrics& other, Stage source)
        {
            const auto to = static_cast<std::size_t>(destination);
            const auto from = static_cast<std::size_t>(source);
            elapsedMs[to] += other.elapsedMs[from];
            maxElapsedMs[to] = std::max(maxElapsedMs[to], other.maxElapsedMs[from]);
            calls[to] += other.calls[from];
        }
    };
    inline thread_local Metrics* currentMetrics = nullptr;

    class Session
    {
        Metrics* const mPrevious = currentMetrics;
    public:
        explicit Session(Metrics& metrics) { currentMetrics = &metrics; }
        ~Session() { currentMetrics = mPrevious; }
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
    };

    class Timer
    {
        Metrics* const mMetrics = currentMetrics;
        const std::size_t mIndex;
        Clock::time_point mStart{};
        bool mOuter = false;
    public:
        explicit Timer(Stage stage) : mIndex(static_cast<std::size_t>(stage))
        {
            // Outside a player/terrain capture this is only a TLS check.
            if (mMetrics)
            {
                ++mMetrics->calls[mIndex];
                mOuter = mMetrics->depth[mIndex]++ == 0;
                if (mOuter)
                    mStart = Clock::now();
            }
        }
        ~Timer()
        {
            if (mMetrics)
            {
                --mMetrics->depth[mIndex];
                if (mOuter)
                {
                    const double elapsed = milliseconds(Clock::now() - mStart);
                    mMetrics->elapsedMs[mIndex] += elapsed;
                    mMetrics->maxElapsedMs[mIndex] = std::max(mMetrics->maxElapsedMs[mIndex], elapsed);
                }
            }
        }
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
    };

    class TemplateMiss
    {
        Metrics* const mMetrics = currentMetrics;
        const std::string_view mPath;
        Clock::time_point mStart{};
        const int mExceptions = std::uncaught_exceptions();
        TemplateMissReason mReason = TemplateMissReason::PendingRegistry;
    public:
        // Construct only after the initial cache lookup missed. Outside a capture
        // this performs no clock read or path allocation, including at destruction.
        explicit TemplateMiss(std::string_view path) : mPath(path)
        {
            if (mMetrics)
                mStart = Clock::now();
        }
        ~TemplateMiss()
        {
            if (mMetrics)
                mMetrics->recordTemplateMiss(mPath, mReason, milliseconds(Clock::now() - mStart),
                    std::uncaught_exceptions() > mExceptions);
        }
        void setReason(TemplateMissReason reason) { mReason = reason; }
        TemplateMiss(const TemplateMiss&) = delete;
        TemplateMiss& operator=(const TemplateMiss&) = delete;
    };

    inline std::string_view templateMissReasonName(TemplateMissReason reason)
    {
        switch (reason)
        {
            case TemplateMissReason::Prepared: return "prepared";
            case TemplateMissReason::Waited: return "waited";
            case TemplateMissReason::CacheRecheck: return "cacheRecheck";
            case TemplateMissReason::PendingRegistry: return "pendingRegistry";
        }
        return "unknown";
    }

    inline void writeTemplatePath(std::ostream& stream, const SlowTemplate& entry)
    {
        constexpr std::string_view hex = "0123456789abcdef";
        stream << '"';
        for (std::size_t i = 0; i < entry.pathSize; ++i)
        {
            const auto c = static_cast<unsigned char>(entry.path[i]);
            if (c == '\\' || c == '"')
                stream << '\\' << static_cast<char>(c);
            else if (c < 32 || c >= 127)
                stream << "\\x" << hex[c >> 4] << hex[c & 15];
            else
                stream << static_cast<char>(c);
        }
        stream << '"';
    }

    inline std::ostream& operator<<(std::ostream& stream, const Metrics& metrics)
    {
        for (std::size_t i = 0; i < stageCount; ++i)
            if (metrics.calls[i])
            {
                stream << ' ' << stageNames[i] << "Ms=" << metrics.elapsedMs[i] << "/calls=" << metrics.calls[i];
                if (i == static_cast<std::size_t>(Stage::LoadingDraw))
                    stream << "/maxMs=" << metrics.maxElapsedMs[i];
            }
        for (std::size_t i = 0; i < metrics.slowTemplateCount; ++i)
        {
            const auto& entry = metrics.slowTemplates[i];
            stream << " templateMiss" << i + 1 << "={reason=" << templateMissReasonName(entry.reason)
                   << ",ms=" << entry.elapsedMs << ",exception=" << entry.exception << ",truncated=" << entry.truncated
                   << ",path=";
            writeTemplatePath(stream, entry);
            stream << '}';
        }
        return stream;
    }

    struct JobSnapshot
    {
        std::uint64_t id = 0;
        bool enqueueRecorded = false;
        bool started = false;
        bool finished = false;
        bool abortRequested = false;
        bool exception = false;
        double enqueueToStartMs = 0;
        double workMs = 0;
        Metrics metrics;
    };

    class Job
    {
        inline static std::atomic<std::uint64_t> sNextId{ 1 };
        mutable std::mutex mMutex;
        Clock::time_point mEnqueued{};
        Clock::time_point mStarted{};
        JobSnapshot mSnapshot;
    public:
        Job() { mSnapshot.id = sNextId.fetch_add(1, std::memory_order_relaxed); }
        void enqueued(Clock::time_point now = Clock::now())
        {
            const std::lock_guard lock(mMutex);
            mEnqueued = now;
            mSnapshot.enqueueRecorded = true;
        }
        void started(Clock::time_point now = Clock::now())
        {
            const std::lock_guard lock(mMutex);
            mStarted = now;
            mSnapshot.started = true;
            if (mSnapshot.enqueueRecorded)
                mSnapshot.enqueueToStartMs = milliseconds(now - mEnqueued);
        }
        void finished(const Metrics& metrics, bool abortRequested, bool exception,
            Clock::time_point now = Clock::now())
        {
            const std::lock_guard lock(mMutex);
            mSnapshot.workMs = milliseconds(now - mStarted);
            mSnapshot.metrics = metrics;
            mSnapshot.abortRequested = abortRequested;
            mSnapshot.exception = exception;
            mSnapshot.finished = true;
        }
        JobSnapshot snapshot() const
        {
            const std::lock_guard lock(mMutex);
            return mSnapshot;
        }
    };

    class JobRun
    {
        Job& mJob;
        const std::atomic<bool>& mAbort;
        const int mExceptions = std::uncaught_exceptions();
        Metrics mMetrics;
        Session mSession{ mMetrics };
    public:
        JobRun(Job& job, const std::atomic<bool>& abort) : mJob(job), mAbort(abort) { mJob.started(); }
        ~JobRun()
        {
            mJob.finished(mMetrics, mAbort.load(std::memory_order_relaxed), std::uncaught_exceptions() > mExceptions);
        }
        JobRun(const JobRun&) = delete;
        JobRun& operator=(const JobRun&) = delete;
    };
}
#endif
