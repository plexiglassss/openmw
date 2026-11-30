#include "messagelog.hpp"

#include "crasharena.hpp"
#include "json.hpp"

#include <algorithm>

namespace Diagnostics
{
    bool MessageLog::add(std::int32_t number, std::string_view id, std::string_view text)
    {
        const std::lock_guard lock(mMutex);
        DebugMessage& latest = mRecent[mTotal % sRecentMessages];
        latest.mId = id;
        latest.mText = text;
        latest.mNumber = number;
        latest.mCount = ++mTotal;

        const auto found = std::find_if(mCounts.begin(), mCounts.end(),
            [&](const DebugMessage& message) { return message.mNumber == number && message.mId == id; });
        if (found != mCounts.end())
        {
            ++found->mCount;
            return false;
        }
        if (mCounts.size() < sMessageIds)
            mCounts.push_back(DebugMessage{ std::string(id), std::string(text), number, 1 });
        else
            ++mUntracked;
        return true;
    }

    std::vector<DebugMessage> MessageLog::counts() const
    {
        const std::lock_guard lock(mMutex);
        return mCounts;
    }

    std::vector<DebugMessage> MessageLog::recent() const
    {
        const std::lock_guard lock(mMutex);
        const std::uint32_t kept = std::min<std::uint32_t>(mTotal, sRecentMessages);
        std::vector<DebugMessage> result;
        result.reserve(kept);
        for (std::uint32_t sequence = mTotal - kept; sequence < mTotal; ++sequence)
            result.push_back(mRecent[sequence % sRecentMessages]);
        return result;
    }

    std::string MessageLog::toJson() const
    {
        const std::vector<DebugMessage> ids = counts();
        const std::vector<DebugMessage> latest = recent();
        Json json;
        json.beginObject();
        {
            const std::lock_guard lock(mMutex);
            json.key("total").value(static_cast<double>(mTotal));
            json.key("untracked").value(static_cast<double>(mUntracked));
        }
        json.key("ids").beginArray();
        for (const DebugMessage& message : ids)
        {
            json.beginObject();
            json.pair("id", message.mId);
            json.key("number").value(static_cast<double>(message.mNumber));
            json.key("count").value(static_cast<double>(message.mCount));
            json.pair("text", message.mText);
            json.endObject();
        }
        json.endArray();
        json.key("recent").beginArray();
        for (const DebugMessage& message : latest)
        {
            json.beginObject();
            json.key("sequence").value(static_cast<double>(message.mCount));
            json.pair("id", message.mId);
            json.key("number").value(static_cast<double>(message.mNumber));
            json.pair("text", message.mText);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::size_t MessageLog::copyCounts(std::span<char> room) const
    {
        const std::lock_guard lock(mMutex);
        return writeRaw<RawCount>(room, mCounts.size(), mTotal, [&](std::size_t index, RawCount& record) {
            record.mNumber = mCounts[index].mNumber;
            record.mCount = mCounts[index].mCount;
            copyText(record.mId, mCounts[index].mId);
        });
    }

    std::size_t MessageLog::copyRecent(std::span<char> room) const
    {
        const std::lock_guard lock(mMutex);
        const std::uint32_t kept = std::min<std::uint32_t>(mTotal, sRecentMessages);
        return writeRaw<RawMessage>(room, kept, mTotal, [&](std::size_t index, RawMessage& record) {
            const DebugMessage& message = mRecent[(mTotal - kept + index) % sRecentMessages];
            record.mNumber = message.mNumber;
            record.mSequence = message.mCount;
            copyText(record.mId, message.mId);
            copyText(record.mText, message.mText);
        });
    }
}
