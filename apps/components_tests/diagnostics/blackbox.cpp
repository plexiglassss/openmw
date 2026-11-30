#include <components/diagnostics/blackbox.hpp>

#include <gtest/gtest.h>

namespace Diagnostics
{
    namespace
    {
        TEST(DiagnosticsBlackBox, ringOverwritesTheOldestRow)
        {
            BlackBox blackBox;
            for (std::uint32_t frame = 0; frame < sRowCapacity + 10; ++frame)
            {
                TimingRow row;
                row.mFrame = frame;
                blackBox.push(row);
            }
            const BlackBoxContents contents = blackBox.snapshot();
            ASSERT_EQ(contents.mRows.size(), sRowCapacity);
            EXPECT_EQ(contents.mRows.front().mFrame, 10u);
            EXPECT_EQ(contents.mRows.back().mFrame, sRowCapacity + 9);
        }

        TEST(DiagnosticsBlackBox, scopeMedianReadsTheNewestTimedRows)
        {
            BlackBox blackBox;
            EXPECT_EQ(blackBox.scopeMedian(1, 10), std::nullopt);
            // Rows at 900, then five fast rows, then five untimed.
            for (std::uint32_t frame = 0; frame < sRowCapacity + 5; ++frame)
            {
                TimingRow row;
                row.mFrame = frame;
                if (frame < sRowCapacity - 5)
                    row.mScopes[1] = 900;
                else if (frame < sRowCapacity)
                    row.mScopes[1] = static_cast<float>(frame + 6 - sRowCapacity) * 10;
                blackBox.push(row);
            }
            EXPECT_EQ(blackBox.scopeMedian(1, 10), 30.f);
            EXPECT_EQ(blackBox.scopeMedian(1, 4), std::nullopt);
            EXPECT_EQ(blackBox.scopeMedian(1, 2 * sRowCapacity), 900.f);
            EXPECT_EQ(blackBox.scopeMedian(0, 10), std::nullopt);
            EXPECT_EQ(blackBox.scopeMedian(sMaxScopes, 10), std::nullopt);
        }

        TEST(DiagnosticsBlackBox, ringOverwritesTheOldestEvent)
        {
            BlackBox blackBox;
            for (std::uint32_t i = 0; i < sEventCapacity + 5; ++i)
                blackBox.event(i, 0, "cell", "Balmora");
            const BlackBoxContents contents = blackBox.snapshot();
            ASSERT_EQ(contents.mEvents.size(), sEventCapacity);
            EXPECT_EQ(contents.mEvents.front().mFrame, 5u);
            EXPECT_EQ(blackBox.lastEvents(4).size(), 4u);
        }

        TEST(DiagnosticsBlackBox, eventTextIsCutToTheLimit)
        {
            BlackBox blackBox;
            blackBox.event(1, 0, "note", std::string(400, 'x'));
            EXPECT_EQ(blackBox.snapshot().mEvents.front().mText.size(), sEventTextLimit);
        }

        TEST(DiagnosticsBlackBox, registryKeepsIdsStable)
        {
            ScopeRegistry registry;
            const std::size_t first
                = registry.add("cull", "/tmp/src/apps/openmw/engine.cpp", 12, ScopeThread::Main, ScopeKind::Cpu);
            const std::size_t second
                = registry.add("draw", "components/diagnostics/blackbox.cpp", 20, ScopeThread::Record, ScopeKind::Cpu);
            EXPECT_EQ(first, 0u);
            EXPECT_EQ(second, 1u);
            EXPECT_EQ(registry.add("cull", "elsewhere.cpp", 99, ScopeThread::Gpu, ScopeKind::Gpu), first);
            EXPECT_EQ(registry.scopes().at(0).mFile, "apps/openmw/engine.cpp");
        }

        TEST(DiagnosticsBlackBox, scopesAndRowsSerialize)
        {
            ScopeRegistry registry;
            registry.add("cull", "apps/openmw/engine.cpp", 12, ScopeThread::Main, ScopeKind::Cpu);
            CounterRegistry counters;
            counters.add("WorkQueue");
            TimingRow row;
            row.mFrame = 7;
            row.mFrameUs = 8000;
            row.mScopes[0] = 900;
            row.mCounters[0] = 3;

            EXPECT_EQ(registry.toJson(),
                R"({"scopes":[{"name":"cull","file":"apps/openmw/engine.cpp","line":12,"thread":"main","kind":"cpu"}]})");
            EXPECT_EQ(timingsToJsonl({ row }, registry.scopes(), counters.names()),
                "{\"frame\":7,\"frame_us\":8000,\"scopes\":{\"cull\":900},\"WorkQueue\":3}\n");
        }

        TEST(DiagnosticsBlackBox, traceRowsStartWithThePreRoll)
        {
            BlackBox blackBox;
            for (std::uint32_t frame = 0; frame < sRowCapacity + 100; ++frame)
            {
                TimingRow row;
                row.mFrame = frame;
                blackBox.push(row);
            }
            TraceRows trace;
            trace.start(blackBox.snapshot().mRows);
            TimingRow row;
            row.mFrame = sRowCapacity + 100;
            trace.push(row);
            const std::vector<TimingRow> rows = trace.take();
            ASSERT_EQ(rows.size(), sRowCapacity + 1);
            EXPECT_EQ(trace.preRoll(), sRowCapacity);
            EXPECT_EQ(rows.front().mFrame, 100u);
            EXPECT_EQ(rows.back().mFrame, sRowCapacity + 100);
            EXPECT_TRUE(trace.take().empty());
        }

        TEST(DiagnosticsBlackBox, preRollRowsAreMarked)
        {
            TimingRow first;
            first.mFrame = 1;
            TimingRow second;
            second.mFrame = 2;
            EXPECT_EQ(timingsToJsonl({ first, second }, {}, {}, 1),
                "{\"frame\":1,\"frame_us\":0,\"pre_roll\":true,\"scopes\":{}}\n"
                "{\"frame\":2,\"frame_us\":0,\"scopes\":{}}\n");
        }

        TEST(DiagnosticsBlackBox, frameMedianFollowsTheNewestFrames)
        {
            FrameMedian median;
            EXPECT_EQ(median.median(), 0.f);
            for (std::size_t i = 0; i < sRowCapacity; ++i)
                median.add(i % 2 == 0 ? 10000.f : 4000.f);
            EXPECT_NEAR(median.median(), 4000.f, 4000.f * 0.05f);
            for (std::size_t i = 0; i < sRowCapacity / 4; ++i)
                median.add(20000.f);
            EXPECT_NEAR(median.median(), 10000.f, 10000.f * 0.05f);
            for (std::size_t i = 0; i < sRowCapacity; ++i)
                median.add(20000.f);
            EXPECT_NEAR(median.median(), 20000.f, 20000.f * 0.05f);
        }

        TEST(DiagnosticsBlackBox, aSlowFrameIsAHitch)
        {
            HitchWatch watch;
            // Too few frames for the ratio rule.
            EXPECT_FALSE(watch.add(10000));
            EXPECT_FALSE(watch.add(25000));
            EXPECT_TRUE(watch.add(34000));
            for (int i = 0; i < 100; ++i)
                EXPECT_FALSE(watch.add(10000));
            EXPECT_FALSE(watch.add(19000));
            EXPECT_TRUE(watch.add(25000));
            // A run marks only frames worse than before.
            EXPECT_FALSE(watch.add(24000));
            EXPECT_TRUE(watch.add(30000));
            EXPECT_FALSE(watch.add(10000));
            EXPECT_TRUE(watch.add(24000));
        }

        TEST(DiagnosticsBlackBox, largestExcessNamesTheSlowScope)
        {
            BlackBox blackBox;
            EXPECT_EQ(blackBox.largestExcess(TimingRow{}, 3), std::nullopt);
            for (int i = 0; i < 100; ++i)
            {
                TimingRow row;
                row.mScopes[0] = 6000;
                row.mScopes[1] = 1000;
                blackBox.push(row);
            }
            TimingRow slow;
            slow.mScopes[0] = 7000;
            slow.mScopes[1] = 4000;
            slow.mScopes[2] = 500;
            const auto largest = blackBox.largestExcess(slow, 3);
            ASSERT_TRUE(largest.has_value());
            EXPECT_EQ(largest->first, 1u);
            EXPECT_EQ(largest->second, 3000.f);
            // Wait scopes and scopes at their median stay unnamed.
            ScopeMask waits;
            waits[1] = true;
            EXPECT_EQ(blackBox.largestExcess(slow, 3, waits)->first, 0u);
            waits[0] = true;
            EXPECT_EQ(blackBox.largestExcess(slow, 3, waits)->first, 2u);
            waits[2] = true;
            EXPECT_EQ(blackBox.largestExcess(slow, 3, waits), std::nullopt);
            TimingRow usual;
            usual.mScopes[0] = 6000;
            usual.mScopes[1] = 1000;
            EXPECT_EQ(blackBox.largestExcess(usual, 3), std::nullopt);
        }

        TEST(DiagnosticsBlackBox, traceVerdictCountsHitchesAndNamesTheWorst)
        {
            std::vector<TimingRow> rows(100);
            for (TimingRow& row : rows)
            {
                row.mFrameUs = 10000;
                row.mScopes[0] = 5000;
                row.mScopes[1] = 2000;
            }
            rows[50].mFrameUs = 41000;
            rows[50].mScopes[1] = 30000;
            rows[70].mFrameUs = 25000;
            rows[70].mScopes[0] = 18000;
            const TraceVerdict verdict = traceVerdict(rows, 2);
            EXPECT_EQ(verdict.mHitches, 2u);
            EXPECT_EQ(verdict.mWorstUs, 41000.f);
            EXPECT_EQ(verdict.mWorstScope, 1u);
            std::vector<ScopeRecord> scopes(2);
            scopes[0].mName = "gpu.main";
            scopes[1].mName = "gpu.shadow";
            EXPECT_EQ(verdictLine(verdict, scopes), "2 hitches, worst 41 ms, gpu.shadow");
            EXPECT_EQ(
                verdictLine(traceVerdict({ rows.begin(), rows.begin() + 40 }, 2), scopes), "no hitches, worst 10 ms");
            ScopeMask waits;
            waits[1] = true;
            EXPECT_EQ(verdictLine(traceVerdict(rows, 2, waits), scopes), "2 hitches, worst 41 ms");
            EXPECT_EQ(verdictLine(TraceVerdict{}, scopes), "no hitches, worst 0 ms");
        }
    }
}
