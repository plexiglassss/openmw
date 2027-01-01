"""Execute the production loading-screen progress/draw bodies with counted UI/viewer doubles.

The doubles cover admission, progress presentation and graphics-service calls;
they do not emulate a graphics driver or measure game FPS.
"""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def body(source, signature):
    start = source.index('{', source.index(signature))
    end, depth = start + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'apps/openmw/mwgui/loadingscreen.cpp')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    source = args.source.read_text()
    signatures = [
        'void LoadingScreen::setProgressRange(size_t range)',
        'void LoadingScreen::setProgress(size_t value)',
        'void LoadingScreen::increaseProgress(size_t increase)',
        'bool LoadingScreen::needToDrawLoadingScreen()',
        'void LoadingScreen::refresh(bool force)',
        'void LoadingScreen::draw(bool force, bool progressOnly)',
    ]
    production = '\n'.join(signature + '\n' + body(source, signature) for signature in signatures)
    preamble = r'''
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <cstdlib>
#include <components/diagnostics/loading.hpp>
#include <algorithm>
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <vector>
using std::size_t;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Bar {
    size_t range = 101;
    int width = 100, line = 10000, track = -1, trackWrites = 0, positionWrites = 0;
    void setScrollRange(size_t value) { range = value; }
    size_t getScrollRange() const { return range; }
    int getWidth() const { return width; }
    int getLineSize() const { return line; }
    void setScrollPosition(int value) { require(value == 0, "scroll position"); ++positionWrites; }
    void setTrackSize(int value) { track = value; ++trackWrites; }
};
namespace osg {
    struct Stats { int loading = 0; void setAttribute(unsigned, const char*, int value) { loading = value; } };
    struct FrameStamp {
        unsigned number = 0;
        unsigned getFrameNumber() const { return number; }
        double getSimulationTime() const { return 0; }
    };
}
namespace osgUtil {
    struct IncrementalCompileOperation {
        double minimum = 0; unsigned maximum = 0;
        void setMinimumTimeAvailableForGLCompileAndDeletePerFrame(double value) { minimum = value; }
        void setMaximumNumOfObjectsToCompilePerFrame(unsigned value) { maximum = value; }
    };
}
struct Viewer {
    Bar* bar;
    osg::Stats stats;
    osg::FrameStamp stamp;
    osgUtil::IncrementalCompileOperation compile;
    int events = 0, updates = 0, graphics = 0, advances = 0;
    bool failRendering = false;
    std::vector<int> presentedTracks;
    osg::Stats* getViewerStats() { return &stats; }
    osg::FrameStamp* getFrameStamp() { return &stamp; }
    osgUtil::IncrementalCompileOperation* getIncrementalCompileOperation() { return &compile; }
    void eventTraversal() { ++events; }
    void updateTraversal() { ++updates; }
    void renderingTraversals() {
        ++graphics;
        if (failRendering) throw std::runtime_error("expected rendering fixture failure");
        presentedTracks.push_back(bar->track);
    }
    void advance(double) { ++advances; ++stamp.number; }
};
struct Resources { int reports = 0; void reportStats(unsigned, osg::Stats*) { ++reports; } };
namespace MWBase {
    struct Input {
        int calls = 0;
        void update(int duration, bool first, bool second) {
            require(duration == 0 && first && second, "input service arguments"); ++calls;
        }
    };
    struct Environment {
        Input input;
        static Environment& get() { static Environment value; return value; }
        Input* getInputManager() { return &input; }
    };
}
struct Timer { double now = 1; double time_m() const { return now; } };
struct LoadingScreen {
    Bar bar;
    Viewer viewer{&bar};
    Resources resources;
    Bar* mProgressBar = &bar;
    Viewer* mViewer = &viewer;
    Resources* mResourceSystem = &resources;
    Timer mTimer;
    double mLastRenderTime = 0, mLoadingOnTime = 1, mLastWallpaperChangeTime = 0;
    size_t mProgress = 0;
    double mLastDrawCost = 0, mLastPollTime = 0;
    size_t mCoalesced = 0, mProgressPolls = 0;
    bool mPendingCaptionOrRange = true;
    bool mShowWallpaper = false;
    int mNestedLoadingCount = 1, copies = 0, wallpapers = 0;
    double getTargetFrameRate() const { return 120; }
    void changeWallpaper() { ++wallpapers; }
    void showFrameCopy() { ++copies; }
    void setProgressRange(size_t range);
    void setProgress(size_t value);
    void increaseProgress(size_t increase = 1);
    bool needToDrawLoadingScreen();
    void refresh(bool force = false);
    void draw(bool force = false, bool progressOnly = false);
};
'''
    tests = r'''
int main() {
    LoadingScreen screen;
    screen.setProgressRange(5000);
    for (int i = 0; i < 2000; ++i) screen.increaseProgress();
    require(screen.mProgress == 2000, "lost per-object progress");
    require(screen.viewer.graphics == 0 && screen.bar.trackWrites == 0
        && screen.bar.positionWrites == 0, "hidden progress changed widgets or rendered");
    screen.mTimer.now = 2;
    screen.refresh(true);
    const auto expected = static_cast<int>(2000 / 5001.f * 10000);
    require(screen.viewer.presentedTracks.back() == expected, "forced refresh presented stale progress");
    require(screen.copies == 1 && screen.bar.trackWrites == 1, "first forced draw or snapshot");
    for (int i = 0; i < 10000; ++i) screen.increaseProgress();
    require(screen.mProgress == 5000 && screen.viewer.graphics == 1 && screen.bar.trackWrites == 1,
        "unadmitted increments mutated UI, exceeded range or changed cadence");
    screen.mTimer.now = 200;
    screen.increaseProgress(0);
    require(screen.viewer.graphics == 2 && screen.bar.trackWrites == 2, "due frame did not run");
    screen.refresh(true);
    require(screen.viewer.graphics == 3, "stationary bar suppressed forced graphics work");
    require(screen.viewer.events == 3 && screen.viewer.updates == 3 && screen.viewer.advances == 3
        && screen.resources.reports == 3 && MWBase::Environment::get().input.calls == 3,
        "admitted draw omitted input, update, graphics, stats or frame advance");
    require(screen.viewer.compile.minimum == 1.0 / 120 && screen.viewer.compile.maximum == 1000,
        "loading graphics compilation budget changed");
    screen.setProgressRange(100);
    screen.refresh(true);
    require(screen.viewer.presentedTracks.back() == 0 && screen.mProgress == 0, "range reset was not presented");
    screen.setProgress(80);
    screen.refresh(true);
    require(screen.viewer.presentedTracks.back() == static_cast<int>(80 / 101.f * 10000), "absolute progress");
    screen.setProgress(20);
    screen.refresh(true);
    require(screen.viewer.presentedTracks.back() == static_cast<int>(20 / 101.f * 10000), "decreasing progress");
    const int beforeInactive = screen.viewer.graphics;
    screen.mNestedLoadingCount = 0;
    screen.refresh(true);
    require(screen.viewer.graphics == beforeInactive, "inactive refresh drew");
    screen.mNestedLoadingCount = 2;
    screen.refresh(true);
    require(screen.viewer.graphics == beforeInactive + 1, "nested active refresh omitted");
    screen.setProgressRange(0);
    screen.increaseProgress(20);
    screen.refresh(true);
    require(screen.mProgress == 0 && screen.viewer.presentedTracks.back() == 0, "empty range");
    LoadingScreen small;
    small.setProgressRange(10000);
    small.bar.width = 0;
    small.setProgress(1000);
    require(small.mProgress == 0 && small.viewer.graphics == 0, "zero-width admission changed");
    small.bar.width = 100;
    small.setProgress(1);
    require(small.mProgress == 0 && small.viewer.graphics == 0, "subpixel absolute admission changed");
    for (int i = 0; i < 50; ++i) small.increaseProgress();
    small.refresh(true);
    require(small.mProgress == 50 && small.bar.trackWrites == 1, "subpixel increments were lost or repeated UI writes");
    small.setProgress(1000);
    small.mTimer.now = 8;
    small.increaseProgress();
    require(small.viewer.graphics == 1, "frame-rate gate changed");
    small.mTimer.now = 200;
    small.increaseProgress();
    require(small.viewer.graphics == 2 && small.bar.trackWrites == 2, "visible progress did not catch up");
    using namespace Diagnostics::Loading;
    const auto stage = [](Stage value) { return static_cast<size_t>(value); };
    LoadingScreen captured;
    Metrics metrics;
    {
        Session capture(metrics);
        captured.setProgressRange(1000);
        for (int i = 0; i < 10; ++i) captured.increaseProgress();
        require(metrics.calls[stage(Stage::LoadingDraw)] == 0, "unadmitted draw was measured");
        captured.refresh(true);
        captured.refresh();
        require(metrics.calls[stage(Stage::LoadingDraw)] == 1, "cadence-suppressed draw was measured");
        captured.refresh(true);
        for (auto value : {Stage::LoadingDraw, Stage::LoadingInput, Stage::LoadingEvent,
                 Stage::LoadingUpdate, Stage::LoadingRender, Stage::LoadingAdvance}) {
            require(metrics.calls[stage(value)] == 2 && metrics.depth[stage(value)] == 0,
                "admitted draw omitted a diagnostic stage or leaked its depth");
            require(metrics.maxElapsedMs[stage(value)] >= 0
                    && metrics.maxElapsedMs[stage(value)] <= metrics.elapsedMs[stage(value)],
                "diagnostic maximum is not a single draw duration");
        }
        captured.mNestedLoadingCount = 0;
        captured.refresh(true);
        require(metrics.calls[stage(Stage::LoadingDraw)] == 2, "inactive refresh measured a draw");
    }
    require(currentMetrics == nullptr, "loading draw capture leaked TLS");
    captured.mNestedLoadingCount = 1;
    captured.refresh(true);
    require(metrics.calls[stage(Stage::LoadingDraw)] == 2, "uncaptured draw altered completed metrics");
    LoadingScreen paced;
    paced.setProgressRange(500);
    paced.mTimer.now = 200;
    paced.increaseProgress();
    require(paced.viewer.graphics == 1, "first eligible paint was suppressed");
    paced.mLastDrawCost = 40;
    const int priorInput = MWBase::Environment::get().input.calls;
    paced.mTimer.now = 209;
    paced.increaseProgress();
    require(paced.viewer.graphics == 1 && paced.mProgress == 2 && paced.mCoalesced == 1
        && paced.mProgressPolls == 1 && MWBase::Environment::get().input.calls == priorInput + 1,
        "costly progress frame did not combine updates or poll input");
    paced.mTimer.now = 210;
    paced.increaseProgress();
    require(paced.mProgress == 3 && paced.mProgressPolls == 1, "poll throttle or progress accounting");
    paced.mTimer.now = 250;
    paced.increaseProgress();
    require(paced.viewer.graphics == 2 && paced.viewer.presentedTracks.back() == static_cast<int>(4 / 501.f * 10000),
        "redraw did not present latest counter after 50 ms");
    paced.mLastDrawCost = 60;
    paced.mTimer.now = 259;
    paced.setProgress(500);
    require(paced.viewer.graphics == 3 && paced.mProgress == 500, "end of range missed");
    paced.mLastDrawCost = 60;
    paced.setProgressRange(501);
    paced.mTimer.now = 268;
    paced.increaseProgress();
    require(paced.viewer.graphics == 4, "range change missed");
    paced.mLastDrawCost = 60;
    paced.mTimer.now = 277;
    paced.refresh();
    paced.refresh(true);
    require(paced.viewer.graphics == 6 && paced.viewer.advances == 6, "explicit refresh suppressed");
    LoadingScreen failing;
    failing.viewer.failRendering = true;
    Metrics failure;
    bool propagated = false;
    try {
        Session capture(failure);
        failing.refresh(true);
    } catch (const std::runtime_error&) { propagated = true; }
    require(propagated && currentMetrics == nullptr, "draw diagnostics swallowed failure or leaked TLS");
    require(failure.calls[stage(Stage::LoadingDraw)] == 1
            && failure.calls[stage(Stage::LoadingRender)] == 1
            && failure.calls[stage(Stage::LoadingAdvance)] == 0,
        "failed rendering reported an advance or lost measured stages");
    for (auto depth : failure.depth) require(depth == 0, "failed draw leaked timing depth");
    std::cout << "PASS: adaptive progress preserves latest counters, polling, first and last eligible frames, range changes and explicit refreshes\n";
    std::cout << "PASS: 12000 object increments -> two admitted progress-widget writes; exact counters, forced/reset/decreasing/empty progress, zero-width/subpixel admission, nested refresh and unchanged graphics service/budget\n";
    std::cout << "PASS: actual draw diagnostic scopes count only admitted frames, preserve uncaptured execution, "
                 "measure every viewer stage and unwind rendering exceptions without changing control flow\n";
}
'''
    with tempfile.TemporaryDirectory(prefix='openmw-loading-progress-') as directory:
        directory = Path(directory)
        cpp = directory / 'test.cpp'
        cpp.write_text(preamble + production + tests)
        if shutil.which('cl'):
            binary = directory / 'test.exe'
            command = ['cl', '/nologo', '/std:c++20', '/EHsc', '/O2', '/W4', '/WX',
                       '/wd4244', '/I' + str(ROOT), str(cpp), '/Fe:' + str(binary)]
        else:
            binary = directory / 'test'
            command = ['g++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
                       '-Wno-missing-field-initializers', '-I', str(ROOT), str(cpp), '-o', str(binary)]
        subprocess.run(command, check=True, cwd=directory, timeout=120)
        result = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=30)
        print(result.stdout, end='')
    if args.output:
        args.output.write_text(json.dumps({
            'result': 'PASS', 'source_sha256': hashlib.sha256(args.source.read_bytes()).hexdigest(),
            'production_methods': signatures, 'compiler': command[0], 'stdout': result.stdout,
            'limitations': 'Counted UI/viewer doubles; not a real GPU, full MyGUI runtime or gameplay benchmark.',
        }, indent=2) + '\n')


if __name__ == '__main__':
    main()
