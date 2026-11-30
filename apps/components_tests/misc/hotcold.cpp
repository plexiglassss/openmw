#include <components/misc/hotcold.hpp>

#include <gtest/gtest.h>

namespace
{
    OPENMW_HOT int hotAdd(int a, int b)
    {
        return a + b;
    }

    OPENMW_COLD int coldAdd(int a, int b)
    {
        return a + b;
    }

    TEST(MiscHotCold, markedFunctionsStillRun)
    {
        EXPECT_EQ(hotAdd(2, 3), 5);
        EXPECT_EQ(coldAdd(2, 3), 5);
    }
}
