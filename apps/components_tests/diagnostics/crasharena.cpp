#include "../allocations.hpp"

#include <components/crashcatcher/crashcatcher.hpp>
#include <components/diagnostics/blackbox.hpp>
#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/diagnostics/messagelog.hpp>
#include <components/testing/util.hpp>

#include <zlib.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

#ifdef __linux__
#include <csignal>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Diagnostics
{
    namespace
    {
        std::uint32_t readLittle(const std::string& bytes, std::size_t at, int size)
        {
            std::uint32_t value = 0;
            for (int i = 0; i < size; ++i)
                value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + i])) << (8 * i);
            return value;
        }

        /// Entries of a stored zip whose checksums hold.
        std::map<std::string, std::string> readStoredZip(const std::filesystem::path& file)
        {
            std::ifstream stream(file, std::ios::binary);
            const std::string bytes{ std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
            std::map<std::string, std::string> entries;
            if (bytes.size() < 22)
                return entries;
            const std::size_t end = bytes.size() - 22;
            EXPECT_EQ(readLittle(bytes, end, 4), 0x06054b50u);
            const std::uint32_t count = readLittle(bytes, end + 10, 2);
            std::size_t at = readLittle(bytes, end + 16, 4);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                EXPECT_EQ(readLittle(bytes, at, 4), 0x02014b50u);
                EXPECT_EQ(readLittle(bytes, at + 10, 2), 0u);
                const std::uint32_t crc = readLittle(bytes, at + 16, 4);
                const std::uint32_t size = readLittle(bytes, at + 24, 4);
                const std::uint32_t nameSize = readLittle(bytes, at + 28, 2);
                const std::uint32_t local = readLittle(bytes, at + 42, 4);
                std::string name = bytes.substr(at + 46, nameSize);
                EXPECT_EQ(readLittle(bytes, local + 14, 4), crc) << name;
                const std::size_t data = local + 30 + readLittle(bytes, local + 26, 2);
                std::string content = bytes.substr(data, size);
                EXPECT_EQ(crc32(0, reinterpret_cast<const Bytef*>(content.data()), static_cast<uInt>(size)), crc)
                    << name;
                entries.emplace(std::move(name), std::move(content));
                at += 46 + nameSize;
            }
            return entries;
        }

        TEST(DiagnosticsCrashArena, writesAStoredZipOfItsEntries)
        {
            CrashArena arena;
            const std::size_t json = arena.reserve("manifest.json", 64, ' ');
            const std::size_t rows
                = arena.reserve("blackbox/rows.bin", sizeof(RawHeader) + 4 * sizeof(TimingRow), '\0');
            const std::size_t text = arena.reserve("logs/fault.txt", 16, '\n');
            const std::filesystem::path file = TestingOpenMW::outputFilePath("arena.omwcap");
            arena.layout(file);

            BlackBox blackBox;
            for (std::uint32_t frame = 1; frame <= 6; ++frame)
            {
                TimingRow row;
                row.mFrame = frame;
                blackBox.push(row);
            }
            arena.set(json, R"({"kind":"crash"})");
            arena.fill(rows, [&](std::span<char> room) { return blackBox.copyRows(room); });
            arena.set(text, "a fault text longer than room");
            ASSERT_TRUE(arena.writeCrash("test"));

            const std::map<std::string, std::string> entries = readStoredZip(file);
            ASSERT_EQ(entries.size(), 3u);
            EXPECT_EQ(entries.at("manifest.json"), std::string(R"({"kind":"crash"})") + std::string(48, ' '));
            EXPECT_EQ(entries.at("logs/fault.txt"), "a fault text lon");

            const std::string& raw = entries.at("blackbox/rows.bin");
            RawHeader header;
            std::memcpy(&header, raw.data(), sizeof(header));
            EXPECT_EQ(std::string(header.mMagic.data(), 4), "OMWR");
            EXPECT_EQ(header.mRecordBytes, sizeof(TimingRow));
            ASSERT_EQ(header.mRecords, 4u);
            EXPECT_EQ(header.mTotal, 6u);
            TimingRow oldest;
            std::memcpy(&oldest, raw.data() + sizeof(RawHeader), sizeof(oldest));
            EXPECT_EQ(oldest.mFrame, 3u);
        }

        TEST(DiagnosticsCrashArena, fillsAndWritesWithoutAllocating)
        {
            CrashArena arena;
            const std::size_t manifest = arena.reserve("manifest.json", 1024, ' ');
            const std::size_t rows = arena.reserve("rows.bin", std::size_t{ 64 } * 1024, '\0');
            const std::size_t events = arena.reserve("events.bin", std::size_t{ 64 } * 1024, '\0');
            const std::size_t counts = arena.reserve("counts.bin", std::size_t{ 64 } * 1024, '\0');
            const std::size_t recent = arena.reserve("messages.bin", std::size_t{ 128 } * 1024, '\0');
            const std::size_t log = arena.reserve("openmw.log", 1024, '\n');
            const std::filesystem::path file = TestingOpenMW::outputFilePath("quiet.omwcap");
            arena.layout(file);
            const std::filesystem::path logFile = TestingOpenMW::outputFilePath("quiet.log");
            const std::string logText = "first line\nlast line\n";
            std::ofstream(logFile, std::ios::binary) << logText;

            BlackBox blackBox;
            blackBox.push(TimingRow{});
            blackBox.event(1, 2.0, "cell", "Balmora");
            MessageLog messages;
            messages.add(1, "VUID-one", "a validation message");
            const std::atomic<unsigned> frame{ 7 };
            arena.setManifest(manifest, R"({"kind":"crash")", frame);
            arena.setLogTail(log, logFile);

            const std::size_t before = TestingOpenMW::allocationCount();
            arena.fill(rows, [&](std::span<char> room) { return blackBox.copyRows(room); });
            arena.fill(events, [&](std::span<char> room) { return blackBox.copyEvents(room); });
            arena.fill(counts, [&](std::span<char> room) { return messages.copyCounts(room); });
            arena.fill(recent, [&](std::span<char> room) { return messages.copyRecent(room); });
            const bool written = arena.writeCrash("device lost");
            EXPECT_EQ(TestingOpenMW::allocationCount(), before);
            ASSERT_TRUE(written);

            const std::map<std::string, std::string> entries = readStoredZip(file);
            EXPECT_EQ(entries.at("openmw.log").substr(0, logText.size()), logText);
            const std::string& manifestText = entries.at("manifest.json");
            EXPECT_TRUE(manifestText.starts_with(R"({"kind":"crash","reason":"device lost","frame":7,)"))
                << manifestText;
        }

        TEST(DiagnosticsCrashArena, aRawCopyReadsAsAClosedCapture)
        {
            CrashArena arena;
            const std::size_t manifest = arena.reserve("manifest.json", 1024, ' ');
            const std::filesystem::path file = TestingOpenMW::outputFilePath("copy.omwcap");
            arena.layout(file);
            const std::atomic<unsigned> frame{ 5 };
            arena.setManifest(manifest, R"({"kind":"crash")", frame);
            // The Windows monitor copies the bytes as they stand.
            const auto copy = [&] {
                std::ofstream(file, std::ios::binary)
                    .write(arena.bytes().data(), static_cast<std::streamsize>(arena.bytes().size()));
                return readStoredZip(file).at("manifest.json");
            };
            EXPECT_TRUE(copy().starts_with(R"({"kind":"crash","reason":"not closed","frame":5,)")) << copy();
            arena.arm();
            CrashArena::closeArmed("exception 0xc0000005");
            EXPECT_TRUE(copy().starts_with(R"({"kind":"crash","reason":"exception 0xc0000005",)")) << copy();
        }

#ifdef __linux__
        TEST(DiagnosticsCrashArena, aFatalSignalWritesTheArmedArena)
        {
            const std::filesystem::path file = TestingOpenMW::outputFilePath("signal.omwcap");
            std::filesystem::remove(file);
            CrashArena arena;
            const std::size_t manifest = arena.reserve("manifest.json", 1024, ' ');
            const std::size_t inFlight
                = arena.reserve("logs/inflight.bin", sizeof(RawHeader) + sInFlightThreads * sizeof(RawInFlight), '\0');
            arena.layout(file);
            const std::atomic<unsigned> frame{ 3 };
            arena.setManifest(manifest, R"({"kind":"crash")", frame);
            arena.setInFlight(inFlight);
            arena.arm();

            const pid_t child = fork();
            ASSERT_NE(child, -1);
            if (child == 0)
            {
                // No core file for a crash the test asks for.
                prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
                crashCaptureInstall();
                nameThread("record");
                const InFlightCall call(DriverCall::Pipeline, "objects bindless shadow2", 0x1234, 0x5678);
                raise(SIGSEGV);
                _exit(0);
            }
            int status = 0;
            ASSERT_EQ(waitpid(child, &status, 0), child);
            EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV) << status;
            const std::map<std::string, std::string> entries = readStoredZip(file);
            ASSERT_EQ(entries.count("manifest.json"), 1u);
            EXPECT_TRUE(
                entries.at("manifest.json").starts_with(R"({"kind":"crash","reason":"signal 11 Segmentation fault)"))
                << entries.at("manifest.json");
            // The crash names the thread's open call.
            ASSERT_EQ(entries.count("logs/inflight.bin"), 1u);
            const std::string& calls = entries.at("logs/inflight.bin");
            RawHeader header;
            std::memcpy(&header, calls.data(), sizeof(header));
            bool found = false;
            for (std::uint32_t index = 0; index < header.mRecords; ++index)
            {
                RawInFlight record;
                std::memcpy(&record, calls.data() + sizeof(header) + index * sizeof(record), sizeof(record));
                if (std::string_view(record.mThread.data()) != "record")
                    continue;
                found = true;
                EXPECT_EQ(record.mCall, static_cast<std::uint32_t>(DriverCall::Pipeline));
                EXPECT_EQ(std::string_view(record.mDetail.data()), "objects bindless shadow2");
                EXPECT_EQ(record.mValues[0], 0x1234u);
                EXPECT_EQ(record.mValues[1], 0x5678u);
            }
            EXPECT_TRUE(found);
        }
#endif

        TEST(DiagnosticsCrashArena, readsTheLastBytesOfAFile)
        {
            const std::filesystem::path file = TestingOpenMW::outputFilePath("tail.txt");
            std::ofstream(file) << "0123456789";
            std::string room(4, '\0');
            ASSERT_EQ(readTail(file, room), 4u);
            EXPECT_EQ(room, "6789");
            EXPECT_EQ(readTail(file.string() + ".missing", room), 0u);
        }
    }
}
