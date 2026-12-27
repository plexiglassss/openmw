"""Exercise the production getTemplate body with actual diagnostics and SingleFlight.

Resource/OSG doubles isolate cache hits, rechecks, producer/waiter routing and
failure unwinding. This is not a file I/O, model loading or graphics benchmark.
"""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def method(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    end, depth = opening + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    source_path = ROOT / 'components/resource/scenemanager.cpp'
    production = method(source_path.read_text(),
        'osg::ref_ptr<const osg::Node> SceneManager::getTemplate(VFS::Path::NormalizedView path, bool compile)')
    preamble = r'''
#include <components/diagnostics/loading.hpp>
#include <components/misc/singleflight.hpp>
#include <components/vfs/pathutil.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <shared_mutex>
#include <stdexcept>
#include <string>
using namespace Diagnostics::Loading;
using namespace std::chrono_literals;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
namespace Diagnostics {
    std::atomic<std::promise<void>*> observedWait{nullptr};
    struct Scope {
        static inline std::atomic<unsigned> namedMisses{0};
        static inline std::atomic<unsigned> namedWaits{0};
        Scope(std::string_view category, std::string_view source, std::string_view phase) {
            if (category == "model-asset") {
                require(source == "meshes/fixture.nif" || source == "meshes/sky_fixture.nif", "missing template attribution");
                if (phase == "miss") ++namedMisses;
                if (phase == "waitForPreparation") ++namedWaits;
            }
            if (category == "model" && phase == "waitForPreparation")
                if (auto* signal = observedWait.load()) signal->set_value();
        }
    };
}
namespace osg {
    struct Object { virtual ~Object() = default; };
    struct Node : Object { int bounds = 0; int vertexBufferVisits = 0; void getBound() { ++bounds; } template<class T> void accept(T&) { ++vertexBufferVisits; } };
    // Non-owning doubles: each test SceneManager owns its Node for the entire call.
    template <class T> struct ref_ptr {
        T* value = nullptr;
        ref_ptr() = default;
        ref_ptr(T* ptr) : value(ptr) {}
        template <class U> ref_ptr(const ref_ptr<U>& ptr) : value(ptr.get()) {}
        T* get() const { return value; }
        T* operator->() const { return value; }
        explicit operator bool() const { return value != nullptr; }
    };
}
struct CanOptimizeCallback {};
namespace SceneUtil {
    struct UseVertexBuffersVisitor {};
    struct Compile {};
    void enqueueCompile(Compile&, const osg::ref_ptr<osg::Node>&) {}
    struct Optimizer {
        enum { SHARE_DUPLICATE_STATE = 1 };
        template <class T, class U> void setSharedStateManager(T, U) {}
        void setIsOperationPermissibleForObjectCallback(CanOptimizeCallback* callback) { delete callback; }
        void optimize(const osg::ref_ptr<osg::Node>&, unsigned) {}
    };
}
struct FakeVfs { unsigned getIndexRevision() const { return 0; } };
struct ModelDrafts {
    struct Lease {
        VFS::Path::NormalizedView path;
        Lease(ModelDrafts&, VFS::Path::NormalizedView value, unsigned, unsigned) : path(value) {}
        template <class Manager> osg::ref_ptr<osg::Node> take(Manager& manager) {
            return manager.prepareCpuTemplate(path, true);
        }
    };
};
struct Cache {
    std::atomic<osg::Object*> node{nullptr};
    std::atomic<int> calls{0};
    osg::Object* publishOnRecheck = nullptr;
    osg::ref_ptr<osg::Object> getRefFromObjectCache(VFS::Path::NormalizedView) {
        if (++calls == 2 && publishOnRecheck) node = publishOnRecheck;
        return node.load();
    }
    void addEntryToObjectCache(std::string_view, const osg::ref_ptr<osg::Node>& value) { node = value.get(); }
};
struct SceneManager {
    bool mUseVertexBuffers = false;
    static bool isSkyModel(VFS::Path::NormalizedView path) { return path == VFS::Path::NormalizedView("meshes/sky_fixture.nif"); }
    Cache cache;
    Cache* mCache = &cache;
    osg::Node node;
    FakeVfs vfs;
    FakeVfs* mVFS = &vfs;
    ModelDrafts drafts;
    ModelDrafts* mModelDrafts = &drafts;
    std::atomic<unsigned> mModelSettingsRevision{0};
    std::shared_mutex mModelSettingsMutex;
    int mSharedStateManager = 0;
    std::mutex mSharedStateMutex;
    SceneUtil::Compile* mIncrementalCompileOperation = nullptr;
    Misc::SingleFlight<std::string, osg::ref_ptr<const osg::Node>> mPendingTemplates;
    std::atomic<int> prepares{0};
    bool fail = false;
    std::promise<void>* entered = nullptr;
    std::shared_future<void> release;
    osg::ref_ptr<osg::Node> prepareCpuTemplate(VFS::Path::NormalizedView, bool) {
        ++prepares;
        if (entered) entered->set_value();
        if (release.valid()) release.wait();
        if (fail) throw std::runtime_error("expected prepare failure");
        return &node;
    }
    bool canOptimize(std::string_view) const { return false; }
    static unsigned getOptimizationOptions() { return 0; }
    void shareState(const osg::ref_ptr<osg::Node>&) {}
    osg::ref_ptr<const osg::Node> getTemplate(VFS::Path::NormalizedView path, bool compile = false);
};
'''
    tests = r'''
int main() {
    const VFS::Path::NormalizedView path("meshes/fixture.nif");
    {
        SceneManager manager;
        require(manager.getTemplate(path).get() == &manager.node && currentMetrics == nullptr,
            "uncaptured producer result or TLS");
        require(manager.getTemplate(path).get() == &manager.node && manager.prepares == 1,
            "uncaptured cache hit changed production behavior");
    }
    {
        SceneManager manager;
        manager.cache.node = &manager.node;
        Metrics metrics;
        Session capture(metrics);
        const auto initialMisses = Diagnostics::Scope::namedMisses.load();
        for (int i = 0; i < 10000; ++i)
            require(manager.getTemplate(path).get() == &manager.node, "cached node changed");
        require(Diagnostics::Scope::namedMisses == initialMisses, "asset miss on cache hit");
        require(metrics.slowTemplateCount == 0 && manager.prepares == 0 && manager.cache.calls == 10000,
            "fast cache hit entered miss diagnostics or producer/recheck path");
    }
    {
        SceneManager manager;
        manager.cache.publishOnRecheck = &manager.node;
        Metrics metrics;
        Session capture(metrics);
        require(manager.getTemplate(path).get() == &manager.node && manager.prepares == 0,
            "cache recheck performed unnecessary preparation");
        require(metrics.slowTemplateCount == 1
                && metrics.slowTemplates[0].reason == TemplateMissReason::CacheRecheck,
            "cache recheck not distinguished in production diagnostics");
    }
    {
        SceneManager manager;
        Metrics metrics;
        Session capture(metrics);
        require(manager.getTemplate(path).get() == &manager.node && manager.prepares == 1,
            "producer result or preparation count");
        require(metrics.slowTemplateCount == 1 && metrics.slowTemplates[0].reason == TemplateMissReason::Prepared
                && !metrics.slowTemplates[0].exception, "producer diagnostic classification");
    }
    {
        SceneManager manager;
        manager.fail = true;
        Metrics metrics;
        Session capture(metrics);
        bool propagated = false;
        try { manager.getTemplate(path); } catch (const std::runtime_error&) { propagated = true; }
        require(propagated && metrics.slowTemplateCount == 1 && metrics.slowTemplates[0].exception
                && metrics.slowTemplates[0].reason == TemplateMissReason::Prepared,
            "producer failure was swallowed or misclassified");
        for (auto depth : metrics.depth) require(depth == 0, "failure leaked diagnostic stage depth");
        manager.fail = false;
        require(manager.getTemplate(path).get() == &manager.node && manager.prepares == 2,
            "diagnostics interfered with SingleFlight retry after failure");
    }
    {
        SceneManager manager;
        Metrics mainMetrics, producerMetrics, waiterMetrics;
        Session mainCapture(mainMetrics);
        std::promise<void> producerEntered, releaseProducer, waiterEntered;
        auto ready = producerEntered.get_future();
        auto waiting = waiterEntered.get_future();
        manager.entered = &producerEntered;
        manager.release = releaseProducer.get_future().share();
        Diagnostics::observedWait = &waiterEntered;
        auto producer = std::async(std::launch::async, [&] {
            require(currentMetrics == nullptr, "producer inherited main session");
            Session capture(producerMetrics);
            return manager.getTemplate(path).get();
        });
        const bool started = ready.wait_for(5s) == std::future_status::ready;
        auto waiter = std::async(std::launch::async, [&] {
            require(currentMetrics == nullptr, "waiter inherited main session");
            Session capture(waiterMetrics);
            return manager.getTemplate(path).get();
        });
        const bool joined = waiting.wait_for(5s) == std::future_status::ready;
        releaseProducer.set_value();
        const auto* produced = producer.get();
        const auto* waited = waiter.get();
        Diagnostics::observedWait = nullptr;
        require(Diagnostics::Scope::namedMisses >= 2 && Diagnostics::Scope::namedWaits == 1,
            "missing per-path producer or waiter timing");
        require(started && joined && produced == &manager.node && waited == produced && manager.prepares == 1,
            "concurrent actual SingleFlight result or producer count");
        require(producerMetrics.slowTemplateCount == 1
                && producerMetrics.slowTemplates[0].reason == TemplateMissReason::Prepared,
            "production preparation reason");
        require(waiterMetrics.slowTemplateCount == 1
                && waiterMetrics.slowTemplates[0].reason == TemplateMissReason::Waited,
            "production shared producer wait reason");
        require(waiterMetrics.calls[static_cast<std::size_t>(Stage::TemplateWait)] == 1
                && mainMetrics.slowTemplateCount == 0 && currentMetrics == &mainMetrics,
            "wait stage or per-thread diagnostic isolation");
    }
    {
        SceneManager manager;
        manager.mUseVertexBuffers = true;
        require(manager.getTemplate(path).get() == &manager.node && manager.node.vertexBufferVisits == 1,
            "vertex-buffer mode not applied to a produced template");
        require(manager.getTemplate(path).get() == &manager.node && manager.node.vertexBufferVisits == 1,
            "vertex-buffer mode revisited an already cached template");
    }
    {
        SceneManager manager;
        require(manager.getTemplate(path).get() == &manager.node && manager.node.vertexBufferVisits == 0,
            "default path unexpectedly applied vertex-buffer mode");
    }
    {
        SceneManager manager;
        manager.mUseVertexBuffers = true;
        require(manager.getTemplate(VFS::Path::NormalizedView("meshes/sky_fixture.nif")).get() == &manager.node
            && manager.node.vertexBufferVisits == 0, "sky model visited");
    }
    require(currentMetrics == nullptr, "production template diagnostics leaked TLS");
    std::cout << "PASS: actual getTemplate body; uncaptured calls,10000 fast hits,cache recheck,producer,"
                 "failure/retry and concurrent producer/waiter classification with actual SingleFlight and TLS\n";
}
'''
    with tempfile.TemporaryDirectory(prefix='openmw-template-diagnostics-') as directory:
        directory = Path(directory)
        cpp = directory / 'test.cpp'
        cpp.write_text(preamble + production + tests)
        if shutil.which('cl'):
            binary = directory / 'test.exe'
            command = ['cl', '/nologo', '/std:c++20', '/EHsc', '/O2', '/W4', '/WX',
                       '/I' + str(ROOT), str(cpp), '/Fe:' + str(binary)]
        else:
            binary = directory / 'test'
            command = ['g++', '-std=c++20', '-O2', '-pthread', '-Wall', '-Wextra', '-Werror',
                       '-I', str(ROOT), str(cpp), '-o', str(binary)]
        subprocess.run(command, check=True, cwd=directory, timeout=120)
        result = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=30)
        print(result.stdout, end='')
    if args.output:
        args.output.write_text(json.dumps({
            'result': 'PASS', 'source_sha256': hashlib.sha256(source_path.read_bytes()).hexdigest(),
            'diagnostics_sha256': hashlib.sha256((ROOT / 'components/diagnostics/loading.hpp').read_bytes()).hexdigest(),
            'singleflight_sha256': hashlib.sha256((ROOT / 'components/misc/singleflight.hpp').read_bytes()).hexdigest(),
            'compiler': command[0], 'stdout': result.stdout,
            'limitations': 'Actual production routing with resource doubles; no model file I/O or actual GPU.',
        }, indent=2) + '\n')


if __name__ == '__main__':
    main()
