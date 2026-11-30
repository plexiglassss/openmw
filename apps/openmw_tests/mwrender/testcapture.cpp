#include <apps/openmw/mwrender/capture.hpp>

#include <components/fx/technique.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/settings/values.hpp>
#include <components/testing/util.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace MWRender
{
    namespace
    {
        CaptureOptions atFrame(unsigned frame)
        {
            CaptureOptions options;
            options.mFrame = frame;
            return options;
        }

        /// A census key's count, or -1 without the key.
        double censusCount(const std::string& census, const std::string& key)
        {
            const std::string prefix = "\"" + key + "\":{\"count\":";
            const std::size_t at = census.find(prefix);
            if (at == std::string::npos)
                return -1;
            return std::strtod(census.c_str() + at + prefix.size(), nullptr);
        }

        TEST(CaptureScheduleTest, snapshotFiresOnItsFrameOnce)
        {
            CaptureSchedule schedule;
            schedule.snapshot("a1", atFrame(600));

            EXPECT_FALSE(schedule.due(599, 0).has_value());
            const std::optional<CaptureSchedule::Due> due = schedule.due(600, 0);
            ASSERT_TRUE(due.has_value());
            EXPECT_EQ(due->mId, "a1");
            EXPECT_EQ(due->mKind, CaptureKind::Snapshot);
            EXPECT_FALSE(schedule.due(601, 0).has_value());
        }

        TEST(CaptureScheduleTest, snapshotWithoutAFrameFiresOnTheNextOne)
        {
            CaptureSchedule schedule;
            schedule.snapshot("a2", CaptureOptions{});
            ASSERT_TRUE(schedule.due(17, 0).has_value());
            EXPECT_FALSE(schedule.due(18, 0).has_value());
        }

        TEST(CaptureScheduleTest, traceEndsWithASnapshotAfterItsSeconds)
        {
            CaptureSchedule schedule;
            schedule.trace("t1", 10, atFrame(100));

            EXPECT_FALSE(schedule.due(99, 0).has_value());
            EXPECT_FALSE(schedule.recording());

            EXPECT_FALSE(schedule.due(100, 0).has_value());
            EXPECT_TRUE(schedule.recording());

            for (unsigned frame = 101; frame < 700; ++frame)
            {
                const double now = (frame - 100) / 60.0;
                if (now >= 10)
                    break;
                EXPECT_FALSE(schedule.due(frame, now).has_value()) << frame;
                EXPECT_TRUE(schedule.recording());
            }

            const std::optional<CaptureSchedule::Due> due = schedule.due(701, 10);
            ASSERT_TRUE(due.has_value());
            EXPECT_EQ(due->mId, "t1");
            EXPECT_EQ(due->mKind, CaptureKind::Trace);
            EXPECT_FALSE(schedule.recording());
            EXPECT_FALSE(schedule.due(702, 20).has_value());
        }

        /// The time at which a trace of this length ends.
        double traceEnd(double seconds)
        {
            CaptureSchedule schedule;
            schedule.trace("t", seconds, CaptureOptions{});
            schedule.due(0, 0);
            for (int second = 1; second < 100000; ++second)
                if (schedule.due(1, second).has_value())
                    return second;
            return -1;
        }

        TEST(CaptureScheduleTest, boundsTheTraceLength)
        {
            const double fallback = Settings::diagnostics().mTraceSeconds;
            EXPECT_EQ(traceEnd(std::numeric_limits<double>::quiet_NaN()), fallback);
            EXPECT_EQ(traceEnd(std::numeric_limits<double>::infinity()), fallback);
            EXPECT_EQ(traceEnd(-5), fallback);
            EXPECT_EQ(traceEnd(2000000000), 600);
            EXPECT_EQ(traceEnd(90), 90);
        }

        TEST(CaptureScheduleTest, dropNamesWhatItHeld)
        {
            CaptureSchedule schedule;
            schedule.trace("t1", 60, CaptureOptions{});
            schedule.snapshot("s1", atFrame(900));
            schedule.due(0, 0);
            EXPECT_TRUE(schedule.recording());
            EXPECT_EQ(schedule.drop(), (std::vector<std::string>{ "t1", "s1" }));
            EXPECT_FALSE(schedule.recording());
            EXPECT_FALSE(schedule.due(900, 100).has_value());
        }

        TEST(CaptureScheduleTest, aSecondTraceKeyStopsTheRunningOne)
        {
            CaptureSchedule schedule;
            EXPECT_FALSE(schedule.stopTrace());

            schedule.trace("t2", 30, CaptureOptions{});
            EXPECT_FALSE(schedule.due(1, 0).has_value());
            EXPECT_TRUE(schedule.recording());

            EXPECT_FALSE(schedule.due(2, 1).has_value());
            EXPECT_TRUE(schedule.stopTrace());

            const std::optional<CaptureSchedule::Due> due = schedule.due(3, 1.1);
            ASSERT_TRUE(due.has_value());
            EXPECT_EQ(due->mId, "t2");
            EXPECT_FALSE(schedule.recording());
        }

        TEST(CaptureScheduleTest, aSnapshotStillFiresWhileATraceRuns)
        {
            CaptureSchedule schedule;
            schedule.trace("t3", 10, CaptureOptions{});
            EXPECT_FALSE(schedule.due(1, 0).has_value());

            schedule.snapshot("s3", CaptureOptions{});
            const std::optional<CaptureSchedule::Due> due = schedule.due(2, 1);
            ASSERT_TRUE(due.has_value());
            EXPECT_EQ(due->mId, "s3");
            EXPECT_TRUE(schedule.recording());
        }

        TEST(CaptureScheduleTest, aTraceRequestedDuringATraceWaitsForIt)
        {
            CaptureSchedule schedule;
            schedule.trace("t4", 10, CaptureOptions{});
            schedule.trace("t5", 10, CaptureOptions{});
            schedule.snapshot("s4", CaptureOptions{});
            EXPECT_FALSE(schedule.due(1, 0).has_value());
            EXPECT_TRUE(schedule.recording());

            const std::optional<CaptureSchedule::Due> snapshot = schedule.due(2, 1);
            ASSERT_TRUE(snapshot.has_value());
            EXPECT_EQ(snapshot->mId, "s4");
            EXPECT_FALSE(schedule.due(3, 2).has_value());

            const std::optional<CaptureSchedule::Due> first = schedule.due(4, 10);
            ASSERT_TRUE(first.has_value());
            EXPECT_EQ(first->mId, "t4");
            EXPECT_FALSE(schedule.due(5, 11).has_value());
            EXPECT_TRUE(schedule.recording());

            const std::optional<CaptureSchedule::Due> second = schedule.due(6, 21);
            ASSERT_TRUE(second.has_value());
            EXPECT_EQ(second->mId, "t5");
            EXPECT_EQ(second->mKind, CaptureKind::Trace);
            EXPECT_FALSE(schedule.recording());
        }

        TEST(CaptureScheduleTest, aLoneTraceWaitsBehindTheRunningOne)
        {
            CaptureSchedule schedule;
            schedule.trace("t6", 10, CaptureOptions{});
            EXPECT_FALSE(schedule.due(1, 0).has_value());

            schedule.trace("t7", 10, CaptureOptions{});
            EXPECT_FALSE(schedule.due(2, 1).has_value());
            EXPECT_FALSE(schedule.due(3, 2).has_value());

            const std::optional<CaptureSchedule::Due> first = schedule.due(4, 10);
            ASSERT_TRUE(first.has_value());
            EXPECT_EQ(first->mId, "t6");
            EXPECT_FALSE(schedule.due(5, 11).has_value());
            const std::optional<CaptureSchedule::Due> second = schedule.due(6, 21);
            ASSERT_TRUE(second.has_value());
            EXPECT_EQ(second->mId, "t7");
        }

        TEST(CaptureScheduleTest, aCaptureWaitsForAShownFrame)
        {
            CaptureSchedule schedule;
            schedule.snapshot("s5", CaptureOptions{});
            EXPECT_FALSE(schedule.due(1, 0, false).has_value());
            const std::optional<CaptureSchedule::Due> snapshot = schedule.due(2, 0, true);
            ASSERT_TRUE(snapshot.has_value());
            EXPECT_EQ(snapshot->mId, "s5");

            schedule.trace("t8", 1, CaptureOptions{});
            EXPECT_FALSE(schedule.due(3, 1, true).has_value());
            EXPECT_TRUE(schedule.recording());
            EXPECT_FALSE(schedule.due(4, 5, false).has_value());
            EXPECT_TRUE(schedule.recording());
            const std::optional<CaptureSchedule::Due> trace = schedule.due(5, 6, true);
            ASSERT_TRUE(trace.has_value());
            EXPECT_EQ(trace->mId, "t8");
        }

        TEST(CaptureDumpTest, aScriptNamesOneDirectoryUnderTheBase)
        {
            const std::filesystem::path base("captures");
            const std::array<std::string_view, 12> refused{ "/tmp/x", "../x", "..", ".", "", "a/b", "a\\b", "C:/x",
                "C:x", "\\\\server\\share\\x", "//server/share/x", std::string_view("a\0b", 3) };
            for (const std::string_view name : refused)
                EXPECT_FALSE(scriptDumpDirectory(base, name).has_value()) << name;
            EXPECT_EQ(scriptDumpDirectory(base, "clip"), base / "clip");
            EXPECT_EQ(scriptDumpDirectory(base, "clip.1"), base / "clip.1");
        }

        TEST(CaptureDumpTest, aScriptDumpEndsWithinTheMaximum)
        {
            EXPECT_EQ(scriptDumpSeconds(0), sMaxScriptDumpSeconds);
            EXPECT_EQ(scriptDumpSeconds(12.5), 12.5);
            EXPECT_EQ(scriptDumpSeconds(sMaxScriptDumpSeconds), sMaxScriptDumpSeconds);
            EXPECT_EQ(scriptDumpSeconds(1e9), sMaxScriptDumpSeconds);
            EXPECT_EQ(scriptDumpSeconds(std::numeric_limits<double>::infinity()), sMaxScriptDumpSeconds);
        }

        TEST(CaptureShaderTest, identifiesLoadedSource)
        {
            const std::string source
                = "shared { float amount = 1.0; }\n"
                  "fragment first {}\nfragment second {}\n"
                  "technique { version = \"2.2\"; passes = second, first; }\n";
            std::string windows;
            for (const char c : source)
            {
                if (c == '\n')
                    windows += '\r';
                windows += c;
            }
            std::string edited = source;
            edited.replace(edited.find("1.0"), 3, "2.0");
            std::string unversioned = source;
            unversioned.erase(unversioned.find("version ="), std::string_view("version = \"2.2\";").size());
            std::vector<std::string> hashes;
            for (const auto& content : { source, source, windows, edited, unversioned })
            {
                TestingOpenMW::VFSTestFile file(content);
                const auto vfs = TestingOpenMW::createTestVFS({ { Fx::Technique::makeFileName("same"), &file } });
                Resource::ImageManager images(vfs.get(), 0);
                Fx::Technique technique(*vfs, images, Fx::Technique::makeFileName("same"), "same", 1, 1, true, true);
                ASSERT_TRUE(technique.compile());
                const std::string hash = technique.getSourceHash();
                EXPECT_EQ(hash.size(), 50u);
                EXPECT_TRUE(hash.starts_with("murmur3-128-4k-lf:"));
                const std::string json = postShaderJson(technique);
                const bool versioned = content != unversioned;
                EXPECT_EQ(json,
                    "{\"name\":\"same\",\"path\":\"shaders/same.omwfx\","
                        + std::string(versioned ? "\"version\":\"2.2\"," : "") + "\"source_hash\":\"" + hash
                        + "\",\"passes\":[\"second\",\"first\"]}");
                hashes.push_back(hash);
            }
            EXPECT_EQ(hashes[0], hashes[1]);
            EXPECT_EQ(hashes[0], hashes[2]);
            EXPECT_NE(hashes[0], hashes[3]);
            EXPECT_NE(hashes[0], hashes[4]);
        }

        TEST(CaptureCensusTest, recordsProcessMemory)
        {
#if !defined(_WIN32) && !defined(__linux__)
            GTEST_SKIP() << "No process memory reader here";
#endif
            const std::string census = censusJson(nullptr, nullptr);
            EXPECT_GT(censusCount(census, "process_working_set_bytes"), 0) << census;
            EXPECT_GT(censusCount(census, "process_private_bytes"), 0) << census;
        }

        TEST(CaptureScheduleTest, theNoteRidesWithTheRequest)
        {
            CaptureSchedule schedule;
            CaptureOptions options;
            options.mNote = "narsis stall";
            schedule.snapshot("n1", options);

            const std::optional<CaptureSchedule::Due> due = schedule.due(1, 0);
            ASSERT_TRUE(due.has_value());
            EXPECT_EQ(due->mOptions.mNote, "narsis stall");
        }
    }
}
