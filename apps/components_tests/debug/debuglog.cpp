#include <components/debug/debuglog.hpp>

#include <gtest/gtest.h>

#include <iostream>
#include <sstream>

namespace
{
    TEST(DebugLog, keepsTheNumberBaseWithinItsLine)
    {
        std::ostringstream out;
        std::streambuf* const console = std::cout.rdbuf(out.rdbuf());
        const Debug::Level level = Log::sMinDebugLevel;
        const bool writeLevel = Log::sWriteLevel;
        Log::sMinDebugLevel = Debug::Info;
        Log::sWriteLevel = false;
        Log(Debug::Info) << "event 0x" << std::hex << 1543;
        Log(Debug::Info) << 8590;
        Log::sMinDebugLevel = level;
        Log::sWriteLevel = writeLevel;
        std::cout.rdbuf(console);
        std::cout << std::dec;
        EXPECT_EQ(out.str(), "event 0x607\n8590\n");
    }
}
