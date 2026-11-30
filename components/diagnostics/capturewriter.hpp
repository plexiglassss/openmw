#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_CAPTUREWRITER_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_CAPTUREWRITER_H

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Diagnostics
{
    enum class Priority
    {
        P0,
        P1,
        P2,
    };

    std::string_view priorityName(Priority priority);

    /// The file name a capture takes.
    std::string captureFileName(const std::string& id, const std::string& wallTimeUtc);

    // What a section costs in the bundle.
    std::size_t deflatedSize(const std::string& text);

    /// One file of a capture; nothing when absent.
    std::optional<std::string> readCaptureEntry(const std::filesystem::path& capture, std::string_view name);

    struct SectionEntry
    {
        std::string mPath;
        std::function<std::string()> mSerialize;
    };

    struct Section
    {
        std::string mName;
        std::string mLetter;
        Priority mPriority = Priority::P1;
        std::size_t mEstimate = 0;
        std::string mAbsent;
        std::vector<SectionEntry> mEntries;
    };

    struct Budget
    {
        std::size_t mTarget = std::size_t{ 50 } * 1024 * 1024;
        std::size_t mHardCap = std::size_t{ 80 } * 1024 * 1024;
    };

    struct Manifest
    {
        std::string mId;
        std::string mKind;
        std::string mNote;
        std::string mQuality;
        std::string mWallTimeUtc;
        std::string mImage;
        /// The same frame with the GUI over it.
        std::string mGuiImage;
        std::string mBuild;
        std::string mRenderer;
        std::string mDevice;
        std::uint32_t mFrame = 0;
        std::uint32_t mViewerFrame = 0;
        std::size_t mRows = 0;
        std::array<std::string, 3> mWatermarkLines;
        /// What the sections did about their size.
        std::vector<std::string> mMeasures;
        int mWatermarkX = 0;
        int mWatermarkY = 0;
        int mWatermarkWidth = 0;
        int mWatermarkHeight = 0;
    };

    enum class CaptureState
    {
        Pending,
        Writing,
        Complete,
        Partial,
        Failed,
    };

    std::string_view captureStateName(CaptureState state);

    struct CaptureStatus
    {
        CaptureState mState = CaptureState::Pending;
        std::string mPath;
        std::size_t mBytes = 0;
        int mDropped = 0;
        std::size_t mRows = 0;
        std::vector<std::string> mSections;
    };

    /// Finishes a manifest and its sections on the worker.
    using Prepare = std::function<void(Manifest&, std::vector<Section>&)>;

    // Builds one .omwcap on a worker thread.
    class CaptureWriter
    {
    public:
        CaptureWriter();
        ~CaptureWriter();

        /// The worker prepares, serializes, compresses and fits the budget.
        void submit(const std::filesystem::path& directory, const Manifest& manifest, std::vector<Section> sections,
            const Budget& budget, Prepare prepare = {});

        bool idle() const;

        /// Marks a capture that could not be assembled.
        void fail(const std::string& id);

        // Capture state the console and Lua read.
        CaptureStatus status(const std::string& id) const;

    private:
        struct Bundle
        {
            std::filesystem::path mPath;
            Manifest mManifest;
            std::vector<Section> mSections;
            std::vector<std::vector<std::string>> mPayloads;
            std::vector<bool> mDropped;
            std::vector<std::string> mMeasures;
            std::vector<std::string> mErrors;
            Budget mBudget;
            Prepare mPrepare;
        };

        void run();

        /// Runs the serializers, dropping by estimate over the target.
        static void serialize(Bundle& bundle);

        /// Fits the bundle to its budget by deflated bytes.
        void write(Bundle& bundle);

        void setStatus(const std::string& id, const CaptureStatus& status);

        mutable std::mutex mMutex;
        std::condition_variable mCondition;
        std::deque<Bundle> mQueue;
        bool mBusy = false;
        bool mStop = false;
        std::map<std::string, CaptureStatus> mStatus;
        std::thread mThread;
    };
}

#endif
