"""Run the production arrival job against a controlled two-stage terrain worker.

Uses the actual loading reporter and diagnostics. Terrain is a double: this checks
readiness, cancellation, and metric publication, not scene cost or visual parity.
"""
from pathlib import Path
import argparse
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def production_class(source):
    start = source.index('    class ExteriorArrivalJob :')
    opening = source.index('{', start)
    end, depth = opening + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + ';\n'


PREAMBLE = r'''
#include <components/diagnostics/loading.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/loadinglistener/reporter.hpp>
#include <components/sceneutil/workqueue.hpp>
#include <functional>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

using namespace std::chrono_literals;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
std::mutex logMutex;
std::string messages;
namespace Debug { enum Level { Info, Warning }; }
struct Log {
    std::ostringstream text;
    explicit Log(Debug::Level) {}
    ~Log() { const std::lock_guard lock(logMutex); messages += text.str() + '\n'; }
    template<class T> Log& operator<<(const T& value) { text << value; return *this; }
};
struct PositionCellGrid { int mPosition = 0, mCellBounds = 0; };
namespace Terrain {
    struct View {};
    struct ArrivalView {
        int mRevision = 0;
        std::atomic_bool done{false}, stopped{false};
        bool matches(int, int, float, int) const { return true; }
        bool complete() const { return done.load(); }
        void finish(bool success) { done = success; stopped = true; }
        std::size_t bytes() const { return 123; }
    };
    struct World {
        std::atomic_bool valid{true};
        std::function<void()> afterNear;
        bool fail = false;
        View* createView() { return new View; }
        bool validArrival(const ArrivalView&) const { return valid.load(); }
        void preloadArrival(View*, const std::shared_ptr<ArrivalView>& view, std::atomic_bool& abort,
            Loading::Reporter& progress, const std::function<void(std::size_t, std::size_t)>& near) {
            using namespace Diagnostics::Loading;
            Timer selected(Stage::ViewSelection);
            progress.addTotal(2);
            if (abort) return;
            { Timer terrain(Stage::TerrainChunks); progress.addProgress(1); }
            near(1, 1);
            if (afterNear) afterNear();
            if (fail) throw std::runtime_error("terrain fixture failure");
            if (abort) return;
            { Timer objects(Stage::ObjectChunks); progress.addProgress(1); }
            view->finish(true);
        }
    };
}
'''

TESTS = r'''
struct Listener : Loading::Listener {
    std::atomic_size_t updates{0};
    void setProgress(std::size_t) override { ++updates; }
};
void expectReport(const std::string& expected) {
    const std::lock_guard lock(logMutex);
    require(messages.find(expected) != std::string::npos, expected.c_str());
}
void fullVisibleWait() {
    Terrain::World world;
    auto view = std::make_shared<Terrain::ArrivalView>();
    ExteriorArrivalJob job(&world, view);
    std::promise<void> near, far;
    auto nearReady = near.get_future();
    auto allowFar = far.get_future();
    world.afterNear = [&] { near.set_value(); allowFar.wait(); };
    job.markEnqueued();
    std::atomic_bool workerSessionRestored{false};
    std::jthread worker([&] {
        job.doWork();
        workerSessionRestored = Diagnostics::Loading::currentMetrics == nullptr;
    });
    const bool activeReady = nearReady.wait_for(3s) == std::future_status::ready;
    Listener listener;
    Loading::Reporter::WaitStats stats;
    auto waiter = std::async(std::launch::async, [&] {
        const bool ready = job.waitVisible(listener, stats);
        // The reporter must not release us before JobRun publishes the final snapshot.
        job.reportTimings(stats, true);
        return ready;
    });
    const bool stillWaiting = waiter.wait_for(30ms) == std::future_status::timeout;
    const bool prematurelyReady = job.finishedVisible();
    far.set_value();
    worker.join();
    require(activeReady && stillWaiting && !prematurelyReady, "near completion released the visible wait");
    require(waiter.get() && job.finishedVisible() && view->complete(), "full view never became ready");
    require(stats.progressUpdates == listener.updates, "wait callback count differs");
    expectReport("enqueued=1 started=1 finished=1 abortRequested=0 exception=0");
    expectReport("terrainChunksMs=");
    expectReport("objectChunksMs=");
    require(workerSessionRestored, "worker metrics session was not restored");
    require(Diagnostics::Loading::currentMetrics == nullptr, "worker session leaked to main thread");
}
void failureOrAbort(bool fail) {
    Terrain::World world;
    world.fail = fail;
    auto view = std::make_shared<Terrain::ArrivalView>();
    ExteriorArrivalJob job(&world, view);
    job.markEnqueued();
    if (!fail) job.abort();
    job.doWork();
    Listener listener;
    Loading::Reporter::WaitStats wait;
    require(!job.waitVisible(listener, wait) && !job.finishedVisible() && !view->complete() && view->stopped,
        "failed/cancelled work reported a complete visible scene");
    require(wait.progressUpdates == 0, "already-completed reporter invoked UI");
    job.reportTimings(wait, false);
    expectReport(fail ? "finished=1 abortRequested=0 exception=1" : "finished=1 abortRequested=1 exception=0");
    require(Diagnostics::Loading::currentMetrics == nullptr, "failed job leaked its metrics session");
}
int main() {
    fullVisibleWait();
    failureOrAbort(true);
    failureOrAbort(false);
    std::cout << "Arrival loading passed: full visible readiness, final metrics before notification, failure and cancellation\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'apps/openmw/mwworld/cellpreloader.cpp')
    args = parser.parse_args()
    source = PREAMBLE + production_class(args.source.read_text()) + TESTS
    with tempfile.TemporaryDirectory(prefix='openmw-arrival-loading-') as directory:
        directory = Path(directory)
        cpp = directory / 'arrival.cpp'
        binary = directory / 'arrival'
        cpp.write_text(source)
        command = shlex.split(os.environ.get('CXX', 'c++')) + [
            '-std=c++20', '-O2', '-pthread', '-I', str(ROOT), str(cpp),
            str(ROOT / 'components/loadinglistener/reporter.cpp'), '-o', str(binary)]
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == '__main__':
    main()
