#include <components/misc/streamingpolicy.hpp>
#include <components/diagnostics/streaming.hpp>
#include <gtest/gtest.h>

namespace
{
    TEST(StreamingPolicy, PrepOnlyWhenIndividualNodesAreExpected)
    {
        for (int mask = 0; mask < 64; ++mask)
        {
            const bool exterior = mask & 1;
            const bool instances = mask & 2;
            const bool distant = mask & 4;
            const bool cover = mask & 8;
            const bool paging = mask & 16;
            const bool active = mask & 32;
            bool expected = exterior && instances;
            if (paging && active && (distant || cover))
                expected = false;
            EXPECT_EQ(Misc::canPrepareScenery(exterior, instances, distant, cover, paging, active), expected);
        }
        EXPECT_LE(Misc::sceneryPerCell, 24u);
        EXPECT_LT(Misc::scenerySoftLimit, 512u);
    }

    TEST(StreamingPolicy, ObservationsPreserveExclusiveTiming)
    {
        Diagnostics::Totals row;
        row.add(14., 0., 1., 15.);
        row.add(10., 0., 20., 30.);
        EXPECT_EQ(row.calls, 2u);
        EXPECT_EQ(row.total, 24.);
        EXPECT_EQ(row.maximum, 14.);
        EXPECT_EQ(row.self, 0.);
        EXPECT_EQ(row.first, 1.);
        EXPECT_EQ(row.last, 30.);
    }
}
