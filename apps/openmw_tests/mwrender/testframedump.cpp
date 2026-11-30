#include <apps/openmw/mwrender/clockwork/frame/framedump.hpp>

#include <gtest/gtest.h>

#include <osg/Image>
#include <osg/ref_ptr>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    using MWRender::Clockwork::DumpClock;
    using MWRender::Clockwork::FrameDump;
    using MWRender::Clockwork::FrameDumpRequest;

    unsigned takenOver(double rate, double presented, double seconds)
    {
        DumpClock clock(rate);
        const auto frames = static_cast<unsigned>(presented * seconds);
        for (unsigned frame = 0; frame < frames; ++frame)
            clock.due(frame / presented);
        return clock.taken();
    }

    std::filesystem::path scratch(const std::string& name)
    {
        const std::filesystem::path path = std::filesystem::temp_directory_path() / ("openmw-dump-" + name);
        std::filesystem::remove_all(path);
        return path;
    }

    // A ramp with alpha.
    std::vector<std::byte> pattern(std::uint32_t width, std::uint32_t height)
    {
        std::vector<std::byte> bytes(std::size_t{ width } * height * 4);
        for (std::size_t index = 0; index < bytes.size(); index += 4)
        {
            bytes[index + 0] = static_cast<std::byte>(index % 251);
            bytes[index + 1] = static_cast<std::byte>((index * 3) % 253);
            bytes[index + 2] = static_cast<std::byte>((index * 7) % 249);
            bytes[index + 3] = static_cast<std::byte>(255);
        }
        return bytes;
    }

    osg::ref_ptr<osg::Image> readImage(const std::filesystem::path& path)
    {
        osgDB::ReaderWriter* const reader = osgDB::Registry::instance()->getReaderWriterForExtension("png");
        if (reader == nullptr)
            return nullptr;
        std::ifstream stream(path, std::ios::binary);
        osgDB::ReaderWriter::ReadResult result = reader->readImage(stream);
        return result.validImage() ? osg::ref_ptr<osg::Image>(result.getImage()) : nullptr;
    }

    TEST(FrameDumpTest, aFasterGameIsPacedToTheRate)
    {
        EXPECT_EQ(takenOver(60, 140, 1), 60u);
        EXPECT_EQ(takenOver(60, 140, 4), 240u);
    }

    TEST(FrameDumpTest, aSlowerGameTakesEveryFrame)
    {
        EXPECT_EQ(takenOver(60, 45, 1), 45u);
        EXPECT_EQ(takenOver(60, 45, 4), 180u);
    }

    // Each test keeps within the smallest writer queue, six frames.
    TEST(FrameDumpTest, sixFramesWriteSixNumberedImages)
    {
        const std::filesystem::path directory = scratch("numbered");
        FrameDumpRequest request;
        request.mDirectory = directory;
        request.mWatermark = false;
        constexpr std::uint32_t width = 8;
        constexpr std::uint32_t height = 4;
        const std::vector<std::byte> bytes = pattern(width, height);
        {
            FrameDump dump(request);
            for (unsigned frame = 0; frame < 6; ++frame)
                dump.offer(bytes.data(), width, height, true, 500 + frame, frame / 60.0);
            EXPECT_EQ(dump.taken(), 6u);
            EXPECT_EQ(dump.skipped(), 0u);
        }
        for (unsigned frame = 0; frame < 6; ++frame)
        {
            const std::filesystem::path path
                = directory / (std::string(6 - std::to_string(frame).size(), '0') + std::to_string(frame) + ".png");
            ASSERT_TRUE(std::filesystem::exists(path)) << path;
            const osg::ref_ptr<osg::Image> image = readImage(path);
            ASSERT_TRUE(image != nullptr) << path;
            EXPECT_EQ(image->s(), static_cast<int>(width));
            EXPECT_EQ(image->t(), static_cast<int>(height));
            for (std::uint32_t row = 0; row < height; ++row)
            {
                const unsigned char* const stored = image->data(0, static_cast<int>(height - 1 - row));
                for (std::uint32_t pixel = 0; pixel < width; ++pixel)
                {
                    const std::size_t source = (std::size_t{ row } * width + pixel) * 4;
                    EXPECT_EQ(stored[pixel * 3 + 0], static_cast<unsigned char>(bytes[source + 2]));
                    EXPECT_EQ(stored[pixel * 3 + 1], static_cast<unsigned char>(bytes[source + 1]));
                    EXPECT_EQ(stored[pixel * 3 + 2], static_cast<unsigned char>(bytes[source + 0]));
                }
            }
        }
        std::filesystem::remove_all(directory);
    }

    TEST(FrameDumpTest, theManifestCountsWhatItWrote)
    {
        const std::filesystem::path directory = scratch("manifest");
        FrameDumpRequest request;
        request.mDirectory = directory;
        request.mRate = 30;
        request.mQuality = 90;
        request.mWatermark = false;
        const std::vector<std::byte> bytes = pattern(8, 4);
        {
            FrameDump dump(request);
            for (unsigned frame = 0; frame < 12; ++frame)
                dump.offer(bytes.data(), 8, 4, false, frame, frame / 60.0);
            EXPECT_EQ(dump.taken(), 6u);
        }
        std::ifstream stream(directory / "frames.json");
        std::stringstream text;
        text << stream.rdbuf();
        stream.close();
        const std::string manifest = text.str();
        EXPECT_NE(manifest.find("\"width\":8"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"height\":4"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"rate_requested\":30"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"frames\":6"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"written\":6"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"skipped\":0"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"first_frame\":0"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"last_frame\":10"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"format\":\"jpg\""), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"build\":{\"version\":"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"renderer\":{\"entry\":"), std::string::npos) << manifest;
        EXPECT_NE(manifest.find("\"host\":{\"os\":"), std::string::npos) << manifest;
        EXPECT_EQ(
            std::distance(std::filesystem::directory_iterator(directory), std::filesystem::directory_iterator()), 7);
        std::filesystem::remove_all(directory);
    }

    TEST(FrameDumpTest, theSecondsLimitClosesTheDump)
    {
        const std::filesystem::path directory = scratch("seconds");
        FrameDumpRequest request;
        request.mDirectory = directory;
        request.mRate = 20;
        request.mSeconds = 0.3;
        request.mWatermark = false;
        const std::vector<std::byte> bytes = pattern(8, 4);
        {
            FrameDump dump(request);
            for (unsigned frame = 0; frame < 120; ++frame)
                dump.offer(bytes.data(), 8, 4, false, frame, frame / 60.0);
            EXPECT_TRUE(dump.closed());
            EXPECT_EQ(dump.taken(), 6u);
        }
        EXPECT_TRUE(std::filesystem::exists(directory / "frames.json"));
        EXPECT_EQ(
            std::distance(std::filesystem::directory_iterator(directory), std::filesystem::directory_iterator()), 7);
        std::filesystem::remove_all(directory);
    }
}
