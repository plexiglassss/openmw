#ifndef OPENMW_MWRENDER_CAPTURE_H
#define OPENMW_MWRENDER_CAPTURE_H

#include <components/diagnostics/blackbox.hpp>
#include <components/diagnostics/capturewriter.hpp>
#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/tracerecorder.hpp>
#include <components/diagnostics/tracevideo.hpp>
#include <components/resource/statsoverlay.hpp>

#include <osg/Stats>
#include <osg/ref_ptr>

#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace osg
{
    class Image;
}

namespace osgViewer
{
    class Viewer;
}

namespace Fx
{
    class Technique;
}

namespace MWRender
{
    class FogManager;
    class GpuScene;
    class RenderingManager;

    namespace Clockwork
    {
        class Renderer;
    }

    std::string postShaderJson(const Fx::Technique& technique);

    // Encodes an image as png or jpg.
    std::string encodeImage(const osg::Image& image, const std::string& format, int quality);

    enum class CaptureKind
    {
        Snapshot,
        Trace,
    };

    /// The process exit code after a lost device.
    inline constexpr int sDeviceLostExitCode = 3;

    struct CaptureOptions
    {
        std::string mNote;
        unsigned mFrame = 0;
        bool mDeveloperQuality = false;
        /// Adds a second image, the GUI over the frame.
        bool mGuiImage = false;
        /// A trace records the main view's visibility changes.
        bool mDeltas = false;
    };

    // Decides which frame a request takes.
    class CaptureSchedule
    {
    public:
        struct Due
        {
            std::string mId;
            CaptureKind mKind = CaptureKind::Snapshot;
            CaptureOptions mOptions;
        };

        void snapshot(std::string id, const CaptureOptions& options);

        void trace(std::string id, double seconds, const CaptureOptions& options);

        bool stopTrace();

        bool recording() const { return mRecording; }

        const CaptureOptions& traceOptions() const { return mTrace.mOptions; }

        /// @param shown False while the renderer presents no frame.
        std::optional<Due> due(unsigned frame, double now, bool shown = true);

        /// Empties the schedule and names what it held.
        std::vector<std::string> drop();

    private:
        struct Request
        {
            std::string mId;
            CaptureKind mKind = CaptureKind::Snapshot;
            CaptureOptions mOptions;
            double mSeconds = 0;
        };

        std::vector<Request> mPending;
        Request mTrace;
        double mTraceEnd = 0;
        bool mRecording = false;
    };

    // What the sections read outside the renderer.
    struct CaptureEnvironment
    {
        std::filesystem::path mLogPath;
        std::filesystem::path mDirectory;
        std::vector<std::filesystem::path> mDataDirectories;
        std::vector<std::filesystem::path> mContentFiles;
    };

    // Takes the snapshots and traces requested.
    class CaptureManager
    {
    public:
        CaptureManager(osgViewer::Viewer* viewer, RenderingManager& rendering, const FogManager& fog);
        ~CaptureManager();

        void setEnvironment(CaptureEnvironment environment);

        void setExitAfterCapture(bool enabled) { mExitAfterCapture = enabled; }

        /// The exit gate waits for this command line capture.
        void waitForExit(const std::string& id);

        /// The exit gate waits for the frame dump to close.
        void waitForDump();

        const std::filesystem::path& directory() const { return mEnvironment.mDirectory; }

        // Any thread may name a capture.
        std::string allocateId();

        void snapshot(const std::string& id, const CaptureOptions& options);

        void trace(const std::string& id, double seconds, const CaptureOptions& options);

        bool stopTrace();

        bool hasPending() const { return mPending != nullptr || !mWriter.idle(); }

        Diagnostics::CaptureStatus status(const std::string& id) const { return mWriter.status(id); }

        const std::string& lastId() const { return mLastId; }

        // Requests name this frame; any thread reads.
        unsigned frame() const { return mFrames.load(std::memory_order_relaxed); }

        void setWatermark(bool enabled) { mWatermark = enabled; }

        void event(std::string_view kind, std::string_view text);

        const Diagnostics::BlackBox& blackBox() const { return mBlackBox; }

        /// The offline stats file takes the scope times too.
        void setScopeStats(bool enabled) { mWriteScopeStats = enabled; }

        // The views the last cull produced.
        void noteViews(std::span<const std::string> names);

        /// Writes the crash capture and ends the process.
        [[noreturn]] void deviceLost();

        /// Serialises identity and config into the arena again.
        void settingsChanged();

        // The engine calls these around rendering.
        // Requests name simulation frames, not viewer frames.
        void beginFrame(unsigned viewerFrame);
        void endFrame(unsigned viewerFrame);

    private:
        enum class RowField
        {
            FrameTime,
            Scope,
            Counter,
        };

        struct RowKey
        {
            std::string mAttribute;
            std::size_t mSlot = 0;
            RowField mField = RowField::Scope;
        };

        void registerScopes();

        void collectRow(unsigned frameNumber);

        void markHitch(const Diagnostics::TimingRow& row);

        void readVram();

        void showWatermark();

        std::array<std::string, 3> watermarkLines(
            const std::string& id, const std::string& note, const std::string& wallTime) const;

        void readKeys(
            const std::vector<RowKey>& keys, const osg::Stats::AttributeMap& map, Diagnostics::TimingRow& row);

        /// Starts a due capture; its frame returns frames later.
        void request(const CaptureSchedule::Due& due, unsigned viewerFrame);

        /// Copies the captured frame's tables, then hands it over.
        void progress();

        /// Hands the pending capture to the writer.
        void finish();

        /// Detaches the renderer, then stops the recorder.
        Diagnostics::TraceResult endRecording();

        /// Arms the trace video when the setting asks.
        void startVideo();

        void prepareArena();

        /// Hands the situation to the arena thread.
        void refreshArena();

        /// Fills the arena off the main thread.
        void runArena();

        /// Copies the rings into the arena; allocates nothing.
        void fillArenaRings();

        /// Cuts text too large for its entry to a note.
        void setArenaText(std::size_t entry, std::string_view text);

        std::string identityJson();

        std::string configJson();

        /// @param events How many recent events it lists.
        std::string situationJson(unsigned frameNumber, const std::string& note, std::size_t events);

        osg::ref_ptr<osgViewer::Viewer> mViewer;
        RenderingManager& mRendering;
        const FogManager& mFog;
        CaptureEnvironment mEnvironment;

        Diagnostics::BlackBox mBlackBox;
        Resource::ScopeStats mScopeStats;
        bool mWriteScopeStats = false;
        Diagnostics::ScopeRegistry& mScopes;
        Diagnostics::CounterRegistry mCounters;
        Diagnostics::CaptureWriter mWriter;
        CaptureSchedule mSchedule;
        /// Outlives the recorder, whose worker writes it.
        Diagnostics::TraceVideo mVideo;
        bool mVideoOn = false;
        Diagnostics::TraceRecorder mRecorder;
        struct PendingCapture;
        std::unique_ptr<PendingCapture> mPending;

        Diagnostics::TraceRows mTraceRows;
        Diagnostics::HitchWatch mHitches;
        std::vector<std::string> mViews;
        std::vector<RowKey> mViewerKeys;
        std::vector<RowKey> mCameraKeys;
        /// The trace counters' last process memory reading.
        Diagnostics::ProcessMemory mMemory;
        double mMemoryRead = 0;

        // One device-local heap's reading.
        struct VramHeap
        {
            std::string mUsedName;
            std::string mBudgetName;
            std::uint64_t mUsed = 0;
            std::uint64_t mBudget = 0;
        };
        /// Empty under OpenGL or without a budget reading.
        std::vector<VramHeap> mVram;
        std::atomic<unsigned> mNextId{ 1 };
        std::string mLastId;
        std::atomic<unsigned> mFrames{ 0 };
        bool mWatermark = true;
        bool mWatermarkShown = false;
        /// The last trace's watermark lines with its verdict.
        std::string mVerdict;
        double mVerdictUntil = 0;
        bool mExitAfterCapture = false;
        bool mSubmitted = false;
        /// Command line requests the exit gate still waits for.
        std::vector<std::string> mExitWaits;
        bool mExitDump = false;
        bool mExitCounted = false;

        /// Entries of the crash capture the arena holds.
        struct ArenaEntries
        {
            std::size_t mManifest = 0;
            std::size_t mIdentity = 0;
            std::size_t mProfile = 0;
            std::size_t mConfig = 0;
            std::size_t mSituation = 0;
            std::size_t mLayout = 0;
            std::size_t mRows = 0;
            std::size_t mEvents = 0;
            std::size_t mCounts = 0;
            std::size_t mMessages = 0;
            std::size_t mFault = 0;
            std::size_t mBreadcrumbs = 0;
            std::size_t mInFlight = 0;
            std::size_t mSwapchain = 0;
            std::size_t mLastFrame = 0;
            std::size_t mDraws = 0;
            std::size_t mCensus = 0;
            std::size_t mLog = 0;
        };

        Diagnostics::CrashArena mArena;
        ArenaEntries mArenaEntries;
        double mArenaRefreshed = 0;
        std::size_t mArenaNames = 0;
        std::mutex mArenaMutex;
        std::condition_variable mArenaWake;
        std::optional<std::string> mArenaSituation;
        bool mArenaStop = false;
        std::thread mArenaThread;
    };

    // Posts one event when the manager exists.
    void captureEvent(std::string_view kind, std::string_view text);

    // One plain directory name under the base, or none.
    std::optional<std::filesystem::path> scriptDumpDirectory(const std::filesystem::path& base, std::string_view name);

    /// The longest frame dump a script may run.
    inline constexpr double sMaxScriptDumpSeconds = 60;

    /// Zero or anything longer runs the maximum.
    double scriptDumpSeconds(double seconds);

    /// The capture census; device counts need a renderer.
    std::string censusJson(const Clockwork::Renderer* renderer, const GpuScene* scene);
}

#endif
