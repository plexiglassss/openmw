#include "../allocations.hpp"

#include <components/diagnostics/blackbox.hpp>
#include <components/diagnostics/scope.hpp>
#include <components/resource/stats.hpp>
#include <components/resource/statsoverlay.hpp>
#include <components/vfs/manager.hpp>

#include <osg/Stats>
#include <osg/Timer>
#include <osgGA/GUIEventAdapter>
#include <osgViewer/Viewer>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <new>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    std::atomic<std::size_t> sAllocations{ 0 };
    thread_local std::size_t sFailureAfter = 0;

    bool failAllocation()
    {
        return sFailureAfter != 0 && --sFailureAfter == 0;
    }
}

// Counts every allocation of the test binary.
void* operator new(std::size_t size)
{
    sAllocations.fetch_add(1, std::memory_order_relaxed);
    if (failAllocation())
        throw std::bad_alloc();
    if (void* const memory = std::malloc(size == 0 ? 1 : size))
        return memory;
    throw std::bad_alloc();
}

// ASan's nothrow allocator would otherwise mismatch the deletes below.
void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept
{
    sAllocations.fetch_add(1, std::memory_order_relaxed);
    if (failAllocation())
        return nullptr;
    return std::malloc(size == 0 ? 1 : size);
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t /*size*/) noexcept
{
    std::free(memory);
}

std::size_t TestingOpenMW::allocationCount()
{
    return sAllocations.load(std::memory_order_relaxed);
}

TestingOpenMW::AllocationFailure::AllocationFailure(std::size_t allocation)
    : mPrevious(sFailureAfter)
{
    sFailureAfter = allocation;
}

TestingOpenMW::AllocationFailure::~AllocationFailure()
{
    sFailureAfter = mPrevious;
}

namespace
{
    using namespace Resource;

    /// Both handlers of a Vulkan entry, and a viewer.
    struct Displays
    {
        VFS::Manager mVfs;
        osg::ref_ptr<osgViewer::Viewer> mViewer = new osgViewer::Viewer;
        osg::ref_ptr<Profiler> mProfiler;
        osg::ref_ptr<StatsHandler> mResources;
        StatsOverlay mOverlay;

        explicit Displays(bool ownScene = false)
            : mProfiler(new Profiler(false, mVfs, ownScene))
            , mResources(new StatsHandler(false, mVfs, ownScene))
        {
            const osg::Vec4f white(1.f, 1.f, 1.f, 1.f);
            mProfiler->addUserStatsLine("Input", white, white, "input_time_taken", 1000, true, false,
                "input_time_begin", "input_time_end", 10000);
            mProfiler->addUserStatsLine("Phys", white, white, "physics_time_taken", 1000, true, false,
                "physics_time_begin", "physics_time_end", 10000);
        }

        void press(int key)
        {
            osg::ref_ptr<osgGA::GUIEventAdapter> event = new osgGA::GUIEventAdapter;
            event->setEventType(osgGA::GUIEventAdapter::KEYDOWN);
            event->setKey(key);
            mProfiler->handle(*event, *mViewer);
            mResources->handle(*event, *mViewer);
        }

        bool update(osg::Timer_t now = osg::Timer::instance()->tick())
        {
            return mOverlay.update(*mProfiler, *mResources, *mViewer, 1280, 720, now);
        }

        std::vector<std::string> rows() const
        {
            std::vector<std::string> result;
            const StatsGrid& grid = mOverlay.grid();
            for (std::size_t row = 0; row < grid.rows(); ++row)
            {
                std::string text;
                for (std::size_t column = 0; column < StatsGrid::sColumns; ++column)
                    text += grid.cell(row, column);
                text.erase(text.find_last_not_of(' ') + 1);
                result.push_back(std::move(text));
            }
            return result;
        }
    };

    const std::vector<std::string> sLevelOne = { "Frame Rate:" };

    const std::vector<std::string> sLevelTwo = { "ThreadingModel: main thread plus record thread",
        "Input:", "Phys:", "Event:", "Update:", "Cull:", "Draw:", "GPU:" };

    // osgViewer::StatsHandler::setUpScene's camera table, then camera zero.
    const std::vector<std::string> sLevelThree
        = { "Camera", "", "Lights", "Bins", "Depth", "State graphs", "Imposters", "Drawables", "Sorted Drawables",
              "Fast Drawables", "Vertices", "PrimitiveSets", "Points", "Lines", "Line strips", "Line loops",
              "Triangles", "Tri. strips", "Tri. fans", "Quads", "Quad strips", "Polygons", "#0", "" };

    const std::vector<std::string> sLevelFour = { "View", "", "Stateset", "Group", "Transform", "LOD", "Switch",
        "Geode", "Drawable", "Geometry", "Vertices", "Primitives", "#0", "Unique   Instance" };

    float wordValue(const std::vector<std::uint32_t>& words, std::size_t index)
    {
        return std::bit_cast<float>(words[index]);
    }

    std::vector<std::string> join(std::initializer_list<const std::vector<std::string>*> parts)
    {
        std::vector<std::string> result;
        for (const std::vector<std::string>* part : parts)
            result.insert(result.end(), part->begin(), part->end());
        return result;
    }

    TEST(ResourceStatsOverlay, cycles_the_detail_level_after_the_classic_ones)
    {
        for (const bool ownScene : { false, true })
        {
            Displays displays(ownScene);
            std::vector<int> levels;
            std::vector<int> details;
            for (int press = 0; press < (ownScene ? 5 : 6); ++press)
            {
                displays.press(osgGA::GUIEventAdapter::KEY_F3);
                levels.push_back(displays.mProfiler->level());
                details.push_back(displays.mProfiler->detail());
            }
            if (ownScene)
            {
                EXPECT_EQ(levels, (std::vector<int>{ 1, 2, 3, 4, 0 }));
                EXPECT_EQ(details, (std::vector<int>{ 0, 0, 0, 0, 0 }));
            }
            else
            {
                EXPECT_EQ(levels, (std::vector<int>{ 1, 2, 3, 4, 4, 0 }));
                EXPECT_EQ(details, (std::vector<int>{ 0, 0, 0, 0, 1, 0 }));
                EXPECT_EQ(displays.mProfiler->getCamera()->getNumChildren(), 0u);
            }
        }
    }

    TEST(ResourceStatsOverlay, lays_out_the_classic_labels_per_level)
    {
        Displays displays;
        EXPECT_FALSE(displays.update());
        EXPECT_EQ(displays.mOverlay.grid().rows(), 0u);

        const std::vector<std::string> cameraValues(20, ".");
        std::vector<std::string> viewValues(10, ".        .");
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_TRUE(displays.update());
        EXPECT_EQ(displays.rows(), sLevelOne);

        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        displays.update();
        EXPECT_EQ(displays.rows(), join({ &sLevelOne, &sLevelTwo }));

        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        displays.update();
        EXPECT_EQ(displays.rows(), join({ &sLevelOne, &sLevelTwo, &sLevelThree, &cameraValues }));

        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        displays.update();
        EXPECT_EQ(
            displays.rows(), join({ &sLevelOne, &sLevelTwo, &sLevelThree, &cameraValues, &sLevelFour, &viewValues }));

        // The detail level, then off.
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_TRUE(displays.update());
        EXPECT_EQ(displays.rows().front(), "Frame Rate:");
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_FALSE(displays.update());
        EXPECT_EQ(displays.mOverlay.grid().rows(), 0u);
    }

    TEST(ResourceStatsOverlay, fills_the_camera_table_from_the_gpu_scene)
    {
        Displays displays;
        osg::Stats& stats = *displays.mViewer->getViewerStats();
        // Frame 2's counts; frame 3 is not counted yet.
        stats.setAttribute(2, "drawn_instances", 928);
        stats.setAttribute(2, "drawn_ordered", 11);
        stats.setAttribute(2, "drawn_vertices", 3600000);
        stats.setAttribute(2, "drawn_commands", 128);
        stats.setAttribute(2, "drawn_triangles", 5000000);
        stats.setAttribute(2, "view_lights", 7);
        stats.setAttribute(3, "Frame rate", 30.0);
        displays.mViewer->getFrameStamp()->setFrameNumber(3);
        for (int press = 0; press < 3; ++press)
            displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_FALSE(displays.mOverlay.wantsCounts());
        ASSERT_TRUE(displays.update());
        EXPECT_TRUE(displays.mOverlay.wantsCounts());

        const std::vector<std::string> rows = displays.rows();
        const std::size_t first = sLevelOne.size() + sLevelTwo.size() + sLevelThree.size();
        ASSERT_EQ(rows.size(), first + 20);
        const std::vector<std::string> values(rows.begin() + first, rows.end());
        EXPECT_EQ(values,
            (std::vector<std::string>{ "7", ".", ".", ".", ".", "928", "11", ".", "3600000", "128", ".", ".", ".", ".",
                "5000000", ".", ".", ".", ".", "." }));
    }

    TEST(ResourceStatsOverlay, pages_the_resource_names)
    {
        Displays displays;
        const std::span<const std::string> names = displays.mResources->statNames();
        const std::size_t pageSize = resourceLayout().mPageSize;
        ASSERT_EQ(pageSize, 24u);
        const std::vector<std::string> first
            = { "FrameNumber", "", "Loading", "Compiling", "WorkQueue", "WorkThread", "UnrefQueue" };
        EXPECT_TRUE(std::equal(first.begin(), first.end(), names.begin()));

        const std::size_t pages = (names.size() + pageSize - 1) / pageSize;
        for (std::size_t page = 1; page <= pages; ++page)
        {
            displays.press(osgGA::GUIEventAdapter::KEY_F4);
            EXPECT_EQ(displays.mResources->page(), page);
            ASSERT_TRUE(displays.update());
            const std::vector<std::string> rows = displays.rows();
            const std::size_t count = std::min(pageSize, names.size() - (page - 1) * pageSize);
            ASSERT_GE(rows.size(), count);
            for (std::size_t line = 0; line < count; ++line)
                EXPECT_EQ(rows[line], names[(page - 1) * pageSize + line]);
            // Classic F4 shows its background opaque.
            std::vector<StatsQuad> quads(displays.mOverlay.grid().quadCount());
            displays.mOverlay.grid().writeQuads(quads, 1.f);
            ASSERT_FALSE(quads.empty());
            EXPECT_EQ(quads.front().mColour >> 24, 255u);
        }
        displays.press(osgGA::GUIEventAdapter::KEY_F4);
        EXPECT_EQ(displays.mResources->page(), 0u);
        EXPECT_FALSE(displays.update());
    }

    TEST(ResourceStatsOverlay, prints_the_values_it_reads)
    {
        Displays displays;
        displays.mViewer->getFrameStamp()->setFrameNumber(3);
        osg::Stats& stats = *displays.mViewer->getViewerStats();
        for (unsigned frame = 1; frame <= 3; ++frame)
            stats.setAttribute(frame, "Frame rate", 60.0);
        stats.setAttribute(2, "FrameNumber", 2.0);
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        displays.press(osgGA::GUIEventAdapter::KEY_F4);
        displays.update();
        const std::vector<std::string> rows = displays.rows();
        EXPECT_EQ(rows.front(), "Frame Rate: 60.00");
        // The first value row follows the page's names.
        const std::size_t names = std::min<std::size_t>(24, displays.mResources->statNames().size());
        ASSERT_GT(rows.size(), 1 + names);
        EXPECT_EQ(rows[1 + names], "2");
    }

    TEST(ResourceStatsOverlay, writes_a_value_without_allocating)
    {
        StatsGrid grid;
        const std::uint32_t white = packColour(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        const std::size_t row = grid.addRow(0.f, 0.f, white, StatsLayer::Profiler, "Cull: 99.99");
        grid.addRow(0.f, 0.f, white, StatsLayer::Profiler, "keep");
        const std::uint64_t version = grid.version();

        const std::size_t before = sAllocations.load();
        grid.writeValue(row, 6, 1.2345, 2, 4);
        const std::size_t after = sAllocations.load();
        EXPECT_EQ(after, before);
        EXPECT_NE(grid.version(), version);

        std::string text;
        for (std::size_t column = 0; column < 12; ++column)
            text += grid.cell(row, column);
        EXPECT_EQ(text, "Cull: 1.23  ");
        EXPECT_EQ(grid.cell(1, 0), 'k');
        EXPECT_EQ(grid.cell(1, 3), 'p');

        const std::uint64_t unchanged = grid.version();
        grid.writeValue(row, 6, 1.2345, 2, 4);
        EXPECT_EQ(grid.version(), unchanged);
        grid.writeValue(row, 6, 0.5, 2, 5);
        EXPECT_EQ(grid.cell(row, 6), ' ');
        EXPECT_EQ(grid.cell(row, 7), '0');
    }

    TEST(ResourceStatsOverlay, keeps_the_classic_projections)
    {
        const ProfilerLayout layout{ 1280.f, 1024.f, 10.f, 17.f, 1.5f };
        const StatsProjection wide = profilerProjection(layout, 1280, 720);
        EXPECT_FLOAT_EQ(wide.mScale, 720.f / 1024.f);
        EXPECT_FLOAT_EQ(wide.mX, 0.f);
        EXPECT_FLOAT_EQ(wide.mY, 0.f);
        const StatsProjection tall = profilerProjection(layout, 1000, 1000);
        EXPECT_FLOAT_EQ(tall.mScale, 1000.f / 1280.f);
        EXPECT_FLOAT_EQ(tall.mY, 1024.f - 1280.f);

        const StatsProjection resources = resourceProjection(resourceLayout(), 1280, 720);
        EXPECT_FLOAT_EQ(resources.mX, 1280.f - 1280.f * 1024.f / 720.f);
        EXPECT_FLOAT_EQ(resources.mScale, 720.f / 1024.f);
    }

    TEST(ResourceStatsOverlay, lengthens_a_bar_at_the_classic_scale)
    {
        Displays displays;
        const ProfilerLayout layout = displays.mProfiler->layout();
        const auto pixels = [&](int width, int height) {
            return blockUnits(layout, 0.005) * profilerProjection(layout, width, height).mScale;
        };
        // Classic: 5 ms is 50 units, 1024 units tall.
        EXPECT_DOUBLE_EQ(pixels(1280, 720), 35.15625);
        EXPECT_DOUBLE_EQ(pixels(3440, 1440), 70.3125);
    }

    TEST(ResourceStatsOverlay, wraps_its_sample_rings)
    {
        std::vector<std::uint32_t> words(StatsRings::sWords);
        StatsRings rings;
        rings.attach(words);
        constexpr std::uint32_t pushed = StatsRings::sSamples + 3;
        for (std::uint32_t sample = 0; sample < pushed; ++sample)
        {
            const std::array<float, 2> fractions{ static_cast<float>(sample), -static_cast<float>(sample) };
            rings.pushSamples(fractions);
        }
        EXPECT_EQ(rings.samples(), pushed);
        EXPECT_EQ(StatsRings::sampleWord(0, 2), StatsRings::sampleWord(0, pushed - 1));
        EXPECT_EQ(wordValue(words, StatsRings::sampleWord(0, 2)), static_cast<float>(pushed - 1));
        EXPECT_EQ(wordValue(words, StatsRings::sampleWord(0, 3)), 3.f);
        EXPECT_EQ(wordValue(words, StatsRings::sampleWord(1, pushed - 1)), -static_cast<float>(pushed - 1));

        // A slot answers only for its newest frame.
        rings.setBlock(5, 3, 1.f, 2.f, 3.f);
        rings.setBlock(5, 3 + StatsRings::sFrames, 4.f, 5.f, 6.f);
        const std::size_t block = StatsRings::blockWord(5, 3);
        ASSERT_EQ(block, StatsRings::blockWord(5, 3 + StatsRings::sFrames));
        EXPECT_EQ(words[block], 3 + StatsRings::sFrames);
        EXPECT_EQ(wordValue(words, block + 1), 4.f);
        EXPECT_EQ(wordValue(words, block + 3), 6.f);
        EXPECT_EQ(words[StatsRings::blockWord(4, 3)], 0u);
        rings.setStep(7, 12.5f);
        EXPECT_EQ(words[StatsRings::stepWord(7)], 7u);
        EXPECT_EQ(wordValue(words, StatsRings::stepWord(7) + 1), 12.5f);
    }

    TEST(ResourceStatsOverlay, samples_the_timeline_once_a_frame)
    {
        Displays displays;
        std::vector<std::uint32_t> words(StatsRings::sWords);
        displays.mOverlay.rings().attach(words);
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        osg::Stats& stats = *displays.mViewer->getViewerStats();
        const auto frame = [&](unsigned number) {
            const double reference = number * 0.02;
            stats.setAttribute(number, "Reference time", reference);
            stats.setAttribute(number, "input_time_begin", reference + 0.001);
            stats.setAttribute(number, "input_time_end", reference + 0.004);
            stats.setAttribute(number, "Frame rate", 50.0);
            displays.mViewer->getFrameStamp()->setFrameNumber(number);
        };
        for (unsigned number = 1; number <= 12; ++number)
        {
            frame(number);
            ASSERT_TRUE(displays.update());
        }

        // Frame 11 completes at frame 12: 10 to 40 units.
        const std::size_t input = StatsRings::blockWord(0, 11);
        EXPECT_EQ(words[input], 11u);
        EXPECT_FLOAT_EQ(wordValue(words, input + 1), 10.f);
        EXPECT_FLOAT_EQ(wordValue(words, input + 2), 40.f);
        EXPECT_FLOAT_EQ(wordValue(words, input + 3), 40.f);
        EXPECT_EQ(words[StatsRings::stepWord(12)], 12u);
        EXPECT_FLOAT_EQ(wordValue(words, StatsRings::stepWord(12) + 1), 200.f);
        EXPECT_EQ(displays.mOverlay.rings().samples(), 12u);
        EXPECT_FLOAT_EQ(wordValue(words, StatsRings::sampleWord(0, 11)), 0.5f);

        // Spans fill camera rows; narrow ones widen on top.
        displays.mOverlay.addSpan(StatsSeries::Gpu, 11, 0.225, 0.226);
        displays.mOverlay.addSpan(StatsSeries::Cull, 13, 0.261, 0.261);
        frame(13);
        displays.update();
        const std::size_t gpu = StatsRings::blockWord(6, 11);
        EXPECT_EQ(words[gpu], 11u);
        EXPECT_NEAR(wordValue(words, gpu + 1), 50.f, 1e-3f);
        EXPECT_NEAR(wordValue(words, gpu + 3), 60.f, 1e-3f);
        const std::size_t cull = StatsRings::blockWord(4, 13);
        EXPECT_EQ(words[cull], 13u);
        EXPECT_NEAR(wordValue(words, cull + 2), 10.f, 1e-3f);
        EXPECT_NEAR(wordValue(words, cull + 3), 12.f, 1e-3f);
        EXPECT_EQ(displays.mOverlay.timelineFrame(), 5u);

        frame(14);
        const std::size_t before = sAllocations.load();
        displays.update();
        EXPECT_EQ(sAllocations.load(), before);
    }

    TEST(ResourceStatsOverlay, groups_every_scope_the_branch_registers)
    {
        // A capture's scopes.json, plus scopes only the source names.
        const std::vector<std::string_view> registered
            = { "Input", "Sound", "LuaSync", "State", "Script", "Mech", "Phys", " -Async", "World", "GUI", "Focus",
                  "Lua", "update", "cull", "draw", "clockwork.cull", "clockwork.seal", "clockwork.packet",
                  "device/frame/begin", "device/frame/poll", "clockwork.acquire", "clockwork.record", "clockwork.scene",
                  "clockwork.scene.upload", "clockwork.scene.dynamic", "clockwork.scene.composite", "clockwork.submit",
                  "device/frame/submit", "clockwork.present", "clockwork.draw", "clockwork.readback", "clockwork.dump",
                  "gpu.prepass.rest", "gpu.ambient", "gpu.ambient.blur", "gpu.sky", "gpu.main", "gpu.present",
                  "gpu.gui", "gpu.sun", "gpu.skin", "gpu.cull", "gpu.cull.reasons", "gpu.commands", "gpu.clusters",
                  "gpu.lightcull", "gpu.lightbound", "gpu.prepass.seed", "gpu.hiz", "gpu.cull.resolve", "gpu.shadow",
                  "gpu.slots", "gpu.worldfaces", "gpu.fog.fill", "gpu.fog.integrate", "gpu.layerlight", "gpu.slotmask",
                  "gpu.stats", "gpu.debug", "gpu.ray", "gpu.precipitation", "gpu.firstperson", "gpu.composite",
                  "gpu.gaps", "gpu.postdepth", "gpu.distortion", "clockwork.cull.cascades" };
        for (const std::string_view scope : registered)
        {
            const StatsScopeGroup group = statsScopeGroup(scope);
            EXPECT_NE(group.mGroup, "Other") << scope;
            EXPECT_LE(group.mLabel.size(), 8u) << scope;
        }
        // Shown labels differ from each other and the totals.
        std::vector<std::string_view> shown = { "Cull", "Draw", "GPU" };
        for (const std::string_view scope : registered)
        {
            const StatsScopeGroup group = statsScopeGroup(scope);
            if (group.mGroup != "Classic" && group.mGroup != "Total")
                shown.push_back(group.mLabel.substr(group.mLabel.find_first_not_of(' ')));
        }
        std::sort(shown.begin(), shown.end());
        const auto repeated = std::adjacent_find(shown.begin(), shown.end());
        EXPECT_EQ(repeated, shown.end()) << *repeated;
        EXPECT_EQ(statsScopeGroup("clockwork.cull").mGroup, "Total");
        const StatsScopeGroup unknown = statsScopeGroup("gpu.newpass");
        EXPECT_EQ(unknown.mGroup, "Other");
        EXPECT_EQ(unknown.mLabel, "gpu.newpass");
        EXPECT_EQ(statsScopeGroup("gpu.shadow").mGroup, "Shadows");
        EXPECT_EQ(statsScopeGroup("clockwork.record").mGroup, "Threads");
    }

    TEST(ResourceStatsOverlay, draws_the_frame_from_the_black_box)
    {
        const std::size_t main = Diagnostics::scopeRegistry().add(
            "gpu.main", "test", 1, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu);
        Diagnostics::scopeRegistry().add(
            "gpu.overlaytest", "test", 2, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu);
        Diagnostics::scopeRegistry().add(
            "clockwork.cull", "test", 3, Diagnostics::ScopeThread::Main, Diagnostics::ScopeKind::Cpu);
        Diagnostics::BlackBox box;
        Diagnostics::TimingRow row;
        row.mScopes[main] = 2000;
        box.push(row);

        Displays displays;
        std::vector<std::uint32_t> words(StatsRings::sWords);
        displays.mOverlay.rings().attach(words);
        displays.mOverlay.setBlackBox(&box);
        for (int press = 0; press < 5; ++press)
            displays.press(osgGA::GUIEventAdapter::KEY_F3);
        ASSERT_EQ(displays.mProfiler->detail(), 1);
        osg::Stats& stats = *displays.mViewer->getViewerStats();
        // Frame 2 has a 4 ms GPU span.
        displays.mOverlay.addSpan(StatsSeries::Gpu, 2, 0.045, 0.049);
        const osg::Timer* const timer = osg::Timer::instance();
        osg::Timer_t now = timer->tick();
        for (unsigned number = 1; number <= 4; ++number)
        {
            Diagnostics::addScopeSpan(main, 1'000'000, 3'000'000);
            stats.setAttribute(number, "Reference time", number * 0.02);
            displays.mViewer->getFrameStamp()->setFrameNumber(number);
            now += static_cast<osg::Timer_t>(0.6 / timer->getSecondsPerTick());
            ASSERT_TRUE(displays.update(now));
        }

        const std::vector<std::string> rows = displays.rows();
        const auto has = [&](std::string_view text) {
            return std::find_if(rows.begin(), rows.end(), [&](const std::string& line) {
                return line.starts_with(text);
            }) != rows.end();
        };
        EXPECT_TRUE(has("Frame Rate:"));
        EXPECT_TRUE(has("GPU:"));
        // The track, its block, then the ranking row.
        EXPECT_NE(std::find(rows.begin(), rows.end(), "GPU"), rows.end());
        EXPECT_NE(std::find(rows.begin(), rows.end(), "Main"), rows.end());
        EXPECT_TRUE(has("Main            2.00    2.00"));
        EXPECT_TRUE(has("0 more          0.00"));
        EXPECT_TRUE(has("Events"));
        EXPECT_FALSE(has("gpu.over"));
        EXPECT_FALSE(has("Input"));
        // Bars start at their frame's reference time.
        const std::size_t gpu = StatsRings::blockWord(6, 2);
        EXPECT_EQ(words[gpu], 2u);
        EXPECT_NEAR(wordValue(words, gpu + 1), 50.f, 1e-3f);
        EXPECT_NEAR(wordValue(words, gpu + 2), 90.f, 1e-3f);
        // The display leaves osg::Stats alone.
        double value = 0;
        EXPECT_FALSE(stats.getAttribute(2, "gpu.main time taken", value));

        // A relayout every refresh allocates nothing.
        stats.setAttribute(5, "Reference time", 0.1);
        displays.mViewer->getFrameStamp()->setFrameNumber(5);
        Diagnostics::addScopeSpan(main, 1'000'000, 3'000'000);
        now += static_cast<osg::Timer_t>(0.6 / timer->getSecondsPerTick());
        const std::uint64_t version = displays.mOverlay.grid().version();
        const std::size_t before = sAllocations.load();
        ASSERT_TRUE(displays.update(now));
        EXPECT_EQ(sAllocations.load(), before);
        EXPECT_NE(displays.mOverlay.grid().version(), version);

        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_EQ(displays.mProfiler->level(), 0);
        EXPECT_FALSE(displays.update());
    }

    // One ranking row as the overlay prints it.
    struct Ranked
    {
        std::string mLabel;
        double mP50 = 0;
        double mP95 = 0;
        bool operator==(const Ranked&) const = default;
    };

    std::ostream& operator<<(std::ostream& stream, const Ranked& row)
    {
        return stream << row.mLabel << ' ' << row.mP50 << ' ' << row.mP95;
    }

    TEST(ResourceStatsOverlay, ranks_scopes_by_their_own_time)
    {
        const auto add = [](std::string_view name, Diagnostics::ScopeThread thread) {
            return Diagnostics::scopeRegistry().add(name, "test", 5, thread, Diagnostics::ScopeKind::Cpu);
        };
        constexpr Diagnostics::ScopeThread record = Diagnostics::ScopeThread::Record;
        const std::size_t parent = add("OwnParent", record);
        const std::size_t child = add("OwnChild", record);
        const std::size_t grand = add("OwnGrand", record);
        const std::size_t some = add("OwnSome", record);
        // Runs twice a frame; the other scope runs between.
        const std::size_t runs = add("OwnRuns", Diagnostics::ScopeThread::Main);
        const std::size_t between = add("OwnBetween", Diagnostics::ScopeThread::Main);
        Diagnostics::BlackBox box;
        const auto run = [&](Diagnostics::TimingRow& row, std::size_t slot, float begin, float end) {
            row.mScopes[slot] += end - begin;
            Diagnostics::addScopeSpan(
                slot, static_cast<std::int64_t>(begin * 1000), static_cast<std::int64_t>(end * 1000));
        };
        const auto frame = [&](unsigned number) {
            Diagnostics::TimingRow row;
            run(row, parent, 0, 3000);
            run(row, child, 100, 1100);
            run(row, grand, 200, 500);
            // Four frames in five.
            if (number % 5 != 0)
                run(row, some, 1500, 2000);
            run(row, runs, 0, 200);
            run(row, between, 300, 500);
            run(row, runs, 600, 800);
            box.push(row);
        };

        Displays displays;
        std::vector<std::uint32_t> words(StatsRings::sWords);
        displays.mOverlay.rings().attach(words);
        displays.mOverlay.setBlackBox(&box);
        for (int press = 0; press < 5; ++press)
            displays.press(osgGA::GUIEventAdapter::KEY_F3);
        const osg::Timer* const timer = osg::Timer::instance();
        osg::Timer_t now = timer->tick();
        const auto next = [&](unsigned number, double seconds) {
            frame(number);
            displays.mViewer->getFrameStamp()->setFrameNumber(number);
            now += static_cast<osg::Timer_t>(seconds / timer->getSecondsPerTick());
        };
        // Frames 6 to 30 fill the window; frame 31 lays out.
        for (unsigned number = 1; number <= 31; ++number)
        {
            next(number, number == 31 ? 0.6 : 0.001);
            ASSERT_TRUE(displays.update(now));
        }

        std::vector<Ranked> ranked;
        std::string more;
        const std::vector<std::string> rows = displays.rows();
        const auto header = std::find_if(
            rows.begin(), rows.end(), [](const std::string& row) { return row.starts_with("Own time"); });
        ASSERT_NE(header, rows.end());
        for (auto row = header + 1; row != rows.end(); ++row)
        {
            if (row->find(" more") != std::string::npos)
            {
                more = *row;
                break;
            }
            ASSERT_GE(row->size(), 28u) << *row;
            const std::string label = row->substr(0, row->find(' '));
            ranked.push_back(Ranked{ label, std::stod(row->substr(14, 6)), std::stod(row->substr(22)) });
        }
        // Frames without OwnSome leave its parent 2 ms.
        const std::vector<Ranked> expected = { { "OwnParent", 1.5, 2.0 }, { "OwnChild", 0.7, 0.7 },
            { "OwnSome", 0.5, 0.5 }, { "OwnRuns", 0.4, 0.4 }, { "OwnGrand", 0.3, 0.3 }, { "OwnBetween", 0.2, 0.2 } };
        EXPECT_EQ(ranked, expected);
        EXPECT_EQ(more, "0 more          0.00");
        // Each track's rows sum to the time its thread ran.
        const auto sum = [&](std::initializer_list<std::string_view> labels) {
            double total = 0;
            for (const Ranked& entry : ranked)
                if (std::find(labels.begin(), labels.end(), entry.mLabel) != labels.end())
                    total += entry.mP50;
            return total;
        };
        EXPECT_NEAR(sum({ "OwnParent", "OwnChild", "OwnGrand", "OwnSome" }), 3.0, 1e-9);
        EXPECT_NEAR(sum({ "OwnRuns", "OwnBetween" }), 0.6, 1e-9);

        // A relayout with nested scopes allocates nothing.
        next(32, 0.6);
        const std::size_t before = sAllocations.load();
        ASSERT_TRUE(displays.update(now));
        EXPECT_EQ(sAllocations.load(), before);

        displays.press(osgGA::GUIEventAdapter::KEY_F3);
        EXPECT_FALSE(displays.update());
    }

    TEST(ResourceStatsOverlay, lays_out_a_large_frame_within_the_screen)
    {
        // Per track: ten parents, four children each, one grandchild.
        std::vector<std::string> labels;
        std::vector<FrameScope> scopes;
        constexpr std::string_view prefixes[] = { "G", "R", "M" };
        const auto add = [&](std::string label, std::size_t track, float begin, float taken) {
            labels.push_back(std::move(label));
            scopes.push_back(
                FrameScope{ {}, static_cast<StatsTrack>(track), begin, begin + taken, taken, taken, taken });
        };
        for (std::size_t track = 0; track < 3; ++track)
            for (std::size_t parent = 0; parent < 10; ++parent)
            {
                const std::string name = std::string(prefixes[track]) + std::to_string(parent);
                const float begin = static_cast<float>(parent) * 1000;
                add(name, track, begin, 900);
                add(name + "c0", track, begin, 600);
                add(name + "c0g", track, begin, 300);
                for (std::size_t child = 1; child < 4; ++child)
                    add(name + "c" + std::to_string(child), track, begin + 500 + static_cast<float>(child) * 100, 80);
            }
        // Events and scopes without a track fill the rest.
        for (std::size_t extra = 0; extra < 10; ++extra)
        {
            labels.push_back("E" + std::to_string(extra));
            FrameScope event{ {}, StatsTrack::Gpu, 0, 0, 0, 0 };
            event.mEvent = true;
            event.mLast = 300;
            event.mAge = static_cast<float>(extra);
            scopes.push_back(event);
        }
        ASSERT_EQ(scopes.size(), 190u);
        for (std::size_t index = 0; index < scopes.size(); ++index)
            scopes[index].mLabel = labels[index];
        // Order comes from begin and end, not the input.
        std::reverse(scopes.begin(), scopes.end());

        const Displays displays;
        const ProfilerLayout layout = displays.mProfiler->layout();
        const float advance = 0.6f * layout.mCharacterSize;
        for (const float right : { 1280.f, 1820.f, 2446.f })
        {
            StatsGrid grid;
            // The detail level's header leaves this much room.
            const float top = 976;
            const float bottom = layOutFrame(grid, layout, top, right, advance, scopes).mBottom;
            // Every listed resolution is 1024 units high.
            EXPECT_GT(bottom, 0.f) << right;
            std::vector<StatsQuad> quads(grid.quadCount());
            grid.writeQuads(quads, advance);
            for (const StatsQuad& quad : quads)
            {
                EXPECT_GE(quad.mRect[1], bottom) << right;
                EXPECT_LE(quad.mRect[0], right) << right;
            }

            const auto find = [&](std::string_view text) -> const StatsGrid::Row* {
                for (std::size_t row = 0; row < grid.rows(); ++row)
                {
                    std::string line;
                    for (std::size_t column = 0; column < text.size() + 1; ++column)
                        line += grid.cell(row, column);
                    if (line.starts_with(text) && line.back() == ' ')
                        return &grid.row(row);
                }
                return nullptr;
            };
            for (std::size_t track = 0; track < 3; ++track)
            {
                const StatsGrid::Row* const head = find(std::string(prefixes[track]) + "0");
                ASSERT_NE(head, nullptr) << track;
                for (std::size_t parent = 0; parent < 10; ++parent)
                {
                    const std::string label = std::string(prefixes[track]) + std::to_string(parent);
                    const StatsGrid::Row* const placed = find(label);
                    ASSERT_NE(placed, nullptr) << label;
                    EXPECT_FLOAT_EQ(placed->mY, head->mY) << label;
                    if (parent > 0)
                    {
                        EXPECT_GT(placed->mX, find(std::string(prefixes[track]) + std::to_string(parent - 1))->mX)
                            << label;
                    }
                    // The first child starts its parent's thinner line.
                    const StatsGrid::Row* const child = find(label + "c0");
                    ASSERT_NE(child, nullptr) << label;
                    EXPECT_LT(child->mY, placed->mY) << label;
                    EXPECT_FLOAT_EQ(child->mX, placed->mX) << label;
                }
            }
            // The ranking keeps twenty rows and sums the rest.
            EXPECT_NE(find("160 more"), nullptr) << right;
            EXPECT_NE(find("E0 0.30 ms 0 s ago"), nullptr) << right;
        }
    }

    TEST(ResourceStatsOverlay, shows_the_geometry_counts_below_the_bars)
    {
        Diagnostics::scopeRegistry().add(
            "gpu.cull", "test", 4, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu);
        Displays displays;
        for (int press = 0; press < 5; ++press)
            displays.press(osgGA::GUIEventAdapter::KEY_F3);
        ASSERT_EQ(displays.mProfiler->detail(), 1);
        const std::vector<std::string> labels = { "Geometry counts", "Static visible", "Static draws", "Static tested",
            "Dynamic", "Dynamic draws", "Shadow instances", "Shadow draws" };
        // The title, then each label with its value row.
        const auto table = [&] {
            const std::vector<std::string> rows = displays.rows();
            const auto first = std::find(rows.begin(), rows.end(), labels.front());
            if (rows.end() - first != 15)
                return std::pair(false, std::vector<std::string>());
            std::vector<std::string> values;
            for (std::size_t field = 1; field < labels.size(); ++field)
            {
                EXPECT_EQ(first[2 * field - 1], labels[field]);
                values.push_back(first[2 * field]);
            }
            return std::pair(true, values);
        };
        displays.mViewer->getFrameStamp()->setFrameNumber(5);
        ASSERT_TRUE(displays.update());
        const auto [placed, empty] = table();
        ASSERT_TRUE(placed);
        EXPECT_EQ(empty, std::vector<std::string>(7, "."));

        // Frame 2 is the newest counted frame.
        osg::Stats& stats = *displays.mViewer->getViewerStats();
        const std::pair<const char*, double> counts[] = { { "drawn_instances", 928 }, { "main_static", 37 },
            { "main_static_commands", 32 }, { "instances_tested", 347 }, { "main_dynamic", 891 },
            { "main_dynamic_commands", 89 }, { "shadow_instances", 1204 }, { "shadow_commands", 150 } };
        for (const auto& [name, value] : counts)
            stats.setAttribute(2, name, value);
        displays.mViewer->getFrameStamp()->setFrameNumber(6);
        const osg::Timer* const timer = osg::Timer::instance();
        ASSERT_TRUE(displays.update(timer->tick() + static_cast<osg::Timer_t>(0.1 / timer->getSecondsPerTick())));
        EXPECT_EQ(table().second, (std::vector<std::string>{ "37", "32", "347", "891", "89", "1204", "150" }));
    }

    TEST(ResourceStatsOverlay, writes_scope_times_for_the_stats_file)
    {
        Diagnostics::ScopeRegistry registry;
        const std::size_t main
            = registry.add("gpu.main", "test", 1, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu);
        const std::size_t input
            = registry.add("Input", "test", 2, Diagnostics::ScopeThread::Main, Diagnostics::ScopeKind::Cpu);
        registry.add("clockwork.cull", "test", 3, Diagnostics::ScopeThread::Main, Diagnostics::ScopeKind::Cpu);
        Diagnostics::TimingRow row;
        row.mScopes[main] = 350;
        row.mScopes[input] = 20;
        osg::ref_ptr<osg::Stats> stats = new osg::Stats("test");
        ScopeStats writer;
        writer.write(row, registry, *stats, 7);

        double value = 0;
        ASSERT_TRUE(stats->getAttribute(7, "gpu.main time taken", value));
        EXPECT_NEAR(value, 350e-6, 1e-9);
        // Classic scopes keep their own keys; idle scopes write nothing.
        EXPECT_FALSE(stats->getAttribute(7, "Input time taken", value));
        EXPECT_FALSE(stats->getAttribute(7, "clockwork.cull time taken", value));
        EXPECT_FALSE(stats->getAttribute(6, "gpu.main time taken", value));
    }
}
