#include "crasharena.hpp"

#include "identity.hpp"
#include "inflight.hpp"

#include <zlib.h>

#include <cstring>
#include <format>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Diagnostics
{
    namespace
    {
        // Static, so a signal handler reads them.
        std::atomic<const void*> sLastPixels{ nullptr };
        std::atomic<std::uint32_t> sLastWidth{ 0 };
        std::atomic<std::uint32_t> sLastHeight{ 0 };
        std::atomic<std::uint32_t> sLastFrameNumber{ 0 };

        constexpr std::size_t sLocalHeader = 30;
        constexpr std::size_t sCentralHeader = 46;
        constexpr std::size_t sEndRecord = 22;
        // January 1980, the zip epoch; the manifest carries the time.
        constexpr std::uint32_t sDosDate = (1 << 5) | 1;

        void putLittle(char* out, std::uint32_t value, int bytes)
        {
            for (int i = 0; i < bytes; ++i)
                out[i] = static_cast<char>((value >> (8 * i)) & 0xff);
        }

        // Closes a manifest head; allocates nothing.
        std::size_t writeCrashManifest(
            std::span<char> room, std::string_view head, std::string_view reason, std::uint32_t frame)
        {
            std::array<char, 32> wall{};
            const std::size_t wallSize = writeUtcNow(wall);
            const auto result = std::format_to_n(room.data(), static_cast<std::ptrdiff_t>(room.size()),
                "{},\"reason\":\"{}\",\"frame\":{},\"wall_time_utc\":\"{}\"}}", head, reason, frame,
                std::string_view(wall.data(), wallSize));
            return std::min(static_cast<std::size_t>(result.size), room.size());
        }
    }

    std::size_t CrashArena::reserve(std::string path, std::size_t capacity, char fill)
    {
        mEntries.push_back(Entry{ std::move(path), capacity, fill });
        return mEntries.size() - 1;
    }

    void CrashArena::layout(std::filesystem::path file)
    {
        const std::lock_guard lock(mMutex);
        mFile = std::move(file);
        std::size_t size = sEndRecord;
        for (const Entry& entry : mEntries)
            size += sLocalHeader + sCentralHeader + 2 * entry.mPath.size() + entry.mCapacity;
        mBytes.assign(size, '\0');

        std::size_t at = 0;
        for (Entry& entry : mEntries)
        {
            entry.mHeader = at;
            char* header = mBytes.data() + at;
            putLittle(header, 0x04034b50, 4);
            putLittle(header + 4, 10, 2);
            putLittle(header + 12, sDosDate, 2);
            putLittle(header + 18, static_cast<std::uint32_t>(entry.mCapacity), 4);
            putLittle(header + 22, static_cast<std::uint32_t>(entry.mCapacity), 4);
            putLittle(header + 26, static_cast<std::uint32_t>(entry.mPath.size()), 2);
            std::copy(entry.mPath.begin(), entry.mPath.end(), header + sLocalHeader);
            entry.mData = at + sLocalHeader + entry.mPath.size();
            at = entry.mData + entry.mCapacity;
        }
        const std::size_t central = at;
        for (Entry& entry : mEntries)
        {
            entry.mCentral = at;
            char* header = mBytes.data() + at;
            putLittle(header, 0x02014b50, 4);
            putLittle(header + 4, 20, 2);
            putLittle(header + 6, 10, 2);
            putLittle(header + 14, sDosDate, 2);
            putLittle(header + 20, static_cast<std::uint32_t>(entry.mCapacity), 4);
            putLittle(header + 24, static_cast<std::uint32_t>(entry.mCapacity), 4);
            putLittle(header + 28, static_cast<std::uint32_t>(entry.mPath.size()), 2);
            putLittle(header + 42, static_cast<std::uint32_t>(entry.mHeader), 4);
            std::copy(entry.mPath.begin(), entry.mPath.end(), header + sCentralHeader);
            at += sCentralHeader + entry.mPath.size();
        }
        char* end = mBytes.data() + at;
        putLittle(end, 0x06054b50, 4);
        putLittle(end + 8, static_cast<std::uint32_t>(mEntries.size()), 2);
        putLittle(end + 10, static_cast<std::uint32_t>(mEntries.size()), 2);
        putLittle(end + 12, static_cast<std::uint32_t>(at - central), 4);
        putLittle(end + 16, static_cast<std::uint32_t>(central), 4);
        for (const Entry& entry : mEntries)
            seal(entry, 0);
    }

    void CrashArena::set(std::size_t entry, std::string_view bytes)
    {
        fill(entry, [&](std::span<char> room) {
            const std::size_t used = std::min(bytes.size(), room.size());
            std::memcpy(room.data(), bytes.data(), used);
            return used;
        });
    }

    void CrashArena::seal(const Entry& entry, std::size_t used)
    {
        char* data = mBytes.data() + entry.mData;
        std::fill(data + std::min(used, entry.mCapacity), data + entry.mCapacity, entry.mFill);
        const std::uint32_t crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(data), static_cast<uInt>(entry.mCapacity)));
        putLittle(mBytes.data() + entry.mHeader + 14, crc, 4);
        putLittle(mBytes.data() + entry.mCentral + 16, crc, 4);
    }

    CrashArena::~CrashArena()
    {
        CrashArena* self = this;
        sArmed.compare_exchange_strong(self, nullptr);
    }

    void CrashArena::setManifest(std::size_t entry, std::string head, const std::atomic<unsigned>& frame)
    {
        const std::lock_guard lock(mMutex);
        mManifest = entry;
        mManifestHead = std::move(head);
        mFrame = &frame;
        // A copy taken without a crash handler still parses.
        closeManifest("not closed");
    }

    bool CrashArena::writeCrash(std::string_view reason)
    {
        readLogTail();
        const std::lock_guard lock(mMutex);
        readInFlight();
        readLastFrame();
        closeManifest(reason);
        return writeFile();
    }

    void CrashArena::arm()
    {
        sArmed.store(this, std::memory_order_release);
    }

    const std::filesystem::path* CrashArena::writeArmed(std::string_view reason)
    {
        CrashArena* const arena = sArmed.load(std::memory_order_acquire);
        if (arena == nullptr)
            return nullptr;
        arena->readLogTail();
        // A held lock may leave one entry torn.
        const std::unique_lock lock(arena->mMutex, std::try_to_lock);
        arena->readInFlight();
        arena->readLastFrame();
        arena->closeManifest(reason);
        return arena->writeFile() ? &arena->mFile : nullptr;
    }

    void CrashArena::closeArmed(std::string_view reason)
    {
        CrashArena* const arena = sArmed.load(std::memory_order_acquire);
        if (arena == nullptr)
            return;
        arena->readLogTail();
        const std::unique_lock lock(arena->mMutex, std::try_to_lock);
        arena->readInFlight();
        arena->readLastFrame();
        arena->closeManifest(reason);
    }

    void CrashArena::setLogTail(std::size_t entry, std::filesystem::path log)
    {
        const std::lock_guard lock(mMutex);
        mLogTail = entry;
        mLog = std::move(log);
    }

    void CrashArena::setInFlight(std::size_t entry)
    {
        const std::lock_guard lock(mMutex);
        mInFlight = entry;
    }

    void CrashArena::readInFlight()
    {
        if (mBytes.empty() || !mInFlight.has_value())
            return;
        const Entry& entry = mEntries[*mInFlight];
        seal(entry, copyInFlight(std::span<char>(mBytes.data() + entry.mData, entry.mCapacity)));
    }

    void CrashArena::setLastFrame(std::size_t entry)
    {
        const std::lock_guard lock(mMutex);
        mLastFrame = entry;
    }

    void CrashArena::readLastFrame()
    {
        if (mBytes.empty() || !mLastFrame.has_value())
            return;
        const Entry& entry = mEntries[*mLastFrame];
        const std::span<char> room(mBytes.data() + entry.mData, entry.mCapacity);
        RawFrameHeader header;
        const void* const pixels = sLastPixels.load(std::memory_order_acquire);
        header.mWidth = sLastWidth.load(std::memory_order_relaxed);
        header.mHeight = sLastHeight.load(std::memory_order_relaxed);
        header.mFrame = sLastFrameNumber.load(std::memory_order_relaxed);
        const std::size_t bytes = std::size_t{ header.mWidth } * header.mHeight * 4;
        if (pixels == nullptr || sizeof(header) + bytes > room.size())
            return;
        std::memcpy(room.data(), &header, sizeof(header));
        std::memcpy(room.data() + sizeof(header), pixels, bytes);
        seal(entry, sizeof(header) + bytes);
    }

    void publishLastFrame(const void* pixels, std::uint32_t width, std::uint32_t height, std::uint32_t frame)
    {
        // A crash between these stores reads one frame torn.
        sLastPixels.store(nullptr, std::memory_order_release);
        sLastWidth.store(width, std::memory_order_relaxed);
        sLastHeight.store(height, std::memory_order_relaxed);
        sLastFrameNumber.store(frame, std::memory_order_relaxed);
        sLastPixels.store(pixels, std::memory_order_release);
    }

    void CrashArena::readLogTail()
    {
        // Only crashes write this entry, so it reads unlocked.
        if (mBytes.empty() || mLog.empty())
            return;
        const Entry& log = mEntries[mLogTail];
        const std::span<char> room(mBytes.data() + log.mData, log.mCapacity);
        seal(log, maskHomeInPlace(room, readTail(mLog, room)));
    }

    void CrashArena::closeManifest(std::string_view reason)
    {
        if (mBytes.empty() || mFrame == nullptr)
            return;
        const Entry& entry = mEntries[mManifest];
        seal(entry,
            writeCrashManifest(std::span<char>(mBytes.data() + entry.mData, entry.mCapacity), mManifestHead, reason,
                mFrame->load(std::memory_order_relaxed)));
    }

    bool CrashArena::writeFile() const
    {
        if (mBytes.empty())
            return false;
#ifdef _WIN32
        const HANDLE handle
            = CreateFileW(mFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return false;
        std::size_t done = 0;
        while (done < mBytes.size())
        {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(mBytes.size() - done, 1 << 30));
            if (!WriteFile(handle, mBytes.data() + done, chunk, &written, nullptr) || written == 0)
                break;
            done += written;
        }
        CloseHandle(handle);
#else
        const int handle = ::open(mFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (handle < 0)
            return false;
        std::size_t done = 0;
        while (done < mBytes.size())
        {
            const ssize_t written = ::write(handle, mBytes.data() + done, mBytes.size() - done);
            if (written <= 0)
                break;
            done += static_cast<std::size_t>(written);
        }
        ::close(handle);
#endif
        return done == mBytes.size();
    }

    std::size_t readTail(const std::filesystem::path& file, std::span<char> room)
    {
        std::size_t used = 0;
#ifdef _WIN32
        const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return 0;
        LARGE_INTEGER size{};
        if (GetFileSizeEx(handle, &size))
        {
            LARGE_INTEGER start{};
            start.QuadPart = std::max<LONGLONG>(0, size.QuadPart - static_cast<LONGLONG>(room.size()));
            SetFilePointerEx(handle, start, nullptr, FILE_BEGIN);
            DWORD read = 0;
            while (used < room.size()
                && ReadFile(handle, room.data() + used, static_cast<DWORD>(room.size() - used), &read, nullptr)
                && read > 0)
                used += read;
        }
        CloseHandle(handle);
#else
        const int handle = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
        if (handle < 0)
            return 0;
        const off_t size = ::lseek(handle, 0, SEEK_END);
        if (size >= 0)
        {
            ::lseek(handle, std::max<off_t>(0, size - static_cast<off_t>(room.size())), SEEK_SET);
            ssize_t read = 0;
            while (used < room.size() && (read = ::read(handle, room.data() + used, room.size() - used)) > 0)
                used += static_cast<std::size_t>(read);
        }
        ::close(handle);
#endif
        return used;
    }
}
