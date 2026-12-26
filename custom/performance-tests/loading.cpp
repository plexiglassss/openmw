#include <components/diagnostics/loading.hpp>

#include <cmath>
#include <iostream>
#include <limits>
#include <sstream>
#include <set>
#include <stdexcept>
#include <thread>

using namespace Diagnostics::Loading;
using namespace std::chrono_literals;

namespace
{
    constexpr auto index(Stage stage) { return static_cast<std::size_t>(stage); }
    void require(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }
    bool near(double a, double b) { return std::abs(a - b) < 0.0001; }

    void scopes()
    {
        // Exercise every exported stage, including the expanded cold-object
        // breakdown. Names and counters must remain paired and distinct.
        std::set<std::string_view> names;
        Metrics stages;
        {
            Session session(stages);
            for (std::size_t i = 0; i < stageCount; ++i)
            {
                require(!stageNames[i].empty() && names.insert(stageNames[i]).second, "stage name mapping");
                Timer timer(static_cast<Stage>(i));
            }
        }
        for (std::size_t i = 0; i < stageCount; ++i)
            require(stages.calls[i] == 1 && stages.depth[i] == 0 && stages.elapsedMs[i] >= 0, "stage accounting");
        require(currentMetrics == nullptr, "initial TLS state");
        { Timer inactive(Stage::ObjectChunks); }
        require(currentMetrics == nullptr, "inactive timer altered session");
        Metrics outer;
        Metrics inner;
        {
            Session session(outer);
            Timer top(Stage::RenderNodes);
            {
                Timer recursive(Stage::RenderNodes);
                require(outer.depth[index(Stage::RenderNodes)] == 2, "same-stage depth");
                {
                    Session nested(inner);
                    Timer other(Stage::ObjectChunks);
                    require(currentMetrics == &inner, "nested session activation");
                }
                require(currentMetrics == &outer, "nested session restoration");
            }
            require(outer.depth[index(Stage::RenderNodes)] == 1, "recursive depth unwind");
            require(outer.elapsedMs[index(Stage::RenderNodes)] == 0, "inner same-stage timer double counted");
            try
            {
                Session nested(inner);
                Timer failing(Stage::TerrainChunks);
                throw std::runtime_error("fixture");
            }
            catch (const std::runtime_error&) {}
            require(currentMetrics == &outer, "exception failed to restore session");
        }
        require(currentMetrics == nullptr, "outer session restoration");
        require(outer.calls[index(Stage::RenderNodes)] == 2, "nested calls count");
        require(outer.depth[index(Stage::RenderNodes)] == 0, "outer depth leaked");
        require(inner.calls[index(Stage::ObjectChunks)] == 1 && inner.calls[index(Stage::TerrainChunks)] == 1,
            "scopes wrote to wrong session");
        require(outer.calls[index(Stage::ObjectChunks)] == 0, "nested session contaminated parent");
        std::ostringstream text;
        text << outer;
        require(text.str().find("renderNodesMs=") != std::string::npos
                && text.str().find("/calls=2") != std::string::npos, "metric formatting");
    }

    void jobTimes()
    {
        Job job;
        Job other;
        require(job.snapshot().id != other.snapshot().id, "job IDs must be unique");
        require(!job.snapshot().enqueueRecorded && !job.snapshot().started, "fresh job state");
        const auto t = Clock::now();
        job.enqueued(t);
        job.started(t + 40ms);
        const auto running = job.snapshot();
        require(running.started && !running.finished && near(running.enqueueToStartMs, 40), "queue interval");
        Metrics metrics;
        metrics.elapsedMs[index(Stage::RenderNodes)] = 60;
        metrics.elapsedMs[index(Stage::ObjectChunks)] = 50;
        metrics.calls[index(Stage::ObjectChunks)] = 10;
        job.finished(metrics, true, false, t + 140ms);
        const auto done = job.snapshot();
        require(done.finished && done.abortRequested && !done.exception && near(done.workMs, 100), "work interval");
        require(done.metrics.calls[index(Stage::ObjectChunks)] == 10
                && near(done.metrics.elapsedMs[index(Stage::ObjectChunks)], 50), "published stage snapshot");
        require(near(done.enqueueToStartMs, 40), "completion changed queue interval");
    }

    void templateMisses()
    {
        require(currentMetrics == nullptr, "inactive template session");
        { TemplateMiss inactive("meshes/inactive.nif"); }
        require(currentMetrics == nullptr, "inactive template changed TLS");
        Metrics outer;
        Metrics nested;
        {
            Session session(outer);
            {
                TemplateMiss first("meshes/producer.nif");
                first.setReason(TemplateMissReason::Prepared);
                {
                    Session nestedSession(nested);
                    TemplateMiss other("meshes/waiter.nif");
                    other.setReason(TemplateMissReason::Waited);
                }
                require(outer.slowTemplateCount == 0, "template scope completed before destruction");
                require(currentMetrics == &outer, "nested template session not restored");
            }
            require(outer.slowTemplateCount == 1, "template scope was not recorded");
            require(nested.slowTemplateCount == 1, "nested template scope was lost");
            require(nested.slowTemplates[0].reason == TemplateMissReason::Waited,
                "nested wait reason was overwritten");
            require(outer.slowTemplates[0].reason == TemplateMissReason::Prepared,
                "producer reason was overwritten");
            require(!outer.slowTemplates[0].exception && outer.slowTemplates[0].elapsedMs >= 0,
                "successful template timing or status");
        }
        require(currentMetrics == nullptr, "template scope leaked session");

        Metrics failed;
        try
        {
            Session session(failed);
            TemplateMiss miss("meshes/failing.nif");
            miss.setReason(TemplateMissReason::Waited);
            throw std::runtime_error("expected template failure");
        }
        catch (const std::runtime_error&) {}
        require(failed.slowTemplateCount == 1 && failed.slowTemplates[0].exception,
            "failed template was not recorded during unwinding");
        require(failed.slowTemplates[0].reason == TemplateMissReason::Waited && currentMetrics == nullptr,
            "failed template lost reason or leaked TLS");

        Metrics biggest;
        biggest.recordTemplateMiss("first", TemplateMissReason::Prepared, 10, false);
        biggest.recordTemplateMiss("small", TemplateMissReason::Prepared, 1, false);
        biggest.recordTemplateMiss("middle", TemplateMissReason::Waited, 20, false);
        biggest.recordTemplateMiss("largest", TemplateMissReason::CacheRecheck, 30, true);
        biggest.recordTemplateMiss("too small", TemplateMissReason::Prepared, 2, false);
        require(biggest.slowTemplateCount == 3, "template list is not bounded at three");
        const std::array<std::string_view, 3> names{ "largest", "middle", "first" };
        for (std::size_t i = 0; i < names.size(); ++i)
            require(std::string_view(biggest.slowTemplates[i].path.data(), biggest.slowTemplates[i].pathSize) == names[i],
                "template top-three ordering");
        biggest.recordTemplateMiss("tie", TemplateMissReason::Prepared, 10, false);
        require(std::string_view(biggest.slowTemplates[2].path.data(), biggest.slowTemplates[2].pathSize) == "first",
            "equal duration replaced earlier stable record");
        biggest.recordTemplateMiss("invalid", TemplateMissReason::Prepared, -1, false);
        biggest.recordTemplateMiss("nan", TemplateMissReason::Prepared, std::numeric_limits<double>::quiet_NaN(), false);
        require(biggest.slowTemplates[0].elapsedMs == 30 && biggest.slowTemplates[2].elapsedMs == 10,
            "invalid duration displaced real record");

        Metrics escaped;
        std::string name = "meshes/quote\"/slash\\/actual\n\r\t/literal\\n/";
        name += '\0';
        name += '\x7f';
        name += '\xc3';
        name += '\xa9';
        escaped.recordTemplateMiss(name, TemplateMissReason::Prepared, 50, false);
        escaped.recordTemplateMiss(std::string(10000, 'x'), TemplateMissReason::Waited, 40, false);
        require(escaped.slowTemplates[1].pathSize == escaped.slowTemplates[1].path.size()
                && escaped.slowTemplates[1].truncated, "long template path was not bounded");
        name.assign("mutated caller storage");
        std::ostringstream text;
        text << escaped;
        const auto output = text.str();
        require(output.find("templateMiss1={reason=prepared") != std::string::npos
                && output.find("templateMiss2={reason=waited") != std::string::npos,
            "template reason formatting");
        require(output.find("quote\\\"") != std::string::npos && output.find("slash\\\\") != std::string::npos
                && output.find("actual\\x0a\\x0d\\x09") != std::string::npos
                && output.find("literal\\\\n") != std::string::npos
                && output.find("\\x00\\x7f\\xc3\\xa9") != std::string::npos,
            "template path escaping or ownership");
        require(output.find('\n') == std::string::npos && output.find('\r') == std::string::npos
                && output.find('\0') == std::string::npos && output.size() < 2000,
            "template report injected control bytes or exceeded bounded size");
    }

    void drawMaximum()
    {
        Metrics metrics;
        {
            Session capture(metrics);
            { Timer draw(Stage::LoadingDraw); }
            const double first = metrics.elapsedMs[index(Stage::LoadingDraw)];
            require(metrics.maxElapsedMs[index(Stage::LoadingDraw)] == first, "first draw maximum");
            { Timer draw(Stage::LoadingDraw); }
            const double total = metrics.elapsedMs[index(Stage::LoadingDraw)];
            require(near(metrics.maxElapsedMs[index(Stage::LoadingDraw)], std::max(first, total - first)),
                "draw maximum includes multiple frames");
        }
        require(metrics.calls[index(Stage::LoadingDraw)] == 2, "draw count");
        Metrics combined;
        combined.accumulate(Stage::LoadingDraw, metrics, Stage::LoadingDraw);
        require(combined.calls[index(Stage::LoadingDraw)] == 2
                && near(combined.maxElapsedMs[index(Stage::LoadingDraw)], metrics.maxElapsedMs[index(Stage::LoadingDraw)]),
            "accumulation lost maximum");
        std::ostringstream text;
        text << metrics;
        require(text.str().find("loadingDrawMs=") != std::string::npos
                && text.str().find("/calls=2/maxMs=") != std::string::npos, "draw maximum formatting");
    }

    void workerAndFailure()
    {
        Job job;
        std::atomic<bool> abort{ false };
        std::atomic<bool> finished{ false };
        job.enqueued();
        Metrics mainMetrics;
        {
            Session mainSession(mainMetrics);
            std::thread worker([&] {
                require(currentMetrics == nullptr, "session leaked across threads");
                {
                    JobRun run(job, abort);
                    TemplateMiss miss("meshes/worker.nif");
                    miss.setReason(TemplateMissReason::Prepared);
                    for (int i = 0; i < 1000; ++i)
                    {
                        Timer timer(Stage::GroundcoverChunks);
                    }
                }
                require(currentMetrics == nullptr, "worker session leaked");
                finished.store(true);
            });
            while (!finished.load())
            {
                const auto snapshot = job.snapshot();
                if (snapshot.finished)
                    require(snapshot.metrics.calls[index(Stage::GroundcoverChunks)] == 1000,
                        "partially published final snapshot");
                std::this_thread::yield();
            }
            worker.join();
            require(currentMetrics == &mainMetrics, "worker altered main TLS");
        }
        require(job.snapshot().finished && !job.snapshot().exception, "normal run not published");
        require(mainMetrics.calls[index(Stage::GroundcoverChunks)] == 0, "worker charged to main thread");
        require(mainMetrics.slowTemplateCount == 0 && job.snapshot().metrics.slowTemplateCount == 1,
            "worker template charged to main thread or lost from snapshot");

        Job failed;
        failed.enqueued();
        try
        {
            JobRun run(failed, abort);
            Timer timer(Stage::ObjectChunks);
            throw std::runtime_error("fixture");
        }
        catch (const std::runtime_error&) {}
        const auto snapshot = failed.snapshot();
        require(snapshot.finished && snapshot.exception && !snapshot.abortRequested, "exception status lost");
        require(snapshot.metrics.calls[index(Stage::ObjectChunks)] == 1, "unwound phase lost");
        require(currentMetrics == nullptr, "failed run leaked TLS");
    }
}

int main()
{
    scopes();
    templateMisses();
    drawMaximum();
    jobTimes();
    workerAndFailure();
    std::cout << "Loading diagnostics passed: inactive/nested scopes, clocks, draw maxima, bounded top-three template "
                 "misses, owned/escaped/truncated paths, reasons, snapshots, threads and exceptions\n";
}
