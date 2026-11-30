#include <components/diagnostics/messagelog.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace Diagnostics
{
    namespace
    {
        TEST(DiagnosticsMessageLog, countsByIdAndKeepsTheLatest)
        {
            MessageLog log;
            EXPECT_TRUE(log.add(0, "Loader Message", "first loader"));
            EXPECT_TRUE(log.add(0, "Driver Message", "same number, other id"));
            for (int i = 0; i < 40; ++i)
                EXPECT_EQ(log.add(7, "VUID-seven", "seven " + std::to_string(i)), i == 0);

            const std::vector<DebugMessage> counts = log.counts();
            ASSERT_EQ(counts.size(), 3u);
            EXPECT_EQ(counts[0].mCount, 1u);
            EXPECT_EQ(counts[1].mId, "Driver Message");
            EXPECT_EQ(counts[2].mCount, 40u);
            EXPECT_EQ(counts[2].mText, "seven 0");

            const std::vector<DebugMessage> recent = log.recent();
            ASSERT_EQ(recent.size(), sRecentMessages);
            EXPECT_EQ(recent.front().mCount, 42u - sRecentMessages + 1);
            EXPECT_EQ(recent.back().mCount, 42u);
            EXPECT_EQ(recent.back().mText, "seven 39");
        }

        TEST(DiagnosticsMessageLog, countsIdsPastTheTableAsUntracked)
        {
            MessageLog log;
            for (std::int32_t number = 0; number <= static_cast<std::int32_t>(sMessageIds); ++number)
                EXPECT_TRUE(log.add(number, "id", "text"));
            EXPECT_EQ(log.counts().size(), sMessageIds);
            EXPECT_NE(log.toJson().find("\"untracked\":1"), std::string::npos);
        }
    }
}
