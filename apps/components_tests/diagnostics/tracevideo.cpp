#include <components/diagnostics/tracevideo.hpp>

#include <osg/Image>

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

namespace Diagnostics
{
    namespace
    {
        TraceShot makeShot(ShotKind kind, std::uint32_t width, std::uint32_t height, unsigned frame)
        {
            TraceShot shot;
            shot.mKind = kind;
            shot.mWidth = width;
            shot.mHeight = height;
            shot.mFrame = frame;
            shot.mBytes.resize(std::size_t{ width } * height * 4);
            return shot;
        }

        TEST(DiagnosticsTraceVideo, filesShotsWithAnIndex)
        {
            std::vector<std::string> formats;
            std::vector<unsigned char> levels;
            TraceVideo video;
            video.start(
                [&](const osg::Image& image, const std::string& format, int) {
                    formats.push_back(format);
                    if (format == "png")
                        levels.assign(image.data(), image.data() + 2);
                    else
                        levels.assign(image.data(), image.data() + 3);
                    return std::string(10, 'x');
                },
                {}, false, 0);
            TraceFiles files;

            TraceShot frame = makeShot(ShotKind::Frame, 1, 2, 7);
            frame.mSwap = true;
            // The bottom row, BGRA.
            frame.mBytes[4] = std::byte{ 3 };
            frame.mBytes[6] = std::byte{ 1 };
            video.add(frame, files);
            EXPECT_EQ(levels, (std::vector<unsigned char>{ 1, 0, 3 }));

            TraceShot depth = makeShot(ShotKind::Depth, 2, 1, 8);
            const float stored[2] = { 0.f, 1.f / 4096.f };
            std::memcpy(depth.mBytes.data(), stored, sizeof(stored));
            video.add(depth, files);
            EXPECT_EQ(levels, (std::vector<unsigned char>{ 0, 128 }));
            video.add(makeShot(ShotKind::Key, 1, 1, 9), files);

            EXPECT_EQ(formats, (std::vector<std::string>{ "jpg", "png", "jpg" }));
            EXPECT_EQ(files.count("video/000000.jpg"), 1u);
            EXPECT_EQ(files.count("video/depth/000000.png"), 1u);
            EXPECT_EQ(files.count("video/key/000000.jpg"), 1u);
            EXPECT_EQ(
                files.at("video/index.jsonl")
                    .find("{\"frame\":7,\"wall_time\":0,\"kind\":\"frame\",\"file\":\"video/000000.jpg\",\"width\":1,"
                          "\"height\":2}\n"),
                0u);
            EXPECT_EQ(video.dropped(), 0u);
        }

        TEST(DiagnosticsTraceVideo, budgetDropsP2BeforeFrames)
        {
            TraceVideo video;
            video.start(
                [](const osg::Image& image, const std::string&, int) {
                    return std::string(
                        image.s() == 2 ? TraceVideo::sOptionalBytes / 2 : TraceVideo::sBudgetBytes / 8, 'x');
                },
                {}, false, 0);
            TraceFiles files;
            video.add(makeShot(ShotKind::Key, 2, 1, 1), files);
            video.add(makeShot(ShotKind::Frame, 1, 1, 2), files);
            // The key would pass the P2 limit.
            video.add(makeShot(ShotKind::Key, 2, 1, 3), files);
            for (unsigned frame = 4; frame < 12; ++frame)
                video.add(makeShot(ShotKind::Frame, 1, 1, frame), files);

            EXPECT_EQ(files.count("video/key/000000.jpg"), 1u);
            EXPECT_EQ(files.count("video/key/000001.jpg"), 0u);
            EXPECT_EQ(files.count("video/000005.jpg"), 1u);
            EXPECT_EQ(files.count("video/000006.jpg"), 0u);
            EXPECT_EQ(video.dropped(), 4u);
            EXPECT_NE(video.summary().find("\"dropped\":{\"frame\":3,\"key\":1,\"depth\":0}"), std::string::npos);
        }
    }
}
