#include <components/diagnostics/scope.hpp>

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace Diagnostics
{
    namespace
    {
        constexpr int sNestDepth = 1000;

        std::size_t slotOf(std::string_view name)
        {
            const std::vector<ScopeRecord> scopes = scopeRegistry().scopes();
            for (std::size_t i = 0; i < scopes.size(); ++i)
                if (scopes[i].mName == name)
                    return i;
            return sMaxScopes;
        }

        void spend(int microseconds)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
        }

        int nest(int depth)
        {
            CLOCKWORK_SCOPE("nestedCost");
            return depth <= 1 ? depth : nest(depth - 1);
        }

        TEST(DiagnosticsScope, aSiteRegistersOnce)
        {
            const std::size_t before = scopeRegistry().scopes().size();
            for (int i = 0; i < 100; ++i)
            {
                CLOCKWORK_SCOPE("repeatedScope");
            }
            EXPECT_EQ(scopeRegistry().scopes().size(), before + 1);
        }

        TEST(DiagnosticsScope, nestedScopesAccumulate)
        {
            TimingRow dropped;
            drainScopeTimes(dropped);
            {
                CLOCKWORK_SCOPE("outerScope");
                spend(200);
                {
                    CLOCKWORK_SCOPE("innerScope");
                    spend(200);
                }
            }
            TimingRow row;
            drainScopeTimes(row);
            const std::size_t outer = slotOf("outerScope");
            const std::size_t inner = slotOf("innerScope");
            ASSERT_LT(outer, sMaxScopes);
            ASSERT_LT(inner, sMaxScopes);
            EXPECT_GT(row.mScopes[inner], 0.f);
            EXPECT_GE(row.mScopes[outer], row.mScopes[inner]);

            TimingRow after;
            drainScopeTimes(after);
            EXPECT_EQ(after.mScopes[outer], 0.f);
        }

        TEST(DiagnosticsScope, aSampleHoldsAndNeverSums)
        {
            const std::size_t slot = registerScope("sampledScope", __FILE__, __LINE__);
            ASSERT_LT(slot, sMaxScopes);
            // Two samples in one frame keep the later one.
            setScopeSample(slot, 5'000'000);
            setScopeSample(slot, 7'000'000);
            TimingRow row;
            drainScopeTimes(row);
            EXPECT_FLOAT_EQ(row.mScopes[slot], 7000.f);
            // A frame without a sample repeats the last.
            TimingRow held;
            drainScopeTimes(held);
            EXPECT_FLOAT_EQ(held.mScopes[slot], 7000.f);
            // A source that stops sampling leaves no stale row.
            for (int drain = 0; drain < 8; ++drain)
                drainScopeTimes(held);
            TimingRow cleared;
            drainScopeTimes(cleared);
            EXPECT_EQ(cleared.mScopes[slot], 0.f);
        }

        TEST(DiagnosticsScope, theDumpNamesTheSite)
        {
            const int line = __LINE__ + 2;
            {
                CLOCKWORK_SCOPE("dumpedScope");
            }
            const std::size_t slot = slotOf("dumpedScope");
            ASSERT_LT(slot, sMaxScopes);
            const ScopeRecord scope = scopeRegistry().scopes().at(slot);
            EXPECT_EQ(std::filesystem::path(scope.mFile).filename(), std::filesystem::path(__FILE__).filename());
            EXPECT_EQ(scope.mLine, line);

            const std::string json = scopeRegistry().toJson();
            EXPECT_NE(json.find("\"name\":\"dumpedScope\""), std::string::npos);
            EXPECT_NE(json.find("\"file\":\"" + scope.mFile + "\""), std::string::npos);
            EXPECT_NE(json.find("\"line\":" + std::to_string(line)), std::string::npos);
        }

        TEST(DiagnosticsScope, spansStartAtTheThreadFrame)
        {
            std::array<float, sMaxScopes> begins{};
            std::array<float, sMaxScopes> ends{};
            drainScopeSpans(begins, ends);
            std::thread([] { CLOCKWORK_SCOPE("unmarkedSpan"); }).join();
            std::thread([] {
                markThreadFrame();
                spend(1000);
                {
                    CLOCKWORK_SCOPE("markedSpan");
                    spend(1000);
                }
                CLOCKWORK_SCOPE("markedSpan");
            }).join();
            drainScopeSpans(begins, ends);
            EXPECT_TRUE(std::isnan(begins[slotOf("unmarkedSpan")]));
            const std::size_t marked = slotOf("markedSpan");
            // The earliest begin and the latest end.
            EXPECT_GE(begins[marked], 1000.f);
            EXPECT_GE(ends[marked], begins[marked] + 1000.f);

            addScopeSpan(marked, 5000, 7000);
            addScopeSpan(marked, 2000, 6000);
            drainScopeSpans(begins, ends);
            EXPECT_FLOAT_EQ(begins[marked], 2.f);
            EXPECT_FLOAT_EQ(ends[marked], 7.f);
            drainScopeSpans(begins, ends);
            EXPECT_TRUE(std::isnan(begins[marked]));
        }

        TEST(DiagnosticsScope, theScopeCostStaysLow)
        {
            EXPECT_EQ(nest(sNestDepth), 1);
            const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            EXPECT_EQ(nest(sNestDepth), 1);
            const std::chrono::steady_clock::duration taken = std::chrono::steady_clock::now() - start;

            const double perScope = std::chrono::duration<double, std::nano>(taken).count() / sNestDepth;
            RecordProperty("nanoseconds_per_scope", static_cast<int>(perScope));
            EXPECT_LT(perScope, 1000.0);

            TimingRow row;
            drainScopeTimes(row);
            EXPECT_GT(row.mScopes[slotOf("nestedCost")], 0.f);
        }
    }
}
