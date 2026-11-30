#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_MESSAGELOG_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_MESSAGELOG_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics
{
    /// One message id with its first text and repeat count.
    struct DebugMessage
    {
        std::string mId;
        std::string mText;
        std::int32_t mNumber = 0;
        std::uint32_t mCount = 0;
    };

    /// One id's count as a crash capture stores it.
    struct RawCount
    {
        std::int32_t mNumber = 0;
        std::uint32_t mCount = 0;
        std::array<char, 120> mId{};
    };

    /// One recent message as a crash capture stores it.
    struct RawMessage
    {
        std::int32_t mNumber = 0;
        std::uint32_t mSequence = 0;
        std::array<char, 120> mId{};
        std::array<char, 1920> mText{};
    };

    inline constexpr std::size_t sMessageIds = 256;
    inline constexpr std::size_t sRecentMessages = 32;

    /// Counts messenger messages by id and keeps the latest.
    class MessageLog
    {
    public:
        /// @return False for an id already counted.
        bool add(std::int32_t number, std::string_view id, std::string_view text);

        std::vector<DebugMessage> counts() const;

        /// The latest messages, oldest first; mCount holds the sequence.
        std::vector<DebugMessage> recent() const;

        std::string toJson() const;

        /// Raw counts by id; allocates nothing.
        std::size_t copyCounts(std::span<char> room) const;

        /// Raw recent messages, oldest first; allocates nothing.
        std::size_t copyRecent(std::span<char> room) const;

    private:
        mutable std::mutex mMutex;
        std::vector<DebugMessage> mCounts;
        /// Messages whose id found no room in the counts.
        std::uint32_t mUntracked = 0;
        std::array<DebugMessage, sRecentMessages> mRecent;
        std::uint32_t mTotal = 0;
    };
}

#endif
