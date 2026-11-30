#include "statsoverlay.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <optional>
#include <string>

#include <components/diagnostics/blackbox.hpp>
#include <components/diagnostics/scope.hpp>

#include <osg/Stats>
#include <osgText/Font>
#include <osgText/Glyph>
#include <osgUtil/Statistics>
#include <osgViewer/Viewer>

namespace Resource
{
    namespace
    {
        // osgViewer::StatsHandler::setUpScene's spacing and colours.
        constexpr float sMargin = 5;
        constexpr float sSpacing = 3;
        const osg::Vec4f sWhite(1.f, 1.f, 1.f, 1.f);
        const osg::Vec4f sYellow(1.f, 1.f, 0.f, 1.f);
        const osg::Vec4f sBackground(0.f, 0.f, 0.f, 0.3f);
        // Orange rows stay legible over a bright sky.
        const osg::Vec4f sDetailBackground(0.f, 0.f, 0.f, 0.6f);
        // Classic F4 shows its background opaque.
        const osg::Vec4f sResourceBackground(0.f, 0.f, 0.f, 1.f);

        // osgViewer::StatsHandler::setUpScene's camera and view tables.
        constexpr std::string_view sCameraSceneLabels[]
            = { "Camera", "", "Lights", "Bins", "Depth", "State graphs", "Imposters", "Drawables", "Sorted Drawables",
                  "Fast Drawables", "Vertices", "PrimitiveSets", "Points", "Lines", "Line strips", "Line loops",
                  "Triangles", "Tri. strips", "Tri. fans", "Quads", "Quad strips", "Polygons" };
        // Every frame the GPU scene counted holds this.
        constexpr std::string_view sDrawnInstances = "drawn_instances";
        // GPU scene counts per camera row; empty prints ".".
        constexpr std::string_view sCameraSceneCounts[]
            = { "view_lights", "", "", "", "", sDrawnInstances, "drawn_ordered", "", "drawn_vertices", "drawn_commands",
                  "", "", "", "", "drawn_triangles", "", "", "", "", "" };
        static_assert(std::size(sCameraSceneCounts) + 2 == std::size(sCameraSceneLabels));
        constexpr std::string_view sViewSceneLabels[] = { "View", " ", "Stateset", "Group", "Transform", "LOD",
            "Switch", "Geode", "Drawable", "Geometry", "Vertices", "Primitives" };

        // The classic displays' refresh periods, in milliseconds.
        constexpr double sFastPeriod = 50;
        constexpr double sCameraPeriod = 100;
        constexpr double sViewPeriod = 200;
        // The frame view relays out rarely; its blocks hold still.
        constexpr double sFramePeriod = 500;

        // setUpScene's frame rate graph, BlockDrawCallback's narrowest bar.
        constexpr float sFrameRateMax = 100;
        constexpr double sNarrowestBlock = 0.0002;

        // createTick: a tick per millisecond, every tenth taller.
        constexpr int sTicks = 100;
        constexpr float sTickHeight = 5;
        const osg::Vec4f sTickColour(1.f, 1.f, 1.f, 0.5f);

        // The main thread culls; the record thread records and submits.
        constexpr std::string_view sThreadingModel = "ThreadingModel: main thread plus record thread";

        struct ScopeEntry
        {
            std::string_view mScope;
            std::string_view mGroup;
            std::string_view mLabel;
        };

        // The only table of groups; labels fit thirteen cells.
        constexpr ScopeEntry sScopeTable[] = {
            { "Input", "Classic", "Input" },
            { "Sound", "Classic", "Sound" },
            { "LuaSync", "Classic", "LuaSync" },
            { "State", "Classic", "State" },
            { "Script", "Classic", "Script" },
            { "Mech", "Classic", "Mech" },
            { "Phys", "Classic", "Phys" },
            { " -Async", "Classic", " -Async" },
            { "World", "Classic", "World" },
            { "GUI", "Classic", "GUI" },
            { "Focus", "Classic", "Focus" },
            { "Lua", "Classic", "Lua" },
            { "update", "Classic", "Update" },
            { "clockwork.bolt", "Classic", " -Bolt" },
            { "clockwork.footprints", "Classic", " -Footprints" },
            { "clockwork.surface", "Classic", " -Surfaces" },
            { "cull", "Classic", "Cull" },
            { "draw", "Classic", "Draw" },
            { "gpu.shadow", "Shadows", "Cascades" },
            { "gpu.slots", "Shadows", "Slots" },
            { "gpu.slotmask", "Shadows", "Masks" },
            { "gpu.slotshade", "Shadows", "Slot pass" },
            { "gpu.worldfaces", "Shadows", "World" },
            { "gpu.farshadow", "Shadows", "Far map" },
            { "gpu.gisun", "Shadows", "GI sun map" },
            { "gpu.worldroom", "Shadows", "Room maps" },
            { "gpu.worldsoft", "Shadows", "World soft" },
            { "gpu.worldsoft.blur", "Shadows", "Soft blur" },
            { "clockwork.cull.cascades", "Shadows", "Sun cull" },
            { "gpu.clusters", "Lights", "Clusters" },
            { "gpu.lightcull", "Lights", "Assign" },
            { "gpu.lightbound", "Lights", "Bound" },
            { "gpu.lightcull.reflection", "Lights", "Reflect" },
            { "gpu.lightcull.views", "Lights", "Views" },
            { "gpu.actor", "Lights", "Actor GI" },
            { "gpu.bounce", "Lights", "GI bounce" },
            { "gpu.bounce.voxels", "Lights", "GI voxels" },
            { "gpu.bounce.blur", "Lights", "GI blur + AO" },
            { "gpu.prepass.seed", "Depth", "Seed" },
            { "gpu.prepass.rest", "Depth", "Prepass" },
            { "gpu.hiz", "Depth", "Hi-Z" },
            { "gpu.cull.resolve", "Depth", "Resolve" },
            { "gpu.cull", "Geometry", "GPU cull" },
            { "gpu.cull.reasons", "Geometry", "Reasons" },
            { "gpu.commands", "Geometry", "Commands" },
            { "gpu.palette", "Geometry", "Palette" },
            { "gpu.skin", "Geometry", "Skin" },
            { "gpu.particles", "Geometry", "Particles" },
            { "gpu.particle.simulation", "Geometry", "Particle sim" },
            { "gpu.particle.views", "Geometry", "Particle view" },
            { "gpu.ray", "Geometry", "Rays" },
            { "gpu.sky", "Passes", "Sky" },
            { "gpu.ripples", "Passes", "Ripples" },
            { "gpu.reflection", "Passes", "Reflect" },
            { "gpu.reflection.query", "Passes", "Reflect query" },
            { "gpu.reflection.suppress", "Passes", "Reflect skip" },
            { "gpu.reflection.rect", "Passes", "Reflect rect" },
            { "gpu.views", "Passes", "Views" },
            { "gpu.blits", "Passes", "Blits" },
            { "gpu.ambient", "Passes", "Ambient" },
            { "gpu.ambient.blur", "Passes", "AO blur" },
            { "gpu.bounce.table", "Passes", " GI points" },
            { "gpu.bounce.trace", "Passes", " GI trace" },
            { "gpu.bounce.texel", "Passes", " Texels + AO" },
            { "gpu.main", "Passes", "Main" },
            { "gpu.main.opaque", "Passes", " Opaque" },
            { "gpu.main.split", "Passes", " Split" },
            { "gpu.main.blend", "Passes", " Blend" },
            { "gpu.main.blend.stream", "Passes", " Blend stream" },
            { "gpu.main.layers", "Passes", " Layers" },
            { "gpu.main.final", "Passes", " Resolve" },
            { "gpu.sun", "Passes", "Sun" },
            { "gpu.fog.bounds", "Passes", "Fog bounds" },
            { "gpu.fog.fill", "Passes", "Fog fill" },
            { "gpu.fog.integrate", "Passes", "Fog" },
            { "gpu.fog.spread", "Passes", "Fog spread" },
            { "gpu.layerlight", "Passes", "Lit vol" },
            { "gpu.precipitation", "Passes", "Rain" },
            { "gpu.postdepth", "Passes", "Post dep" },
            { "gpu.firstperson", "Passes", "1st pers" },
            { "gpu.distortion", "Passes", "Distort" },
            { "gpu.debug", "Passes", "Debug" },
            { "gpu.composite", "Passes", "Comp map" },
            { "gpu.bloom", "Passes", "Bloom" },
            { "gpu.post", "Passes", "Post in" },
            { "gpu.post.internal_distortion", "Passes", "Post distort" },
            { "gpu.tonemap", "Passes", "Tone map" },
            { "gpu.present", "Passes", "Output" },
            { "gpu.gui", "Passes", "GUI" },
            { "gpu.stats", "Passes", "Stats" },
            { "gpu.gaps", "Passes", "Gaps" },
            // The Cull row above the groups shows it.
            { "clockwork.cull", "Total", "Cull" },
            { "clockwork.seal", "Threads", "Seal" },
            { "clockwork.packet", "Threads", "Packet" },
            { "clockwork.acquire", "Threads", "Acquire" },
            { "device/frame/begin", "Threads", "Begin" },
            { "device/frame/poll", "Threads", "Poll" },
            { "clockwork.record", "Threads", "Record" },
            { "clockwork.scene", "Threads", "Scene" },
            { "clockwork.scene.upload", "Threads", " Upload" },
            { "clockwork.scene.dynamic", "Threads", " Dynamic" },
            { "clockwork.scene.order", "Threads", " Order" },
            { "clockwork.scene.composite", "Threads", " Compose" },
            { "clockwork.draw", "Threads", "Draw rec" },
            { "clockwork.reflection.probe", "Threads", "Reflect probe" },
            { "clockwork.submit", "Threads", "Submit" },
            { "device/frame/submit", "Threads", " Queue" },
            { "clockwork.present", "Threads", "Present" },
            { "clockwork.gpu_begin", "Threads", "GPU in" },
            { "clockwork.latency", "Threads", "Latency" },
            { "clockwork.gate", "Threads", "Gate" },
            { "clockwork.wait", "Threads", "Wait" },
            { "clockwork.display", "Threads", "Display" },
            { "clockwork.interval", "Threads", "Interval" },
            { "clockwork.interval.display", "Threads", "Scanout" },
            { "clockwork.readback", "Threads", "Readback" },
            { "clockwork.dump", "Threads", "Dump" },
            { "clockwork.video", "Threads", "Video" },
            { "capture.arena", "Threads", "Arena" },
        };

        // Names and text colours by StatsTrack, None last.
        constexpr std::string_view sTrackNames[] = { "GPU", "Record", "Main", "" };
        const osg::Vec4f sTrackColours[]
            = { osg::Vec4f(1.f, 0.5f, 0.f, 1.f), sYellow, osg::Vec4f(0.f, 1.f, 1.f, 1.f), sWhite };
        const osg::Vec4f sWaitColour(0.3f, 0.3f, 0.3f, 1.f);
        constexpr float sBlockAlpha = 0.9f;
        // Units between neighbouring blocks.
        constexpr float sBlockGap = 1.f;
        // Heights in characters: first line, nested lines, gaps.
        constexpr float sTrackHeight = 1.5f;
        constexpr float sNestHeight = 1.25f;
        constexpr float sTrackGap = 0.9f;
        constexpr float sSectionGap = 1.f;
        // Ranking and counter rows step this many characters.
        constexpr float sRowStep = 1.3f;
        // Units between a track's lines.
        constexpr float sLineGap = 3.f;
        // Text baselines sit this far above a line's bottom.
        constexpr float sDescent = 0.25f;
        constexpr std::size_t sTrackLines = 3;
        // A child may end this late, in microseconds.
        constexpr float sNestSlack = 4.f;
        constexpr std::size_t sRanked = 20;
        constexpr std::size_t sLabelCells = 13;
        constexpr std::size_t sRankingCells = 28;
        constexpr std::size_t sEventCells = 30;
        // Events cheaper than this, in microseconds, stay off.
        constexpr float sEventFloor = 20.f;
        // Tracks take scopes run in most frames, with hysteresis.
        constexpr float sTrackEnter = 0.6f;
        constexpr float sTrackLeave = 0.4f;

        // Builds one row of text without allocating.
        class TextLine
        {
        public:
            TextLine& add(std::string_view text)
            {
                const std::size_t length = std::min(text.size(), mText.size() - mSize);
                std::copy_n(text.begin(), length, mText.begin() + static_cast<std::ptrdiff_t>(mSize));
                mSize += length;
                return *this;
            }

            TextLine& add(double value, int decimals)
            {
                const std::to_chars_result result = std::to_chars(
                    mText.data() + mSize, mText.data() + mText.size(), value, std::chars_format::fixed, decimals);
                if (result.ec == std::errc())
                    mSize = static_cast<std::size_t>(result.ptr - mText.data());
                return *this;
            }

            std::string_view view() const { return std::string_view(mText.data(), mSize); }

        private:
            std::array<char, StatsGrid::sColumns> mText{};
            std::size_t mSize = 0;
        };

        /// @return Zero for no values.
        float median(std::span<float> values)
        {
            if (values.empty())
                return 0;
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            return *middle;
        }

        struct CountField
        {
            std::string_view mLabel;
            std::string_view mName;
        };

        // The detail level's counters, main view first.
        constexpr CountField sCountFields[] = {
            { "Static visible", "main_static" },
            { "Static draws", "main_static_commands" },
            { "Static tested", "instances_tested" },
            { "Dynamic", "main_dynamic" },
            { "Dynamic draws", "main_dynamic_commands" },
            { "Shadow instances", "shadow_instances" },
            { "Shadow draws", "shadow_commands" },
        };

        /// @return The frame, when none holds the name.
        unsigned newestFrame(const osg::Stats& stats, std::string_view name, unsigned frame)
        {
            const std::string key(name);
            double value = 0;
            const unsigned earliest = stats.getEarliestFrameNumber();
            for (unsigned candidate = frame; candidate >= earliest && candidate <= frame; --candidate)
                if (stats.getAttribute(candidate, key, value))
                    return candidate;
            return frame;
        }

        std::pair<double, double> viewSceneValues(osgUtil::StatsVisitor& visitor, std::size_t index)
        {
            const auto primitives = [](osgUtil::Statistics& stats) {
                unsigned total = 0;
                for (auto entry = stats.GetPrimitivesBegin(); entry != stats.GetPrimitivesEnd(); ++entry)
                    total += entry->second;
                return total;
            };
            const auto pair = [](auto unique, auto instanced) {
                return std::pair(static_cast<double>(unique), static_cast<double>(instanced));
            };
            switch (index)
            {
                case 0:
                    return pair(visitor._statesetSet.size(), visitor._numInstancedStateSet);
                case 1:
                    return pair(visitor._groupSet.size(), visitor._numInstancedGroup);
                case 2:
                    return pair(visitor._transformSet.size(), visitor._numInstancedTransform);
                case 3:
                    return pair(visitor._lodSet.size(), visitor._numInstancedLOD);
                case 4:
                    return pair(visitor._switchSet.size(), visitor._numInstancedSwitch);
                case 5:
                    return pair(visitor._geodeSet.size(), visitor._numInstancedGeode);
                case 6:
                    return pair(visitor._drawableSet.size(), visitor._numInstancedDrawable);
                case 7:
                    return pair(visitor._geometrySet.size(), visitor._numInstancedGeometry);
                case 8:
                    return pair(visitor._uniqueStats._vertexCount, visitor._instancedStats._vertexCount);
                default:
                    return pair(primitives(visitor._uniqueStats), primitives(visitor._instancedStats));
            }
        }

        // A grid, its layout and the text cell width.
        struct TextGrid
        {
            StatsGrid& mGrid;
            const ProfilerLayout& mLayout;
            float mAdvance;
        };

        bool onTrack(const FrameScope& scope)
        {
            return scope.mTrack != StatsTrack::None && !scope.mEvent;
        }

        std::uint32_t trackColour(StatsTrack track)
        {
            return packColour(sTrackColours[static_cast<std::size_t>(track)]);
        }

        // Nesting from begin and end, one track at a time.
        class Nesting
        {
        public:
            void reset() { mDepth = 0; }

            /// @return The span's depth below its open parents.
            std::size_t enter(float begin, float end, std::size_t id = 0)
            {
                const float slack = std::min(sNestSlack, 0.25f * (end - begin));
                while (mDepth > 0 && !(begin < mOpen[mDepth - 1].mEnd && end <= mOpen[mDepth - 1].mEnd + slack))
                    --mDepth;
                const std::size_t depth = mDepth;
                if (mDepth < mOpen.size())
                    mOpen[mDepth++] = Open{ end, id };
                return depth;
            }

            /// The parent of the span just entered at depth.
            std::size_t parent(std::size_t depth) const { return mOpen[depth - 1].mId; }

        private:
            struct Open
            {
                float mEnd = 0;
                std::size_t mId = 0;
            };

            std::array<Open, 16> mOpen{};
            std::size_t mDepth = 0;
        };

        /// @return The bottom edge and the width in milliseconds.
        std::pair<float, double> addTracks(
            const TextGrid& text, float top, float end, std::span<const FrameScope> scopes)
        {
            const float size = text.mLayout.mCharacterSize;
            const float left = text.mLayout.mStartBlocks;
            constexpr StatsLayer layer = StatsLayer::Profiler;
            // Top-level time per track sets one shared scale.
            std::array<float, std::size(sTrackNames)> totals{};
            std::array<std::size_t, std::size(sTrackNames)> lines{};
            Nesting nesting;
            StatsTrack track = StatsTrack::None;
            for (const FrameScope& scope : scopes)
            {
                if (!onTrack(scope))
                    continue;
                if (std::exchange(track, scope.mTrack) != scope.mTrack)
                    nesting.reset();
                const std::size_t depth = nesting.enter(scope.mBegin, scope.mEnd);
                const auto index = static_cast<std::size_t>(track);
                if (depth == 0)
                    totals[index] += scope.mP50;
                lines[index] = std::max(lines[index], std::min(depth, sTrackLines - 1) + 1);
            }
            const double milliseconds
                = std::max(1.0, std::ceil(*std::max_element(totals.begin(), totals.end()) / 1000.0));
            const auto unitsPerUs = static_cast<float>((end - left) / (milliseconds * 1000));

            // One line per depth, the first one taller.
            const auto lineBottom = [&](float trackTop, std::size_t depth) {
                return trackTop - sTrackHeight * size - static_cast<float>(depth) * (sNestHeight * size + sLineGap);
            };
            // Text sits centred in its line.
            const auto baseline = [&](float bottom, std::size_t depth) {
                return bottom + ((depth == 0 ? sTrackHeight : sNestHeight) - 1) * size / 2 + sDescent * size;
            };
            float y = top;
            float trackTop = top;
            std::array<float, sTrackLines + 1> cursor{};
            std::array<float, sTrackLines + 1> limit{};
            std::size_t shade = 0;
            track = StatsTrack::None;
            for (const FrameScope& scope : scopes)
            {
                if (!onTrack(scope))
                    continue;
                const auto index = static_cast<std::size_t>(scope.mTrack);
                if (std::exchange(track, scope.mTrack) != scope.mTrack)
                {
                    trackTop = y;
                    y = lineBottom(trackTop, lines[index] - 1) - sTrackGap * size;
                    nesting.reset();
                    cursor.fill(left);
                    limit.fill(end);
                    text.mGrid.addRow(text.mLayout.mLeft, baseline(lineBottom(trackTop, 0), 0), trackColour(track),
                        layer, sTrackNames[index]);
                }
                // Children pack from their parent's left edge.
                const std::size_t depth = nesting.enter(scope.mBegin, scope.mEnd);
                if (depth >= sTrackLines)
                    continue;
                const float x = std::min(cursor[depth], limit[depth]);
                const float width = std::min(scope.mP50 * unitsPerUs, limit[depth] - x);
                cursor[depth] = x + width;
                cursor[depth + 1] = x;
                limit[depth + 1] = x + width;
                if (width <= 0)
                    continue;
                const float bottom = lineBottom(trackTop, depth);
                const float height = (depth == 0 ? sTrackHeight : sNestHeight) * size;
                // Alternate shades split neighbours; waits stay grey.
                osg::Vec4f colour
                    = scope.mWait ? sWaitColour : sTrackColours[index] * (++shade % 2 == 0 ? 0.55f : 0.4f);
                colour.a() = sBlockAlpha;
                text.mGrid.addRect(x, bottom, x + width - sBlockGap, bottom + height, packColour(colour), layer);
                // Labels only; the ranking carries the times.
                if (width / text.mAdvance - 1 > static_cast<float>(scope.mLabel.size()))
                    text.mGrid.addRow(
                        x + text.mAdvance / 2, baseline(bottom, depth), packColour(sWhite), layer, scope.mLabel);
            }
            return { y, milliseconds };
        }

        // Newest first, as many as the width holds.
        void addEvents(
            const TextGrid& text, float y, float end, double milliseconds, std::span<const FrameScope> scopes)
        {
            constexpr StatsLayer layer = StatsLayer::Profiler;
            const float left = text.mLayout.mStartBlocks;
            text.mGrid.addRow(text.mLayout.mLeft, y, packColour(sWhite), layer, "Events");
            TextLine scale;
            scale.add("Track width ").add(milliseconds, 0).add(" ms");
            const auto scaleCells = static_cast<float>(scale.view().size());
            text.mGrid.addRow(end - scaleCells * text.mAdvance, y, packColour(sWhite), layer, scale.view());
            const auto fits
                = static_cast<std::size_t>(std::max(0.f, (end - left) / text.mAdvance - scaleCells) / sEventCells);
            std::array<const FrameScope*, 8> events{};
            std::size_t count = 0;
            for (const FrameScope& scope : scopes)
            {
                if (!scope.mEvent || scope.mLast < sEventFloor)
                    continue;
                std::size_t at = std::min(count, events.size());
                for (; at > 0 && events[at - 1]->mAge > scope.mAge; --at)
                    if (at < events.size())
                        events[at] = events[at - 1];
                if (at < events.size())
                    events[at] = &scope;
                count = std::min(count + 1, events.size());
            }
            for (std::size_t event = 0; event < std::min(count, fits); ++event)
            {
                const FrameScope& scope = *events[event];
                TextLine entry;
                entry.add(scope.mLabel.substr(0, sLabelCells)).add(" ").add(scope.mLast / 1000, 2).add(" ms ");
                entry.add(std::floor(scope.mAge), 0).add(" s ago");
                text.mGrid.addRow(left + static_cast<float>(event * sEventCells) * text.mAdvance, y,
                    trackColour(scope.mTrack), layer, entry.view());
            }
        }

        /// @return The bottom edge.
        float addRanking(const TextGrid& text, float y, std::span<const FrameScope> scopes)
        {
            constexpr StatsLayer layer = StatsLayer::Profiler;
            const float size = text.mLayout.mCharacterSize;
            StatsGrid& grid = text.mGrid;
            const std::size_t header = grid.addRow(text.mLayout.mLeft, y, packColour(sWhite), layer, "Own time");
            grid.write(header, sLabelCells + 1, "p50 ms");
            grid.write(header, sLabelCells + 9, "p95 ms");
            y -= (sRowStep - 1) * size / 2;
            std::array<const FrameScope*, sRanked> ranked{};
            std::size_t count = 0;
            float rest = 0;
            std::size_t restCount = 0;
            for (const FrameScope& scope : scopes)
            {
                if (scope.mEvent || scope.mWait || scope.mOwnP50 <= 0)
                    continue;
                const FrameScope* dropped = &scope;
                if (count < ranked.size() || ranked.back()->mOwnP50 < scope.mOwnP50)
                {
                    dropped = count == ranked.size() ? ranked.back() : nullptr;
                    std::size_t at = std::min(count, ranked.size() - 1);
                    for (; at > 0 && ranked[at - 1]->mOwnP50 < scope.mOwnP50; --at)
                        ranked[at] = ranked[at - 1];
                    ranked[at] = &scope;
                    count = std::min(count + 1, ranked.size());
                }
                if (dropped == nullptr)
                    continue;
                rest += dropped->mOwnP50;
                ++restCount;
            }
            for (std::size_t rank = 0; rank < sRanked; ++rank)
            {
                y -= sRowStep * size;
                if (rank >= count)
                    continue;
                const FrameScope& scope = *ranked[rank];
                // The track's colour names the track.
                const std::size_t row = grid.addRow(
                    text.mLayout.mLeft, y, trackColour(scope.mTrack), layer, scope.mLabel.substr(0, sLabelCells));
                grid.writeValue(row, sLabelCells + 1, scope.mOwnP50 / 1000, 2, 6, 8);
                grid.writeValue(row, sLabelCells + 9, scope.mOwnP95 / 1000, 2, 6);
            }
            y -= (sRowStep + 0.5f) * size;
            TextLine more;
            more.add(static_cast<double>(restCount), 0).add(" more");
            const std::size_t row = grid.addRow(text.mLayout.mLeft, y, packColour(sWhite), layer, more.view());
            grid.writeValue(row, sLabelCells + 1, rest / 1000, 2, 6);
            return y - sDescent * size;
        }
    }

    StatsProjection profilerProjection(const ProfilerLayout& layout, int width, int height)
    {
        const float w = static_cast<float>(width);
        const float h = static_cast<float>(height);
        // osgViewer::StatsHandler::setWindowSize keeps the height when wide.
        if (h * layout.mWidth <= w * layout.mHeight)
            return StatsProjection{ 0.f, 0.f, h / layout.mHeight };
        return StatsProjection{ 0.f, layout.mHeight - h * layout.mWidth / w, w / layout.mWidth };
    }

    StatsProjection resourceProjection(const ResourceLayout& layout, int width, int height)
    {
        const float w = static_cast<float>(width);
        const float h = static_cast<float>(height);
        // Resource::StatsHandler::setWindowSize anchors the right edge.
        if (h * layout.mWidth <= w * layout.mHeight)
            return StatsProjection{ layout.mWidth - w * layout.mHeight / h, 0.f, h / layout.mHeight };
        return StatsProjection{ 0.f, layout.mHeight - h * layout.mWidth / w, w / layout.mWidth };
    }

    double blockUnits(const ProfilerLayout& layout, double seconds)
    {
        return seconds * layout.mBlockMultiplier;
    }

    StatsScopeGroup statsScopeGroup(std::string_view scope)
    {
        for (const ScopeEntry& entry : sScopeTable)
            if (entry.mScope == scope)
                return StatsScopeGroup{ entry.mGroup, entry.mLabel };
        return StatsScopeGroup{ "Other", scope };
    }

    FramePlacement layOutFrame(StatsGrid& grid, const ProfilerLayout& layout, float top, float right, float advance,
        std::span<FrameScope> scopes)
    {
        std::sort(scopes.begin(), scopes.end(), [](const FrameScope& a, const FrameScope& b) {
            if (a.mTrack != b.mTrack)
                return a.mTrack < b.mTrack;
            if (a.mBegin != b.mBegin)
                return a.mBegin < b.mBegin;
            return a.mEnd > b.mEnd;
        });
        const TextGrid text{ grid, layout, advance };
        const float end = right - 2 * sMargin;
        const float size = layout.mCharacterSize;
        const auto [bottom, milliseconds] = addTracks(text, top, end, scopes);
        const float events = bottom - (sSectionGap - sTrackGap + 1) * size;
        addEvents(text, events, end, milliseconds, scopes);
        const float ranking = events - (sSectionGap + 1) * size;
        return FramePlacement{ ranking, addRanking(text, ranking, scopes) };
    }

    std::uint32_t packColour(const osg::Vec4f& colour)
    {
        std::uint32_t packed = 0;
        for (int channel = 0; channel < 4; ++channel)
        {
            const float value = std::clamp(colour[channel], 0.f, 1.f);
            packed |= static_cast<std::uint32_t>(std::lround(value * 255.f)) << (8 * channel);
        }
        return packed;
    }

    StatsAtlas bakeStatsAtlas(osgText::Font& font, int pixels)
    {
        struct Placed
        {
            const osgText::Glyph* mGlyph = nullptr;
            int mLeft = 0;
            int mBottom = 0;
        };
        std::array<Placed, static_cast<std::size_t>(StatsAtlas::sColumns) * StatsAtlas::sRows> placed{};
        int ascent = 0;
        int descent = 0;
        int left = 0;
        int right = 0;
        float advance = 0;
        const osgText::FontResolution resolution(pixels, pixels);
        for (unsigned code = 32; code < 128; ++code)
        {
            const osgText::Glyph* const glyph = font.getGlyph(resolution, code);
            if (glyph == nullptr)
                continue;
            // Metrics are fractions of the raster's height.
            const int rasterHeight = glyph->getFontResolution().second;
            const float scale = static_cast<float>(rasterHeight > 0 ? rasterHeight : pixels);
            Placed& entry = placed[code - 32];
            entry.mGlyph = glyph;
            entry.mLeft = static_cast<int>(std::lround(glyph->getHorizontalBearing().x() * scale));
            entry.mBottom = static_cast<int>(std::lround(glyph->getHorizontalBearing().y() * scale));
            ascent = std::max(ascent, entry.mBottom + glyph->t());
            descent = std::max(descent, -entry.mBottom);
            left = std::min(left, entry.mLeft);
            right = std::max(right, entry.mLeft + glyph->s());
            advance = std::max(advance, glyph->getHorizontalAdvance() * scale);
        }

        StatsAtlas atlas;
        atlas.mPixels = pixels;
        atlas.mAdvance = advance;
        atlas.mAscent = ascent;
        atlas.mPad = -left;
        atlas.mCellWidth = std::max(right, static_cast<int>(std::ceil(advance))) - left;
        atlas.mCellHeight = ascent + descent;
        const int width = atlas.mCellWidth * StatsAtlas::sColumns;
        const int height = atlas.mCellHeight * StatsAtlas::sRows;
        atlas.mImage = new osg::Image;
        atlas.mImage->allocateImage(std::max(width, 1), std::max(height, 1), 1, GL_LUMINANCE, GL_UNSIGNED_BYTE);
        std::fill_n(atlas.mImage->data(), atlas.mImage->getTotalSizeInBytes(), 0);
        for (std::size_t index = 0; index < placed.size(); ++index)
        {
            const Placed& entry = placed[index];
            if (entry.mGlyph == nullptr)
                continue;
            const int cellX = static_cast<int>(index) % StatsAtlas::sColumns * atlas.mCellWidth;
            const int cellY = static_cast<int>(index) / StatsAtlas::sColumns * atlas.mCellHeight;
            // Glyph rows run bottom up from the baseline offset.
            for (int row = 0; row < entry.mGlyph->t(); ++row)
            {
                const int y = cellY + ascent - 1 - (entry.mBottom + row);
                if (y < cellY || y >= cellY + atlas.mCellHeight)
                    continue;
                const unsigned char* const source = entry.mGlyph->data(0, row);
                unsigned char* const target = atlas.mImage->data(cellX + atlas.mPad + entry.mLeft, y);
                std::copy_n(source, entry.mGlyph->s(), target);
            }
        }
        return atlas;
    }

    void StatsGrid::clear()
    {
        std::fill_n(mCells.begin(), mUsedRows * sColumns, ' ');
        mUsedRows = 0;
        mUsedRects = 0;
        ++mVersion;
    }

    std::size_t StatsGrid::addRow(float x, float y, std::uint32_t colour, StatsLayer layer, std::string_view text)
    {
        if (mUsedRows == sRows)
            return sRows;
        const std::size_t index = mUsedRows++;
        mRows[index] = Row{ x, y, colour, layer };
        std::fill_n(mCells.begin() + index * sColumns, sColumns, ' ');
        write(index, 0, text);
        ++mVersion;
        return index;
    }

    std::size_t StatsGrid::addRect(float left, float bottom, float right, float top, std::uint32_t colour,
        StatsLayer layer, StatsFill fill, std::size_t index)
    {
        if (mUsedRects == sRects)
            return sRects;
        const std::uint32_t kind = static_cast<std::uint32_t>(layer) << 8 | static_cast<std::uint32_t>(fill) << 16
            | static_cast<std::uint32_t>(index & 0xff) << 24;
        mRects[mUsedRects] = StatsQuad{ { left, bottom, right, top }, colour, kind };
        ++mVersion;
        return mUsedRects++;
    }

    void StatsGrid::setRect(std::size_t rect, float left, float bottom, float right, float top)
    {
        if (rect >= mUsedRects)
            return;
        std::copy_n(std::begin({ left, bottom, right, top }), 4, mRects[rect].mRect);
        ++mVersion;
    }

    void StatsGrid::write(std::size_t row, std::size_t column, std::string_view text, std::size_t width)
    {
        if (row >= mUsedRows || column >= sColumns)
            return;
        char* const cells = mCells.data() + row * sColumns;
        const std::size_t end = width == 0 ? sColumns : std::min(sColumns, column + width);
        const std::size_t length = std::min(text.size(), end - column);
        bool changed = !std::equal(text.begin(), text.begin() + length, cells + column);
        std::copy_n(text.begin(), length, cells + column);
        for (std::size_t cell = column + length; cell < end; ++cell)
        {
            changed = changed || cells[cell] != ' ';
            cells[cell] = ' ';
        }
        if (changed)
            ++mVersion;
    }

    void StatsGrid::writeValue(
        std::size_t row, std::size_t column, double value, int decimals, std::size_t minWidth, std::size_t width)
    {
        std::array<char, 64> text;
        constexpr std::size_t maxPad = 16;
        const std::to_chars_result result
            = std::to_chars(text.data() + maxPad, text.data() + text.size(), value, std::chars_format::fixed, decimals);
        if (result.ec != std::errc())
        {
            write(row, column, ".", width);
            return;
        }
        const auto length = static_cast<std::size_t>(result.ptr - text.data()) - maxPad;
        const std::size_t pad = std::min(minWidth > length ? minWidth - length : 0, maxPad);
        std::fill_n(text.data() + maxPad - pad, pad, ' ');
        write(row, column, std::string_view(text.data() + maxPad - pad, pad + length), width);
    }

    std::size_t StatsGrid::quadCount() const
    {
        const auto glyphs = std::count_if(mCells.begin(), mCells.begin() + mUsedRows * sColumns,
            [](char cell) { return cell != ' ' && cell != '\0'; });
        return mUsedRects + static_cast<std::size_t>(glyphs);
    }

    void StatsGrid::writeQuads(std::span<StatsQuad> out, float advance) const
    {
        std::size_t next = 0;
        for (std::size_t rect = 0; rect < mUsedRects && next < out.size(); ++rect)
            out[next++] = mRects[rect];
        for (std::size_t row = 0; row < mUsedRows; ++row)
        {
            const Row& line = mRows[row];
            const std::uint32_t layer = static_cast<std::uint32_t>(line.mLayer) << 8;
            for (std::size_t column = 0; column < sColumns && next < out.size(); ++column)
            {
                const char code = mCells[row * sColumns + column];
                if (code == ' ' || code == '\0')
                    continue;
                const float x = line.mX + static_cast<float>(column) * advance;
                out[next++] = StatsQuad{ { x, line.mY, 0.f, 0.f }, line.mColour,
                    static_cast<std::uint32_t>(static_cast<unsigned char>(code)) | layer };
            }
        }
    }

    void ScopeStats::write(const Diagnostics::TimingRow& row, const Diagnostics::ScopeRegistry& registry,
        osg::Stats& stats, unsigned frame)
    {
        if (registry.count() != mKeys.size())
        {
            const std::vector<Diagnostics::ScopeRecord> scopes = registry.scopes();
            for (std::size_t slot = mKeys.size(); slot < scopes.size(); ++slot)
                mKeys.push_back(statsScopeGroup(scopes[slot].mName).mGroup == "Classic"
                        ? std::string()
                        : scopes[slot].mName + " time taken");
        }
        for (std::size_t slot = 0; slot < std::min(mKeys.size(), row.mScopes.size()); ++slot)
            if (!mKeys[slot].empty() && row.mScopes[slot] > 0)
                stats.setAttribute(frame, mKeys[slot], row.mScopes[slot] * 1e-6);
    }

    void StatsRings::setStep(unsigned frame, float units)
    {
        const std::size_t word = stepWord(frame);
        mWords[word] = frame;
        mWords[word + 1] = std::bit_cast<std::uint32_t>(units);
    }

    void StatsRings::setBlock(std::size_t row, unsigned frame, float begin, float end, float top)
    {
        if (row >= sRows)
            return;
        const std::size_t word = blockWord(row, frame);
        mWords[word] = frame;
        mWords[word + 1] = std::bit_cast<std::uint32_t>(begin);
        mWords[word + 2] = std::bit_cast<std::uint32_t>(end);
        mWords[word + 3] = std::bit_cast<std::uint32_t>(top);
    }

    void StatsRings::pushSamples(std::span<const float> fractions)
    {
        for (std::size_t series = 0; series < std::min(fractions.size(), sSeries); ++series)
            mWords[sampleWord(series, mSamples)] = std::bit_cast<std::uint32_t>(fractions[series]);
        ++mSamples;
    }

    bool StatsOverlay::update(const Profiler& profiler, const StatsHandler& resources, osgViewer::Viewer& viewer,
        int width, int height, osg::Timer_t now)
    {
        const int level = profiler.level();
        const std::size_t page = resources.page();
        if (level == 0 && page == 0)
        {
            if (mLevel != 0 || mPage != 0)
            {
                mGrid.clear();
                mSlots.clear();
            }
            mLevel = 0;
            mPage = 0;
            return false;
        }
        if (width != mWidth || height != mHeight)
        {
            mWidth = width;
            mHeight = height;
            mProjections[static_cast<std::size_t>(StatsLayer::Profiler)]
                = profilerProjection(profiler.layout(), width, height);
            mProjections[static_cast<std::size_t>(StatsLayer::Resources)]
                = resourceProjection(resourceLayout(), width, height);
            const int pixels = static_cast<int>(std::lround(profiler.layout().mCharacterSize
                * mProjections[static_cast<std::size_t>(StatsLayer::Profiler)].mScale));
            if (pixels != mAtlas.mPixels)
            {
                osg::ref_ptr<osgText::Font> font = profiler.font();
                if (font == nullptr)
                    font = osgText::Font::getDefaultFont();
                mAtlas = bakeStatsAtlas(*font, std::max(pixels, 1));
                ++mAtlasVersion;
            }
            mStale = true;
        }
        const int detail = profiler.detail();
        // A scope registers the first time it runs.
        const std::size_t registered = detail > 0 ? Diagnostics::scopeRegistry().count() : mRegistered;
        mNow = now;
        if (mStale || level != mLevel || page != mPage || detail != mDetail || registered != mRegistered)
        {
            if (detail > 0 && mDetail == 0)
            {
                constexpr float none = std::numeric_limits<float>::quiet_NaN();
                mScopeTimes.assign(sWindow * Diagnostics::sMaxScopes, none);
                mScopeBegins.assign(sWindow * Diagnostics::sMaxScopes, none);
                mScopeEnds.assign(sWindow * Diagnostics::sMaxScopes, none);
                mScopeOwn.assign(sWindow * Diagnostics::sMaxScopes, none);
                mNested.assign(Diagnostics::sMaxScopes, 0.f);
                mNestOrder.reserve(Diagnostics::sMaxScopes);
                mLastCost.assign(Diagnostics::sMaxScopes, 0.f);
                mLastTick.assign(Diagnostics::sMaxScopes, 0);
            }
            mLevel = level;
            mPage = page;
            mDetail = detail;
            mRegistered = registered;
            mGrid.clear();
            mSlots.clear();
            if (mDetail > 0)
            {
                takeLines(profiler);
                readScopes();
                layOutDetail();
            }
            else if (mLevel > 0)
                layOutProfiler(profiler, viewer);
            if (mPage > 0)
                layOutResources(resources);
            mStale = false;
            mFast = 0;
            mCamera = 0;
            mView = 0;
            mFrameShown = now;
        }
        else if (mDetail > 0 && osg::Timer::instance()->delta_m(mFrameShown, now) > sFramePeriod)
        {
            // Tracks follow the window's medians.
            mGrid.clear();
            mSlots.clear();
            layOutDetail();
            if (mPage > 0)
                layOutResources(resources);
            mFast = 0;
            mFrameShown = now;
        }
        mFrame = viewer.getFrameStamp()->getFrameNumber();
        if (mLevel >= 2 && mRings.attached())
            sample(viewer);
        fill(viewer, now);
        return true;
    }

    void StatsOverlay::addSpan(StatsSeries series, unsigned frame, double begin, double end)
    {
        mSpans[static_cast<std::size_t>(series)][frame % sSpanHistory] = Span{ frame, begin, end, true };
    }

    void StatsOverlay::layOutProfiler(const Profiler& profiler, osgViewer::Viewer& viewer)
    {
        const ProfilerLayout layout = profiler.layout();
        const float size = layout.mCharacterSize;
        const float step = size * layout.mLineHeight;
        const std::uint32_t white = packColour(sWhite);
        const std::uint32_t yellow = packColour(sYellow);
        const std::uint32_t background = packColour(sBackground);
        constexpr StatsLayer layer = StatsLayer::Profiler;
        // osgViewer::StatsHandler::setUpScene, one camera with GPU times.
        osg::Vec2f pos(layout.mLeft, layout.mHeight - 24.f);

        const std::size_t rate = mGrid.addRow(pos.x(), pos.y(), white, layer, "Frame Rate: ");
        mSlots.push_back(Slot{ rate, 12, SlotKind::FrameRate, 0 });
        pos.y() -= step;

        takeLines(profiler);
        const std::size_t userLines = mFirstCamera - 2;
        const auto users = static_cast<float>(userLines);
        if (mLevel >= 2)
            mGrid.addRow(pos.x(), pos.y(), white, layer, sThreadingModel);
        pos.y() -= step;
        const float viewerTop = pos.y() + size;
        const float right = timelineRight();
        if (mLevel >= 2)
        {
            const float top = pos.y() + size + sMargin;
            const float height = (3.f + layout.mLineHeight * 3.f + layout.mLineHeight * users) * size + 2 * sMargin;
            mGrid.addRect(pos.x() - sMargin, top - height, pos.x() - sMargin + layout.mWidth - 2 * sMargin, top,
                background, layer);
        }
        for (std::size_t index = 0; index < mLines.size(); ++index)
        {
            if (mLevel >= 2)
            {
                const StatsLine& line = mLines[index];
                const std::string label = line.mLabel + ": ";
                const std::size_t row = mGrid.addRow(layout.mLeft, pos.y(), packColour(line.mTextColour), layer, label);
                if (!line.mTaken.empty())
                    mSlots.push_back(Slot{ row, label.size(), SlotKind::TimeLine, index });
                if (!line.mBegin.empty() && !line.mEnd.empty())
                    mGrid.addRect(layout.mStartBlocks, pos.y(), right, pos.y() + size * 0.8f,
                        packColour(line.mBarColour), layer, StatsFill::Blocks, index);
            }
            pos.y() -= step;
        }

        // The frame ticks, then the line graph below them.
        pos.y() += size;
        if (mLevel >= 2)
            addTimeline(pos.y(), viewerTop);
        pos.y() -= sSpacing + 2 * sMargin;
        const float graphHeight = 5 * size;
        const float graphWidth = layout.mWidth - 4 * sMargin;
        mGraph.clear();
        if (mLevel >= 2)
        {
            mGrid.addRect(pos.x() - sMargin, pos.y() - graphHeight - sMargin,
                pos.x() - sMargin + layout.mWidth - 2 * sMargin, pos.y() + sMargin, background, layer);
            // setUpScene's graph order: frame rate, Event, Update, users, camera.
            const auto series = [&](const osg::Vec4f& colour, GraphSeries source) {
                mGrid.addRect(pos.x(), pos.y() - graphHeight, pos.x() + graphWidth, pos.y(), packColour(colour), layer,
                    StatsFill::Graph, mGraph.size());
                mGraph.push_back(source);
            };
            series(sWhite, GraphSeries{ 0, false, sFrameRateMax });
            for (std::size_t index = userLines; index < mLines.size(); ++index)
            {
                if (index == mFirstCamera)
                    for (std::size_t user = 0; user < userLines; ++user)
                        if (mLines[user].mGraphMax > 0)
                            series(mLines[user].mGraphColour, GraphSeries{ user + 1, false, mLines[user].mGraphMax });
                const bool camera = index >= mFirstCamera;
                series(mLines[index].mGraphColour,
                    GraphSeries{ camera ? index - mFirstCamera : index + 1, camera, mLines[index].mGraphMax });
            }
            mFractions.reserve(mGraph.size());
        }
        pos.y() -= graphHeight + 2 * sMargin;

        pos.y() -= size + sSpacing + 2 * sMargin;
        const std::span<const std::string_view> cameraLabels = sCameraSceneLabels;
        const float cameraHeight = static_cast<float>(cameraLabels.size()) * size + 2 * sMargin;
        const auto block = [&](float width, float height) {
            const float top = pos.y() + size + sMargin;
            mGrid.addRect(pos.x() - sMargin, top - height, pos.x() - sMargin + width, top, background, layer);
        };
        if (mLevel >= 3)
        {
            block(10 * size + 2 * sMargin, cameraHeight);
            for (std::size_t line = 0; line < cameraLabels.size(); ++line)
                mGrid.addRow(pos.x(), pos.y() - static_cast<float>(line) * size, yellow, layer, cameraLabels[line]);
        }
        pos.x() += 10 * size + 2 * sMargin + sSpacing;
        if (mLevel >= 3)
        {
            block(5 * size + 2 * sMargin, cameraHeight);
            mGrid.addRow(pos.x(), pos.y(), white, layer, "#0");
            mGrid.addRow(pos.x(), pos.y() - size, white, layer, viewer.getCamera()->getName());
            for (std::size_t line = 2; line < cameraLabels.size(); ++line)
            {
                const std::size_t row = mGrid.addRow(pos.x(), pos.y() - static_cast<float>(line) * size, white, layer);
                mSlots.push_back(Slot{ row, 0, SlotKind::CameraScene, line - 2 });
            }
        }
        pos.x() += 5 * size + 2 * sMargin + sSpacing;

        if (mLevel < 4)
            return;
        const std::span<const std::string_view> viewLabels = sViewSceneLabels;
        const float viewHeight = static_cast<float>(viewLabels.size()) * size + 2 * sMargin;
        block(6 * size + 2 * sMargin, viewHeight);
        for (std::size_t line = 0; line < viewLabels.size(); ++line)
            mGrid.addRow(pos.x(), pos.y() - static_cast<float>(line) * size, yellow, layer, viewLabels[line]);
        pos.x() += 6 * size + 2 * sMargin + sSpacing;
        block(10 * size + 2 * sMargin, viewHeight);
        std::string title = "#0";
        if (!viewer.getName().empty())
            title += ": " + viewer.getName();
        mGrid.addRow(pos.x(), pos.y(), white, layer, title);
        mGrid.addRow(pos.x(), pos.y() - size, white, layer, "Unique   Instance");
        for (std::size_t line = 2; line < viewLabels.size(); ++line)
        {
            const std::size_t row = mGrid.addRow(pos.x(), pos.y() - static_cast<float>(line) * size, white, layer);
            mSlots.push_back(Slot{ row, 0, SlotKind::ViewScene, line - 2 });
        }
    }

    void StatsOverlay::takeLines(const Profiler& profiler)
    {
        mLayout = profiler.layout();
        mLines = profiler.timeLines();
        mFirstCamera = static_cast<std::size_t>(std::find_if(mLines.begin(), mLines.end(), [](const StatsLine& line) {
            return line.mCamera;
        }) - mLines.begin());
    }

    float StatsOverlay::timelineRight() const
    {
        const StatsProjection& projection = mProjections[static_cast<std::size_t>(StatsLayer::Profiler)];
        return projection.mX + static_cast<float>(mWidth) / projection.mScale;
    }

    void StatsOverlay::addTimeline(float base, float top)
    {
        const std::uint32_t colour = packColour(sTickColour);
        const float pixel = 1.f / mProjections[static_cast<std::size_t>(StatsLayer::Profiler)].mScale;
        // A line lights the column its x falls in.
        for (int tick = 0; tick < sTicks; ++tick)
        {
            const float x = mLayout.mStartBlocks + static_cast<float>(blockUnits(mLayout, tick * 0.001));
            const float height = tick % 10 == 0 ? 2 * sTickHeight : sTickHeight;
            mGrid.addRect(x - pixel / 2, base, x + pixel / 2, base + height, colour, StatsLayer::Profiler);
        }
        mGrid.addRect(
            mLayout.mStartBlocks, base, timelineRight(), top, colour, StatsLayer::Profiler, StatsFill::Markers);
    }

    void StatsOverlay::layOutDetail()
    {
        const float size = mLayout.mCharacterSize;
        const std::uint32_t white = packColour(sWhite);
        constexpr StatsLayer layer = StatsLayer::Profiler;
        const float right = timelineRight();
        osg::Vec2f pos(mLayout.mLeft, mLayout.mHeight - 24.f);
        const float top = pos.y() + size;
        const std::size_t background = mGrid.addRect(0, 0, 0, 0, packColour(sDetailBackground), layer);

        // Frame rate, then the classic totals the tracks divide.
        const std::size_t rate = mGrid.addRow(pos.x(), pos.y(), white, layer, "Frame Rate: ");
        mSlots.push_back(Slot{ rate, 12, SlotKind::FrameRate, 0 });
        const float advance = mAtlas.mAdvance / mProjections[static_cast<std::size_t>(layer)].mScale;
        float x = mLayout.mLeft + 22 * advance;
        for (std::size_t index = mFirstCamera; index < mLines.size(); ++index)
        {
            const StatsLine& line = mLines[index];
            TextLine label;
            label.add(line.mLabel).add(": ");
            const std::size_t row = mGrid.addRow(x, pos.y(), packColour(line.mTextColour), layer, label.view());
            mSlots.push_back(Slot{ row, label.view().size(), SlotKind::TimeLine, index });
            x += static_cast<float>(label.view().size() + 8) * advance;
        }
        pos.y() -= size * (mLayout.mLineHeight + sTrackGap);

        measureScopes();
        const FramePlacement placed = layOutFrame(mGrid, mLayout, pos.y() + size, right, advance, mFrameScopes);

        // Counters sit right of the ranking, at its header.
        pos.x() = mLayout.mLeft + static_cast<float>(sRankingCells + 4) * advance;
        pos.y() = placed.mRanking;
        const float step = sRowStep * size;
        const float tableTop = pos.y() + size + sMargin;
        const float tableHeight = static_cast<float>(std::size(sCountFields)) * step + size + 2 * sMargin;
        const float labelsWidth = 10 * size + 2 * sMargin;
        const std::uint32_t tableBackground = packColour(sBackground);
        mGrid.addRect(pos.x() - sMargin, tableTop - tableHeight, pos.x() - sMargin + labelsWidth, tableTop,
            tableBackground, layer);
        const float valuesX = pos.x() + labelsWidth + sSpacing;
        mGrid.addRect(valuesX - sMargin, tableTop - tableHeight, valuesX - sMargin + 5 * size + 2 * sMargin, tableTop,
            tableBackground, layer);
        static_assert(std::size(sCountFields) == std::tuple_size_v<decltype(mCountNames)>);
        const std::uint32_t yellow = packColour(sYellow);
        mGrid.addRow(pos.x(), pos.y(), yellow, layer, "Geometry counts");
        for (std::size_t field = 0; field < std::size(sCountFields); ++field)
        {
            const float y = pos.y() - static_cast<float>(field + 1) * step;
            mGrid.addRow(pos.x(), y, yellow, layer, sCountFields[field].mLabel);
            mCountNames[field] = sCountFields[field].mName;
            mSlots.push_back(Slot{ mGrid.addRow(valuesX, y, white, layer), 0, SlotKind::Count, field });
        }
        const float base = std::min(placed.mBottom, tableTop - tableHeight + sMargin);
        mGrid.setRect(background, mLayout.mLeft - sMargin, base - sMargin, right - sMargin, top + sMargin);
    }

    void StatsOverlay::readScopes()
    {
        const std::size_t count = std::min(Diagnostics::scopeRegistry().count(), Diagnostics::sMaxScopes);
        if (mScopeSlots.size() < count)
        {
            const std::vector<Diagnostics::ScopeRecord> scopes = Diagnostics::scopeRegistry().scopes();
            for (std::size_t slot = mScopeSlots.size(); slot < count; ++slot)
            {
                const Diagnostics::ScopeRecord& scope = scopes[slot];
                const StatsScopeGroup group = statsScopeGroup(scope.mName);
                ScopeSlot& entry = mScopeSlots.emplace_back();
                entry.mName = scope.mName;
                entry.mLabel = group.mLabel.substr(std::min(group.mLabel.find_first_not_of(" -"), group.mLabel.size()));
                entry.mTrack = scope.mKind == Diagnostics::ScopeKind::Gpu ? StatsTrack::Gpu
                    : scope.mThread == Diagnostics::ScopeThread::Record   ? StatsTrack::Record
                                                                          : StatsTrack::Main;
                entry.mWait = Diagnostics::isWaitScope(scope.mName);
                // Cull and Draw are the header's totals.
                entry.mHidden = group.mGroup == "Classic" && (scope.mName == "cull" || scope.mName == "draw");
            }
        }
        // Classic lines time their spans in osg::Stats.
        mLineSlots.assign(mFirstCamera, Diagnostics::sMaxScopes);
        for (std::size_t line = 0; line < mFirstCamera; ++line)
        {
            const std::string_view name
                = mLines[line].mLabel == "Update" ? std::string_view("update") : std::string_view(mLines[line].mLabel);
            for (std::size_t slot = 0; slot < mScopeSlots.size(); ++slot)
                if (mScopeSlots[slot].mName == name)
                    mLineSlots[line] = slot;
        }
    }

    void StatsOverlay::measureScopes()
    {
        mFrameScopes.clear();
        const osg::Timer* const timer = osg::Timer::instance();
        constexpr std::size_t slots = Diagnostics::sMaxScopes;
        std::array<std::size_t, sWindow> columns{};
        std::size_t frames = 0;
        for (std::size_t column = 0; column < sWindow; ++column)
            if (mTakenFrames[column] != 0 && mTakenFrames[column] + sWindow > mFrame)
                columns[frames++] = column;
        const std::span<const std::size_t> window(columns.data(), frames);

        // Own times subtract only scopes the tracks show.
        for (std::size_t slot = 0; slot < mScopeSlots.size(); ++slot)
        {
            ScopeSlot& entry = mScopeSlots[slot];
            if (entry.mHidden)
                continue;
            const auto ran = std::count_if(window.begin(), window.end(),
                [&](std::size_t column) { return mScopeTimes[column * slots + slot] > 0; });
            const float share = frames == 0 ? 0.f : static_cast<float>(ran) / static_cast<float>(frames);
            const bool tracked = share >= (entry.mTracked ? sTrackLeave : sTrackEnter);
            if (tracked && !entry.mTracked)
                mNestOrder.push_back(slot);
            entry.mTracked = tracked;
        }
        std::erase_if(mNestOrder, [&](std::size_t slot) { return !mScopeSlots[slot].mTracked; });
        for (const std::size_t column : window)
            subtractNested(column);

        std::array<float, sWindow> taken{};
        std::array<float, sWindow> own{};
        std::array<float, sWindow> begins{};
        std::array<float, sWindow> ends{};
        for (std::size_t slot = 0; slot < mScopeSlots.size(); ++slot)
        {
            const ScopeSlot& entry = mScopeSlots[slot];
            if (entry.mHidden)
                continue;
            std::size_t ran = 0;
            std::size_t spans = 0;
            bool nested = false;
            for (const std::size_t column : window)
            {
                const std::size_t cell = column * slots + slot;
                if (mScopeTimes[cell] > 0)
                {
                    taken[ran] = mScopeTimes[cell];
                    own[ran] = mScopeOwn[cell];
                    nested = nested || own[ran] != taken[ran];
                    ++ran;
                }
                if (std::isnan(mScopeBegins[cell]))
                    continue;
                begins[spans] = mScopeBegins[cell];
                ends[spans++] = mScopeEnds[cell];
            }
            if (ran == 0 && mLastCost[slot] <= 0)
                continue;
            FrameScope& scope = mFrameScopes.emplace_back();
            scope.mLabel = entry.mLabel;
            scope.mTrack = spans > 0 ? entry.mTrack : StatsTrack::None;
            scope.mBegin = median(std::span(begins.data(), spans));
            scope.mEnd = median(std::span(ends.data(), spans));
            // One sort serves both percentiles.
            std::sort(own.begin(), own.begin() + static_cast<std::ptrdiff_t>(ran));
            scope.mOwnP50 = ran == 0 ? 0.f : own[ran / 2];
            scope.mOwnP95 = ran == 0 ? 0.f : own[std::min(ran - 1, ran * 19 / 20)];
            // A scope with nothing nested owns all its time.
            scope.mP50 = nested ? median(std::span(taken.data(), ran)) : scope.mOwnP50;
            scope.mWait = entry.mWait;
            scope.mEvent = !entry.mTracked;
            scope.mLast = mLastCost[slot];
            scope.mAge = static_cast<float>(timer->delta_s(mLastTick[slot], mNow));
        }
    }

    void StatsOverlay::subtractNested(std::size_t column)
    {
        constexpr std::size_t slots = Diagnostics::sMaxScopes;
        const std::size_t first = column * slots;
        const std::span<const float> times(mScopeTimes.data() + first, slots);
        const std::span<const float> begins(mScopeBegins.data() + first, slots);
        const std::span<const float> ends(mScopeEnds.data() + first, slots);
        const std::span<float> own(mScopeOwn.data() + first, slots);
        std::copy(times.begin(), times.end(), own.begin());
        const auto ran = [&](std::size_t slot) { return times[slot] > 0 && !std::isnan(begins[slot]); };
        // Scopes that ran first, by track, begin, longer span.
        const auto before = [&](std::size_t a, std::size_t b) {
            if (ran(a) != ran(b))
                return ran(a);
            if (!ran(a))
                return false;
            if (mScopeSlots[a].mTrack != mScopeSlots[b].mTrack)
                return mScopeSlots[a].mTrack < mScopeSlots[b].mTrack;
            if (begins[a] != begins[b])
                return begins[a] < begins[b];
            return ends[a] > ends[b];
        };
        // The last frame's order leaves the insertion sort little work.
        for (std::size_t index = 1; index < mNestOrder.size(); ++index)
        {
            const std::size_t slot = mNestOrder[index];
            std::size_t at = index;
            for (; at > 0 && before(slot, mNestOrder[at - 1]); --at)
                mNestOrder[at] = mNestOrder[at - 1];
            mNestOrder[at] = slot;
        }

        Nesting nesting;
        StatsTrack track = StatsTrack::None;
        for (const std::size_t slot : mNestOrder)
        {
            if (!ran(slot))
                break;
            if (std::exchange(track, mScopeSlots[slot].mTrack) != mScopeSlots[slot].mTrack)
                nesting.reset();
            mNested[slot] = 0;
            const std::size_t depth = nesting.enter(begins[slot], ends[slot], slot);
            if (depth > 0)
                mNested[nesting.parent(depth)] += times[slot];
        }
        for (const std::size_t slot : mNestOrder)
        {
            if (!ran(slot))
                break;
            // Nested time fills the gaps between runs first.
            const float gaps = std::max(0.f, ends[slot] - begins[slot] - times[slot]);
            own[slot] = times[slot] - std::clamp(mNested[slot] - gaps, 0.f, times[slot]);
        }
    }

    void StatsOverlay::takeScopes(std::size_t column)
    {
        // Each frame writes one contiguous row per array.
        constexpr std::size_t slots = Diagnostics::sMaxScopes;
        const auto first = static_cast<std::ptrdiff_t>(column * slots);
        const std::span<float> times(mScopeTimes.begin() + first, slots);
        Diagnostics::TimingRow row;
        if (mBlackBox != nullptr && mBlackBox->latest(row))
            std::copy(row.mScopes.begin(), row.mScopes.end(), times.begin());
        else
            std::fill(times.begin(), times.end(), 0.f);
        Diagnostics::drainScopeSpans(
            std::span(mScopeBegins.begin() + first, slots), std::span(mScopeEnds.begin() + first, slots));
        for (std::size_t slot = 0; slot < mScopeSlots.size(); ++slot)
        {
            if (times[slot] <= 0)
                continue;
            mLastCost[slot] = times[slot];
            mLastTick[slot] = mNow;
        }
    }

    void StatsOverlay::layOutResources(const StatsHandler& resources)
    {
        const ResourceLayout layout = resourceLayout();
        const float size = layout.mCharacterSize;
        mNames = resources.statNames();
        std::size_t longest = 0;
        for (const std::string& name : mNames)
            longest = std::max(longest, name.size());
        // Resource::StatsHandler::setUpScene, one page.
        const float namesWidth = static_cast<float>(longest) * size * 0.6f + 2 * layout.mMargin;
        const float valuesWidth = 7 * size + 2 * layout.mMargin;
        const float height = static_cast<float>(layout.mPageSize) * size + 2 * layout.mMargin;
        const float width = namesWidth + layout.mSpacing + valuesWidth;
        const std::size_t first = (mPage - 1) * layout.mPageSize;
        const std::size_t count = std::min(mNames.size() - std::min(first, mNames.size()), layout.mPageSize);
        const std::uint32_t background = packColour(sResourceBackground);
        constexpr StatsLayer layer = StatsLayer::Resources;
        osg::Vec2f pos(layout.mWidth - width, height - size);

        const float top = pos.y() + layout.mMargin + size;
        mGrid.addRect(
            pos.x() - layout.mMargin, top - height, pos.x() - layout.mMargin + namesWidth, top, background, layer);
        for (std::size_t line = 0; line < count; ++line)
            mGrid.addRow(
                pos.x(), pos.y() - static_cast<float>(line) * size, packColour(sYellow), layer, mNames[first + line]);
        pos.x() += namesWidth + layout.mSpacing;
        mGrid.addRect(
            pos.x() - layout.mMargin, top - height, pos.x() - layout.mMargin + valuesWidth, top, background, layer);
        for (std::size_t line = 0; line < count; ++line)
        {
            if (mNames[first + line].empty())
                continue;
            const std::size_t row
                = mGrid.addRow(pos.x(), pos.y() - static_cast<float>(line) * size, packColour(sWhite), layer);
            mSlots.push_back(Slot{ row, 0, SlotKind::Resource, first + line });
        }
    }

    void StatsOverlay::fill(osgViewer::Viewer& viewer, osg::Timer_t now)
    {
        const osg::Timer* const timer = osg::Timer::instance();
        const bool fast = timer->delta_m(mFast, now) > sFastPeriod;
        const bool camera = timer->delta_m(mCamera, now) > sCameraPeriod;
        const bool view = timer->delta_m(mView, now) > sViewPeriod;
        if (fast)
            mFast = now;
        if (camera)
            mCamera = now;
        if (view)
            mView = now;

        osg::Stats& stats = *viewer.getViewerStats();
        const unsigned frame = viewer.getFrameStamp()->getFrameNumber();
        const unsigned latest = stats.getLatestFrameNumber();
        std::optional<unsigned> counted;
        std::optional<osgUtil::StatsVisitor> visitor;
        double value = 0;
        for (const Slot& slot : mSlots)
        {
            switch (slot.mKind)
            {
                case SlotKind::FrameRate:
                    if (!fast)
                        break;
                    if (stats.getAveragedAttribute("Frame rate", value, true))
                        mGrid.writeValue(slot.mRow, slot.mColumn, value, 2, 4);
                    else
                        mGrid.write(slot.mRow, slot.mColumn, {});
                    break;
                case SlotKind::TimeLine:
                {
                    if (!fast)
                        break;
                    const StatsLine& line = mLines[slot.mIndex];
                    const bool found = line.mCamera
                        ? averageSpan(static_cast<StatsSeries>(slot.mIndex - mFirstCamera), latest, value)
                        : stats.getAveragedAttribute(line.mTaken, value);
                    if (found)
                        mGrid.writeValue(slot.mRow, slot.mColumn, value * 1000, 2, 4);
                    else
                        mGrid.write(slot.mRow, slot.mColumn, {});
                    break;
                }
                case SlotKind::CameraScene:
                {
                    if (!camera)
                        break;
                    // Counts arrive a few frames late, with the readback.
                    if (!counted.has_value())
                        counted = newestFrame(stats, sDrawnInstances, frame);
                    const std::string_view name = sCameraSceneCounts[slot.mIndex];
                    if (!name.empty() && stats.getAttribute(*counted, std::string(name), value))
                        mGrid.writeValue(slot.mRow, slot.mColumn, value, 0, 0);
                    else
                        mGrid.write(slot.mRow, slot.mColumn, ".");
                    break;
                }
                case SlotKind::ViewScene:
                {
                    if (!view)
                        break;
                    if (!visitor.has_value() && viewer.getSceneData() != nullptr)
                    {
                        viewer.getSceneData()->accept(visitor.emplace());
                        visitor->totalUpStats();
                    }
                    // Two fields of nine, as the classic table.
                    if (!visitor.has_value())
                    {
                        mGrid.write(slot.mRow, 0, ".", 9);
                        mGrid.write(slot.mRow, 9, ".");
                        break;
                    }
                    const auto [unique, instanced] = viewSceneValues(*visitor, slot.mIndex);
                    mGrid.writeValue(slot.mRow, 0, unique, 0, 0, 9);
                    mGrid.writeValue(slot.mRow, 9, instanced, 0, 0);
                    break;
                }
                case SlotKind::Count:
                    if (!fast)
                        break;
                    if (!counted.has_value())
                        counted = newestFrame(stats, sDrawnInstances, frame);
                    if (stats.getAttribute(*counted, mCountNames[slot.mIndex], value))
                        mGrid.writeValue(slot.mRow, slot.mColumn, value, 0, 0);
                    else
                        mGrid.write(slot.mRow, slot.mColumn, ".");
                    break;
                case SlotKind::Resource:
                    if (stats.getAttribute(frame - 1, mNames[slot.mIndex], value))
                        mGrid.writeValue(slot.mRow, slot.mColumn, value, 0, 0);
                    else
                        mGrid.write(slot.mRow, slot.mColumn, ".");
                    break;
            }
        }
    }

    void StatsOverlay::sample(osgViewer::Viewer& viewer)
    {
        osg::Stats& stats = *viewer.getViewerStats();
        const std::optional<double> now = reference(stats, mFrame);
        // The viewer's lines are complete one frame later.
        const unsigned complete = mFrame - 1;
        const std::optional<double> before = reference(stats, complete);
        if (now.has_value() && before.has_value())
            mRings.setStep(mFrame, static_cast<float>(blockUnits(mLayout, *now - *before)));

        const auto block = [&](std::size_t row, unsigned frame, double begin, double end) {
            const double top = end - begin < sNarrowestBlock ? begin + sNarrowestBlock : end;
            mRings.setBlock(row, frame, static_cast<float>(blockUnits(mLayout, begin)),
                static_cast<float>(blockUnits(mLayout, end)), static_cast<float>(blockUnits(mLayout, top)));
        };
        constexpr double missing = std::numeric_limits<double>::quiet_NaN();
        const std::size_t column = complete % sWindow;
        mTakenFrames[column] = complete + 1;
        if (mDetail > 0)
            takeScopes(column);
        double value = 0;
        mTaken[0][column] = stats.getAttribute(complete, "Frame rate", value) ? value : missing;
        for (std::size_t index = 0; index < mFirstCamera && index + 1 < mTaken.size(); ++index)
        {
            const StatsLine& line = mLines[index];
            double begin = 0;
            double end = 0;
            const bool found = before.has_value() && stats.getAttribute(complete, line.mBegin, begin)
                && stats.getAttribute(complete, line.mEnd, end);
            mTaken[index + 1][column] = found ? end - begin : missing;
            if (!found)
                continue;
            block(index, complete, begin - *before, end - *before);
            if (mDetail > 0 && index < mLineSlots.size() && mLineSlots[index] < Diagnostics::sMaxScopes)
            {
                const std::size_t cell = column * Diagnostics::sMaxScopes + mLineSlots[index];
                mScopeBegins[cell] = static_cast<float>((begin - *before) * 1e6);
                mScopeEnds[cell] = static_cast<float>((end - *before) * 1e6);
            }
        }
        for (std::size_t series = 0; series < sSeries; ++series)
            for (Span& span : mSpans[series])
            {
                if (!span.mPending)
                    continue;
                const std::optional<double> base = reference(stats, span.mFrame);
                span.mPending = !base.has_value() && span.mFrame + sWindow > mFrame;
                if (!base.has_value())
                    continue;
                block(mFirstCamera + series, span.mFrame, span.mBegin - *base, span.mEnd - *base);
            }

        // GraphUpdateCallback: averages in inverse space, clamped.
        mFractions.clear();
        for (const GraphSeries& series : mGraph)
        {
            value = 0;
            if (series.mSpan)
            {
                if (!averageSpan(static_cast<StatsSeries>(series.mSource), mFrame, value, true))
                    value = 0;
            }
            else
            {
                double total = 0;
                unsigned count = 0;
                for (std::size_t entry = 0; entry < sWindow; ++entry)
                {
                    const double taken = mTaken[series.mSource][entry];
                    if (mTakenFrames[entry] == 0 || mTakenFrames[entry] + sWindow <= complete + 1 || std::isnan(taken))
                        continue;
                    total += 1 / taken;
                    ++count;
                }
                value = count == 0 ? 0 : count / total;
            }
            mFractions.push_back(
                static_cast<float>(std::clamp(value, 0.0, static_cast<double>(series.mMax)) / series.mMax));
        }
        mRings.pushSamples(mFractions);
    }

    std::optional<double> StatsOverlay::reference(osg::Stats& stats, unsigned frame)
    {
        Reference& cached = mReferences[frame % mReferences.size()];
        if (cached.mKnown && cached.mFrame == frame)
            return cached.mTime;
        double time = 0;
        if (!stats.getAttribute(frame, "Reference time", time))
            return std::nullopt;
        cached = Reference{ frame, time, true };
        return time;
    }

    bool StatsOverlay::averageSpan(StatsSeries series, unsigned latest, double& value, bool inverse) const
    {
        double total = 0;
        unsigned count = 0;
        for (const Span& span : mSpans[static_cast<std::size_t>(series)])
        {
            if (span.mFrame > latest || span.mFrame + sWindow <= latest || span.mEnd < span.mBegin
                || (span.mFrame == 0 && span.mEnd == 0))
                continue;
            total += inverse ? 1 / (span.mEnd - span.mBegin) : span.mEnd - span.mBegin;
            ++count;
        }
        if (count == 0)
            return false;
        value = inverse ? count / total : total / count;
        return true;
    }
}
