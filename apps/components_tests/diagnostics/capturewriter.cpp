#include <components/diagnostics/blackbox.hpp>
#include <components/diagnostics/capturewriter.hpp>
#include <components/testing/util.hpp>

#include <gtest/gtest.h>

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace Diagnostics
{
    namespace
    {
        std::uint32_t little(std::string_view data, std::size_t at, int bytes)
        {
            std::uint32_t value = 0;
            for (int i = bytes - 1; i >= 0; --i)
                value = (value << 8) | static_cast<unsigned char>(data[at + static_cast<std::size_t>(i)]);
            return value;
        }

        // Walks the central directory like a reader.
        std::vector<std::pair<std::string, std::string>> readZip(std::string_view zip)
        {
            std::size_t end = zip.size() - 22;
            while (little(zip, end, 4) != 0x06054b50)
                --end;
            const std::uint32_t entries = little(zip, end + 10, 2);
            std::size_t at = little(zip, end + 16, 4);
            std::vector<std::pair<std::string, std::string>> files;
            for (std::uint32_t i = 0; i < entries; ++i)
            {
                EXPECT_EQ(little(zip, at, 4), 0x02014b50u);
                const std::uint32_t compressedSize = little(zip, at + 20, 4);
                const std::uint32_t size = little(zip, at + 24, 4);
                const std::uint32_t nameLength = little(zip, at + 28, 2);
                const std::uint32_t offset = little(zip, at + 42, 4);
                const std::string name(zip.substr(at + 46, nameLength));

                const std::uint32_t localName = little(zip, offset + 26, 2);
                const std::uint32_t localExtra = little(zip, offset + 28, 2);
                const std::size_t dataAt = offset + 30 + localName + localExtra;

                std::string content(size, '\0');
                z_stream stream{};
                EXPECT_EQ(inflateInit2(&stream, -MAX_WBITS), Z_OK) << name;
                stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zip.data() + dataAt));
                stream.avail_in = compressedSize;
                stream.next_out = reinterpret_cast<Bytef*>(content.data());
                stream.avail_out = size;
                const int result = inflate(&stream, Z_FINISH);
                inflateEnd(&stream);
                EXPECT_EQ(result, Z_STREAM_END) << name;
                files.emplace_back(name, content);
                at += 46 + nameLength + little(zip, at + 30, 2) + little(zip, at + 32, 2);
            }
            return files;
        }

        std::string readFile(const std::filesystem::path& path)
        {
            std::ifstream stream(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        }

        struct DiagnosticsCaptureWriterTest : ::testing::Test
        {
            std::filesystem::path mDirectory;
            bool mKeep = false;

            void SetUp() override
            {
                if (const char* kept = std::getenv("OPENMW_DIAGNOSTICS_CAPTURE_DIR"); kept != nullptr)
                {
                    mDirectory = kept;
                    mKeep = true;
                }
                else
                    mDirectory = TestingOpenMW::currentTestDirPath();
                std::filesystem::create_directories(mDirectory);
            }

            void TearDown() override
            {
                if (!mKeep)
                    std::filesystem::remove_all(mDirectory);
            }

            CaptureStatus waitForCapture(CaptureWriter& writer, const std::string& id)
            {
                for (int i = 0; i < 2000 && !writer.idle(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return writer.status(id);
            }
        };

        Section makeSection(std::string name, std::string letter, Priority priority, const std::string& payload)
        {
            Section section;
            section.mName = std::move(name);
            section.mLetter = std::move(letter);
            section.mPriority = priority;
            section.mEstimate = payload.size();
            section.mEntries.push_back(SectionEntry{ section.mName + ".json", [payload] { return payload; } });
            return section;
        }

        // Bytes that deflate to about their own size.
        std::string noise(std::size_t size, std::uint32_t seed)
        {
            std::string out(size, '\0');
            for (char& c : out)
            {
                seed = seed * 1664525u + 1013904223u;
                c = static_cast<char>(seed >> 24);
            }
            return out;
        }

        TEST_F(DiagnosticsCaptureWriterTest, bundleStartsWithTheManifest)
        {
            Manifest manifest;
            manifest.mId = "a1b2c3";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-17T10:20:30Z";
            manifest.mImage = "images/final.png";
            manifest.mFrame = 600;

            std::vector<Section> sections;
            sections.push_back(makeSection("identity", "A", Priority::P0, R"({"version":"0.52.0"})"));
            sections.push_back(makeSection("config", "B", Priority::P0, R"({"settings":[]})"));
            sections.push_back(makeSection("images", "E", Priority::P1, "not a real image"));

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections), Budget{});
                status = waitForCapture(writer, manifest.mId);
            }

            const std::filesystem::path path(status.mPath);
            ASSERT_TRUE(std::filesystem::exists(path)) << path;
            EXPECT_EQ(path.filename().string(), "clockwork-20260917-102030-a1b2c3.omwcap");
            const std::vector<std::pair<std::string, std::string>> files = readZip(readFile(path));
            ASSERT_EQ(files.size(), 4u);
            EXPECT_EQ(files[0].first, "manifest.json");
            EXPECT_EQ(files[1].first, "identity.json");
            EXPECT_EQ(files[2].first, "config.json");
            EXPECT_EQ(files[3].first, "images.json");
            EXPECT_NE(files[0].second.find(R"("protocol":"omwcap-1")"), std::string::npos);
            EXPECT_NE(files[0].second.find(R"("status":"complete")"), std::string::npos);
            EXPECT_EQ(files[1].second, R"({"version":"0.52.0"})");
            EXPECT_EQ(status.mState, CaptureState::Complete);
        }

        TEST_F(DiagnosticsCaptureWriterTest, readsAnEntryBack)
        {
            Manifest manifest;
            manifest.mId = "read01";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-27T20:00:00Z";
            const std::string table = noise(std::size_t{ 70 } * 1024, 4);
            std::vector<Section> sections;
            sections.push_back(makeSection("identity", "A", Priority::P0, R"({"version":"0.52.0"})"));
            sections.push_back(makeSection("renderer_state", "D", Priority::P1, table));
            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections), Budget{});
                status = waitForCapture(writer, manifest.mId);
            }

            EXPECT_EQ(readCaptureEntry(status.mPath, "identity.json"), R"({"version":"0.52.0"})");
            EXPECT_EQ(readCaptureEntry(status.mPath, "renderer_state.json"), table);
            EXPECT_EQ(readCaptureEntry(status.mPath, "tables/cull.bin"), std::nullopt);
        }

        TEST_F(DiagnosticsCaptureWriterTest, namesTheGuiImageOnlyWhenTaken)
        {
            const auto manifestText = [&](const std::string& id, const std::string& gui) {
                Manifest manifest;
                manifest.mId = id;
                manifest.mKind = "snapshot";
                manifest.mWallTimeUtc = "2026-09-22T19:00:00Z";
                manifest.mImage = "images/final.png";
                manifest.mGuiImage = gui;
                std::vector<Section> sections;
                sections.push_back(makeSection("identity", "A", Priority::P0, "{}"));
                CaptureStatus status;
                {
                    CaptureWriter writer;
                    writer.submit(mDirectory, manifest, std::move(sections), Budget{});
                    status = waitForCapture(writer, id);
                }
                return readZip(readFile(status.mPath))[0].second;
            };
            EXPECT_EQ(manifestText("gui000", "").find("gui_image"), std::string::npos);
            const std::string taken = manifestText("gui001", "images/final_gui.png");
            EXPECT_NE(taken.find(R"("gui_image":"images/final_gui.png")"), std::string::npos) << taken;
        }

        TEST_F(DiagnosticsCaptureWriterTest, capDropsTheLowPrioritiesOnly)
        {
            Manifest manifest;
            manifest.mId = "cap001";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-17T11:00:00Z";

            std::vector<Section> sections;
            sections.push_back(makeSection("identity", "A", Priority::P0, noise(std::size_t{ 400 } * 1024, 1)));
            // The device profile rides in section A.
            sections[0].mEntries.push_back(
                SectionEntry{ "profile.json", [] { return noise(std::size_t{ 90 } * 1024, 2); } });
            sections.push_back(makeSection("images", "E", Priority::P1, noise(std::size_t{ 900 } * 1024, 3)));
            sections.push_back(makeSection("shaders", "F", Priority::P1, noise(std::size_t{ 400 } * 1024, 4)));
            sections.push_back(makeSection("trace", "I", Priority::P2, noise(std::size_t{ 700 } * 1024, 5)));

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections),
                    Budget{ std::size_t{ 1024 } * 1024, std::size_t{ 1024 } * 1024 });
                status = waitForCapture(writer, manifest.mId);
            }

            const std::vector<std::pair<std::string, std::string>> files = readZip(readFile(status.mPath));
            std::vector<std::string> names;
            names.reserve(files.size());
            for (const auto& [name, content] : files)
                names.push_back(name);
            EXPECT_EQ(
                names, (std::vector<std::string>{ "manifest.json", "identity.json", "profile.json", "shaders.json" }));

            const std::string& text = files[0].second;
            EXPECT_NE(text.find(R"("dropped trace: estimate over target")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("dropped images: over the hard cap")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("downsampled":false)"), std::string::npos) << text;
            EXPECT_EQ(status.mDropped, 2);
            EXPECT_EQ(status.mSections, (std::vector<std::string>{ "identity", "shaders" }));
        }

        TEST_F(DiagnosticsCaptureWriterTest, budgetsTheDeflatedBytes)
        {
            Manifest manifest;
            manifest.mId = "cap002";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-27T11:00:00Z";

            // A town's instance table: large, but it deflates well.
            std::string table;
            for (int row = 0; table.size() < std::size_t{ 3 } * 1024 * 1024; ++row)
                table += R"({"instance":)" + std::to_string(row) + R"(,"reasons":["visible","frustum"]},)";
            std::vector<Section> sections;
            sections.push_back(makeSection("renderer_state", "D", Priority::P1, table));

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections),
                    Budget{ std::size_t{ 1024 } * 1024, std::size_t{ 1024 } * 1024 });
                status = waitForCapture(writer, manifest.mId);
            }

            const std::vector<std::pair<std::string, std::string>> files = readZip(readFile(status.mPath));
            ASSERT_EQ(files.size(), 2u);
            EXPECT_EQ(files[1].second, table);
            const std::string& text = files[0].second;
            EXPECT_NE(text.find(R"("measure":"deflated bytes")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("measures":[])"), std::string::npos) << text;
            EXPECT_EQ(status.mDropped, 0);
            EXPECT_LT(status.mBytes, std::size_t{ 1024 } * 1024);
        }

        TEST_F(DiagnosticsCaptureWriterTest, sectionErrorsMakeThePartialStatus)
        {
            Manifest manifest;
            manifest.mId = "err001";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-17T12:00:00Z";

            std::vector<Section> sections;
            sections.push_back(makeSection("identity", "A", Priority::P0, "{}"));
            Section broken = makeSection("situation", "C", Priority::P0, "{}");
            broken.mEntries[0].mSerialize = []() -> std::string { throw std::runtime_error("no world"); };
            sections.push_back(std::move(broken));
            Section absent = makeSection("renderer_state", "D", Priority::P1, "{}");
            absent.mAbsent = "renderer opengl";
            sections.push_back(std::move(absent));

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections), Budget{});
                status = waitForCapture(writer, manifest.mId);
            }

            const std::string manifestText = readZip(readFile(status.mPath))[0].second;
            EXPECT_NE(manifestText.find(R"("status":"partial")"), std::string::npos) << manifestText;
            EXPECT_NE(manifestText.find(R"("situation: no world")"), std::string::npos) << manifestText;
            EXPECT_NE(manifestText.find(R"("state":"absent","reason":"renderer opengl")"), std::string::npos)
                << manifestText;
            EXPECT_EQ(status.mState, CaptureState::Partial);
            EXPECT_EQ(status.mSections, (std::vector<std::string>{ "identity", "situation" }));
        }

        TEST_F(DiagnosticsCaptureWriterTest, theWorkerPreparesAndSerializes)
        {
            Manifest manifest;
            manifest.mId = "wrk001";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-27T19:00:00Z";
            manifest.mImage = "images/final.png";

            const std::thread::id submitter = std::this_thread::get_id();
            std::thread::id serializer;
            std::vector<Section> sections;
            Section images = makeSection("images", "E", Priority::P1, "{}");
            images.mEntries.clear();
            sections.push_back(std::move(images));
            sections.push_back(makeSection("identity", "A", Priority::P0, "{}"));
            sections[1].mEntries[0].mSerialize = [&serializer] {
                serializer = std::this_thread::get_id();
                return std::string("{}");
            };

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections), Budget{},
                    [](Manifest& prepared, std::vector<Section>& built) {
                        prepared.mImage = "images/final.jpg";
                        built[0].mEntries.push_back(
                            SectionEntry{ prepared.mImage, [] { return std::string("jpeg"); } });
                    });
                status = waitForCapture(writer, manifest.mId);
            }

            EXPECT_NE(serializer, std::thread::id());
            EXPECT_NE(serializer, submitter);
            const std::vector<std::pair<std::string, std::string>> files = readZip(readFile(status.mPath));
            ASSERT_EQ(files.size(), 3u);
            EXPECT_EQ(files[1].first, "images/final.jpg");
            EXPECT_EQ(files[1].second, "jpeg");
            EXPECT_NE(files[0].second.find(R"("image":"images/final.jpg")"), std::string::npos) << files[0].second;
        }

        TEST_F(DiagnosticsCaptureWriterTest, aFailedCaptureReadsFailed)
        {
            CaptureWriter writer;
            EXPECT_EQ(writer.status("lost001").mState, CaptureState::Pending);
            writer.fail("lost001");
            EXPECT_EQ(writer.status("lost001").mState, CaptureState::Failed);
        }

        TEST_F(DiagnosticsCaptureWriterTest, timingsReadBackAsTheToolingExpects)
        {
            ScopeRegistry registry;
            registry.add("cull", "apps/openmw/engine.cpp", 20, ScopeThread::Main, ScopeKind::Cpu);
            registry.add("draw", "apps/openmw/engine.cpp", 21, ScopeThread::Record, ScopeKind::Cpu);
            CounterRegistry counters;
            counters.add("WorkQueue");

            std::vector<TimingRow> rows;
            for (std::uint32_t frame = 0; frame < 120; ++frame)
            {
                TimingRow row;
                row.mFrame = frame;
                row.mFrameUs = 8000;
                row.mScopes[0] = 900 + static_cast<float>(frame);
                row.mScopes[1] = 2500;
                row.mCounters[0] = 2;
                rows.push_back(row);
            }

            Manifest manifest;
            manifest.mId = "tim001";
            manifest.mKind = "snapshot";
            manifest.mWallTimeUtc = "2026-09-17T13:00:00Z";
            manifest.mDevice = "llvmpipe";
            manifest.mRows = rows.size();

            Section timings;
            timings.mName = "timings";
            timings.mLetter = "G";
            timings.mPriority = Priority::P0;
            timings.mEntries.push_back(SectionEntry{ "scopes.json", [&] { return registry.toJson(); } });
            timings.mEntries.push_back(SectionEntry{
                "timings.jsonl", [&] { return timingsToJsonl(rows, registry.scopes(), counters.names()); } });

            std::vector<Section> sections;
            sections.push_back(std::move(timings));

            CaptureStatus status;
            {
                CaptureWriter writer;
                writer.submit(mDirectory, manifest, std::move(sections), Budget{});
                status = waitForCapture(writer, manifest.mId);
            }

            const std::vector<std::pair<std::string, std::string>> files = readZip(readFile(status.mPath));
            ASSERT_EQ(files.size(), 3u);
            EXPECT_EQ(files[1].first, "scopes.json");
            EXPECT_EQ(files[2].first, "timings.jsonl");
            EXPECT_NE(files[1].second.find(R"("name":"draw")"), std::string::npos);
            EXPECT_EQ(std::count(files[2].second.begin(), files[2].second.end(), '\n'), 120);
            EXPECT_EQ(status.mRows, 120u);
            EXPECT_NE(files[0].second.find(R"("rows":120)"), std::string::npos) << files[0].second;
        }
    }
}
