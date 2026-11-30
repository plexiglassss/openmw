#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_CRASHARENA_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_CRASHARENA_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics
{
    /// Leads each raw ring a crash capture carries.
    struct RawHeader
    {
        std::array<char, 4> mMagic{ 'O', 'M', 'W', 'R' };
        std::uint32_t mRecordBytes = 0;
        std::uint32_t mRecords = 0;
        /// Records ever added, kept or not.
        std::uint32_t mTotal = 0;
    };

    /// A pass edge the GPU reached before a loss.
    struct RawBreadcrumb
    {
        /// "checkpoint" or "marker".
        std::array<char, 12> mSource{};
        /// The VkPipelineStageFlagBits the edge reached.
        std::uint32_t mStage = 0;
        /// Counts edges in recording order.
        std::uint32_t mSequence = 0;
        std::uint32_t mEnd = 0;
        std::array<char, 40> mPass{};
    };

    inline constexpr std::size_t sBreadcrumbRecords = 16;

    /// A bucket draw a breadcrumb sequence names.
    struct RawBucketMark
    {
        std::uint32_t mSequence = 0;
        std::uint32_t mBucket = 0;
        /// Indirect commands in the draw.
        std::uint32_t mCommands = 0;
        /// One for per-view dynamic commands.
        std::uint32_t mDynamic = 0;
        /// The program's template.
        std::array<char, 48> mLabel{};
    };

    inline constexpr std::size_t sBucketMarks = 512;

    /// One swapchain result a crash capture keeps.
    struct RawSwapchainEvent
    {
        /// Steady clock nanoseconds.
        std::uint64_t mTime = 0;
        std::int32_t mResult = 0;
        /// A DriverCall.
        std::uint32_t mCall = 0;
        std::uint32_t mBuilds = 0;
        /// The SwapchainState after the result.
        std::uint32_t mState = 0;
    };

    inline constexpr std::size_t sSwapchainEvents = 32;

    /// Leads the last good frame's pixels.
    struct RawFrameHeader
    {
        std::array<char, 4> mMagic{ 'O', 'M', 'W', 'I' };
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        /// The frame counter, RGBA8 rows top-down.
        std::uint32_t mFrame = 0;
    };

    /// The widest last good frame a crash keeps.
    inline constexpr std::uint32_t sLastFrameWidth = 320;

    /// Completed pixels a crash copies; mapped until replaced.
    void publishLastFrame(const void* pixels, std::uint32_t width, std::uint32_t height, std::uint32_t frame);

    /// Copies text into a record field, cut and terminated.
    template <std::size_t size>
    void copyText(std::array<char, size>& field, std::string_view text)
    {
        const std::size_t length = std::min(text.size(), size - 1);
        std::copy_n(text.begin(), length, field.begin());
        std::fill(field.begin() + static_cast<std::ptrdiff_t>(length), field.end(), '\0');
    }

    /// Writes a RawHeader, then the newest records, oldest first.
    template <class Record, class Fill>
    std::size_t writeRaw(std::span<char> room, std::size_t count, std::uint32_t total, Fill&& fillRecord)
    {
        if (room.size() < sizeof(RawHeader))
            return 0;
        const std::size_t fit = std::min(count, (room.size() - sizeof(RawHeader)) / sizeof(Record));
        RawHeader header;
        header.mRecordBytes = static_cast<std::uint32_t>(sizeof(Record));
        header.mRecords = static_cast<std::uint32_t>(fit);
        header.mTotal = total;
        std::memcpy(room.data(), &header, sizeof(header));
        Record record{};
        for (std::size_t i = 0; i < fit; ++i)
        {
            fillRecord(count - fit + i, record);
            std::memcpy(room.data() + sizeof(RawHeader) + i * sizeof(Record), &record, sizeof(Record));
        }
        return sizeof(RawHeader) + fit * sizeof(Record);
    }

    /// A stored zip rewritten in place without allocating.
    class CrashArena
    {
    public:
        /// Adds an entry before layout; fill pads it.
        std::size_t reserve(std::string path, std::size_t capacity, char fill);

        /// Places the entries and fixes the file.
        void layout(std::filesystem::path file);

        bool ready() const { return !mBytes.empty(); }

        std::size_t capacity(std::size_t entry) const { return mEntries[entry].mCapacity; }

        /// Copies bytes in; longer ones are cut.
        void set(std::size_t entry, std::string_view bytes);

        /// The writer fills the room and returns bytes used.
        template <class Writer>
        void fill(std::size_t entry, Writer&& writer)
        {
            const std::lock_guard lock(mMutex);
            const Entry& target = mEntries[entry];
            seal(target, writer(std::span<char>(mBytes.data() + target.mData, target.mCapacity)));
        }

        /// The manifest entry and head a crash closes.
        void setManifest(std::size_t entry, std::string head, const std::atomic<unsigned>& frame);

        /// The log whose tail a crash reads into entry.
        void setLogTail(std::size_t entry, std::filesystem::path log);

        /// The entry a crash copies the in-flight calls into.
        void setInFlight(std::size_t entry);

        /// The entry a crash copies the last good frame into.
        void setLastFrame(std::size_t entry);

        /// Closes the crash with the reason, then writes the file.
        bool writeCrash(std::string_view reason);

        /// Makes this the arena fatal signals write.
        void arm();

        /// Writes the armed arena without waiting; null when none.
        static const std::filesystem::path* writeArmed(std::string_view reason);

        /// Closes the armed arena for another process to copy.
        static void closeArmed(std::string_view reason);

        const std::filesystem::path& file() const { return mFile; }

        /// The finished zip, valid from layout on.
        std::span<const char> bytes() const { return mBytes; }

        ~CrashArena();

    private:
        struct Entry
        {
            std::string mPath;
            std::size_t mCapacity = 0;
            char mFill = ' ';
            std::size_t mHeader = 0;
            std::size_t mData = 0;
            std::size_t mCentral = 0;
        };

        void seal(const Entry& entry, std::size_t used);

        void readLogTail();

        void readInFlight();

        void readLastFrame();

        void closeManifest(std::string_view reason);

        bool writeFile() const;

        inline static std::atomic<CrashArena*> sArmed{ nullptr };

        mutable std::mutex mMutex;
        std::vector<Entry> mEntries;
        std::vector<char> mBytes;
        std::filesystem::path mFile;
        std::size_t mManifest = 0;
        std::string mManifestHead;
        const std::atomic<unsigned>* mFrame = nullptr;
        std::size_t mLogTail = 0;
        std::filesystem::path mLog;
        std::optional<std::size_t> mInFlight;
        std::optional<std::size_t> mLastFrame;
    };

    /// Reads a file's last bytes into room.
    /// @note Allocates nothing.
    std::size_t readTail(const std::filesystem::path& file, std::span<char> room);
}

#endif
