#include <components/diagnostics/tracerecorder.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <future>
#include <string>

namespace Diagnostics
{
    namespace
    {
        std::size_t lineCount(const std::string& text)
        {
            return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
        }

        TEST(DiagnosticsTraceRecorder, keepsFramesAndEventsInOrder)
        {
            TraceRecorder recorder;
            recorder.frame(TraceFrame{});
            recorder.start();
            for (std::uint32_t frame = 10; frame < 13; ++frame)
            {
                TraceFrame traced;
                traced.mFrame = frame;
                traced.mView[12] = frame;
                recorder.frame(traced);
            }
            recorder.event(11, 2.5, "cell", "Balmora");
            const TraceResult result = recorder.stop();

            const std::string& frames = result.mFiles.at("trace/frames.jsonl");
            EXPECT_EQ(lineCount(frames), 3u);
            EXPECT_EQ(frames.find("\"frame\":10"), 1u);
            EXPECT_NE(frames.find("\"view\":[0,0,0,0,0,0,0,0,0,0,0,0,12,"), std::string::npos);
            EXPECT_EQ(result.mFiles.at("trace/events.jsonl"),
                "{\"frame\":11,\"wall_time\":2.5,\"kind\":\"cell\",\"text\":\"Balmora\"}\n");
            EXPECT_EQ(result.mItems, 4u);
            EXPECT_NE(
                result.mFiles.at("trace/recorder.json").find("\"dropped\":{\"P1\":0,\"P2\":0}"), std::string::npos);
            EXPECT_FALSE(recorder.recording());
        }

        TEST(DiagnosticsTraceRecorder, encodesVisibilityChanges)
        {
            TraceRecorder recorder;
            recorder.start();
            // Codes: 0 visible, 1 frustum, 3 occluded, 6 chunk unmarked.
            recorder.visibility(1, { 0, 1, 0, 0 });
            // Instance 0 disappears, instance 1 appears.
            recorder.visibility(2, { 1, 0, 0, 0 });
            recorder.visibility(3, { 3, 0, 0, 0 });
            // Instance 2 dies with its chunk.
            recorder.visibility(4, { 3, 0, 6, 0 });
            recorder.visibility(5, { 3, 0, 6 });
            recorder.visibility(6, { 3, 0, 6 });
            const TraceResult result = recorder.stop();

            EXPECT_EQ(result.mFiles.at("trace/visibility.jsonl"),
                "{\"frame\":1,\"extent\":4,\"runs\":[[0,1,0],[1,1,1],[2,2,0]]}\n"
                "{\"frame\":2,\"extent\":4,\"changes\":[[0,0,1],[1,1,0]]}\n"
                "{\"frame\":3,\"extent\":4,\"changes\":[[0,1,3]]}\n"
                "{\"frame\":4,\"extent\":4,\"changes\":[[2,0,6]]}\n"
                "{\"frame\":5,\"extent\":3,\"changes\":[[3,0,255]]}\n");
            EXPECT_EQ(result.mTouched, (std::vector<std::uint32_t>{ 0, 1, 2, 3 }));
        }

        TEST(DiagnosticsTraceRecorder, fullQueueDropsP2BeforeP1)
        {
            TraceRecorder recorder(3);
            recorder.start();
            std::promise<void> entered;
            std::promise<void> release;
            std::shared_future<void> released = release.get_future().share();
            recorder.post(Priority::P1, [&entered, released](TraceFiles&) {
                entered.set_value();
                released.wait();
            });
            entered.get_future().wait();
            const auto mark = [&](Priority priority, char name) {
                recorder.post(priority, [name](TraceFiles& files) { files["order"] += name; });
            };
            mark(Priority::P2, 'a');
            mark(Priority::P1, 'b');
            mark(Priority::P1, 'c');
            // Full: the queued P2 makes room.
            mark(Priority::P1, 'd');
            mark(Priority::P2, 'e');
            mark(Priority::P1, 'f');
            release.set_value();
            const TraceResult result = recorder.stop();

            EXPECT_EQ(result.mFiles.at("order"), "bcd");
            EXPECT_EQ(result.mDroppedP2, 2u);
            EXPECT_EQ(result.mDroppedP1, 1u);
            EXPECT_NE(
                result.mFiles.at("trace/recorder.json").find("\"dropped\":{\"P1\":1,\"P2\":2}"), std::string::npos);
        }
    }
}
