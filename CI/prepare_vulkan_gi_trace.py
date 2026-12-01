#!/usr/bin/env python3
"""Create a pinned-source, trace-only GI diagnostic TU; never edit production source."""
from pathlib import Path
import argparse
import difflib
import hashlib
import json
import re

parser = argparse.ArgumentParser()
parser.add_argument('--source', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=False)
expected = '52935dc6aa84a32d3100ea2c92701376a1c0051398890d8b7250672013be4339'
original = args.source.read_text()
assert hashlib.sha256(args.source.read_bytes()).hexdigest() == expected, 'Unexpected production fixture bytes'

def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def once(text, before, after):
    assert text.count(before) == 1, (before, text.count(before))
    return text.replace(before, after, 1)


def edit_region(text, begin, end, replacements):
    left = text.index(begin)
    right = text.index(end, left)
    section = text[left:right]
    for before, after in replacements:
        section = once(section, before, after)
    return text[:left] + section + text[right:]


instrumented = once(original, '#include <cstddef>', '#include <cstddef>\n#include <cstdio>')
instrumented = once(instrumented, '    /// Extended reach leaves three tenths.', '''    // Temporary diagnostic only. No renderer state is changed by these markers.
    bool giTraceEnabled = false;
    const char* giTraceScene = "none";
    int giTraceActor = -1;
    unsigned int giTraceFrame = 0;

    void giTrace(const char* stage)
    {
        if (!giTraceEnabled)
            return;
        const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[GI-TRACE] ms=%lld actor=%d scene=%s frame=%u %s\\n",
            static_cast<long long>(milliseconds), giTraceActor, giTraceScene, giTraceFrame, stage);
        std::fflush(stderr);
    }

    struct GiTraceSession
    {
        GiTraceSession() { giTraceEnabled = true; giTrace("test trace enabled"); }
        ~GiTraceSession() { giTrace("test trace completed"); giTraceEnabled = false; }
    };

    struct GiTraceOnExit
    {
        const char* mMessage;
        ~GiTraceOnExit() { giTrace(mMessage); }
    };

    /// Extended reach leaves three tenths.''')

instrumented = edit_region(instrumented,
    '    ShadowRender renderWorldFrame(Device& value,',
    '    /// Overhead: x and y map to pixels.', [
    ('        const std::size_t slot = frame % Vulkan::sFramesInFlight;',
     '        giTraceFrame = frame;\n        giTrace("renderWorldFrame begin / targets create begin");\n        const std::size_t slot = frame % Vulkan::sFramesInFlight;'),
    ('        scene.mScene->setPrepassCamera(fixture.mView->getCamera());',
     '        giTrace("targets created / cluster setup begin");\n        scene.mScene->setPrepassCamera(fixture.mView->getCamera());'),
    ('        value.mRing->begin(slot);',
     '        giTrace("ring.begin enter");\n        value.mRing->begin(slot);\n        giTrace("ring.begin exit / scene recordFrame enter");'),
    ('        scene.mScene->recordFrame(frame, slot);',
     '        scene.mScene->recordFrame(frame, slot);\n        giTrace("scene recordFrame exit / world faces enter");'),
    ('        // The room maps read the faces just drawn.',
     '        giTrace("world faces exit / world rooms enter");\n        // The room maps read the faces just drawn.'),
    ('        Clockwork::DrawPass main = makeWorldPass(sWorldWidth, sWorldWidth);',
     '        giTrace("world rooms exit / prepass setup");\n        Clockwork::DrawPass main = makeWorldPass(sWorldWidth, sWorldWidth);'),
    ('            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,\n                { sWorldWidth, sWorldWidth }, prepass, true);',
     '            giTrace("drawPrepass enter");\n            Clockwork::drawPrepass(value.mDevice->commands(), commands, *scene.mScene, targets.mDepth,\n                { sWorldWidth, sWorldWidth }, prepass, true);\n            giTrace("drawPrepass exit");'),
    ('                EXPECT_TRUE(scene.mScene->buildBounce(\n                    targets.mDepth, projection, merged ? std::optional(sun) : std::optional<osg::Vec4f>()));',
     '                giTrace("buildBounce enter");\n                EXPECT_TRUE(scene.mScene->buildBounce(\n                    targets.mDepth, projection, merged ? std::optional(sun) : std::optional<osg::Vec4f>()));\n                giTrace("buildBounce exit");'),
    ('        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,\n            targets.mDepth, targets.mOpaque, { sWorldWidth, sWorldWidth }, clear, main, false,\n            leg.mBounce || leg.mSoft);',
     '        giTrace("drawMainPass enter");\n        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,\n            targets.mDepth, targets.mOpaque, { sWorldWidth, sWorldWidth }, clear, main, false,\n            leg.mBounce || leg.mSoft);\n        giTrace("drawMainPass exit");'),
    ('        value.mRing->submit({}, {});\n        value.mDevice->waitIdle();',
     '        giTrace("ring.submit enter");\n        value.mRing->submit({}, {});\n        giTrace("ring.submit exit / device.waitIdle enter");\n        value.mDevice->waitIdle();\n        giTrace("device.waitIdle exit / colour readLevel enter");'),
    ('        if (bouncePixels != nullptr)\n        {\n            const auto& bounce',
     '        giTrace("colour readLevel exit");\n        if (bouncePixels != nullptr)\n        {\n            const auto& bounce'),
    ('        Vulkan::destroyTarget(*value.mDevice, receiverDepth);',
     '        giTrace("temporary targets destroy enter");\n        Vulkan::destroyTarget(*value.mDevice, receiverDepth);'),
    ('        return result;',
     '        giTrace("temporary targets destroy exit / renderWorldFrame return");\n        return result;'),
])

instrumented = edit_region(instrumented,
    '    WorldFrames renderWorldLegs(Device& value,',
    '    /// The light\'s whole contribution, and no more.', [
    ('        cullWorldFrames(scene, fixture, 3);',
     '        giTrace("renderWorldLegs cull enter");\n        cullWorldFrames(scene, fixture, 3);\n        giTrace("renderWorldLegs cull exit / unlit frame");'),
    ('        leg.mLit = true;',
     '        giTrace("renderWorldLegs unlit complete / lit frame");\n        leg.mLit = true;'),
    ('        leg.mMasks = worldMasks(record, true);',
     '        giTrace("renderWorldLegs lit complete / mapped frame");\n        leg.mMasks = worldMasks(record, true);'),
    ('        return result;',
     '        giTrace("renderWorldLegs mapped complete / return");\n        return result;'),
])

instrumented = edit_region(instrumented,
    '    TEST_F(MWRenderGpuSceneVk, keeps_the_floor_bounce_off_blended_glass)',
    '    /// Bounce over each bounce texel\'s pixels, the wall\'s side only.', [
    ('        Device& value = shared();',
     '        GiTraceSession traceSession;\n        Device& value = shared();'),
    ('        WorldAtlas atlas = makeWorldAtlas(value);',
     '        giTrace("world atlas create enter");\n        WorldAtlas atlas = makeWorldAtlas(value);\n        giTrace("world atlas create exit");'),
    ('            SCOPED_TRACE(actor);\n            CasterScene plain(value, shadowDefines(1));\n            CasterScene bounced(value, bounce);',
     '            SCOPED_TRACE(actor);\n            giTraceActor = actor;\n            giTraceScene = "plain";\n            giTrace("plain scene construct enter");\n            GiTraceOnExit plainEnd{ "plain scene destroyed; iteration complete" };\n            CasterScene plain(value, shadowDefines(1));\n            giTrace("plain scene construct exit / bounced construct enter");\n            GiTraceOnExit bouncedEnd{ "bounced scene destroyed; plain scene destroy next" };\n            CasterScene bounced(value, bounce);\n            giTrace("bounced scene construct exit / fixtures construct enter");'),
    ('            WorldFixture plainFixture = makeWorldFixture(plain, worldCasters(), false);\n            WorldFixture bouncedFixture = makeWorldFixture(bounced, worldCasters(), false);',
     '            GiTraceOnExit plainFixtureEnd{ "plain fixture destroyed; bounced scene destroy next" };\n            WorldFixture plainFixture = makeWorldFixture(plain, worldCasters(), false);\n            GiTraceOnExit bouncedFixtureEnd{ "bounced fixture destroyed; plain fixture destroy next" };\n            WorldFixture bouncedFixture = makeWorldFixture(bounced, worldCasters(), false);\n            giTrace("fixtures constructed / glass panes enter");'),
    ('            const WorldFrames off',
     '            giTrace("glass panes complete / plain render legs enter");\n            giTraceScene = "plain";\n            const WorldFrames off'),
    ('            const WorldFrames on',
     '            giTrace("plain render legs exit / bounced render legs enter");\n            giTraceScene = "bounced";\n            const WorldFrames on'),
    ('            ASSERT_EQ(on.mLit.mPixels.size(), sWorldWidth * sWorldWidth * 4);',
     '            giTrace("bounced render legs exit / pixel assertions enter");\n            ASSERT_EQ(on.mLit.mPixels.size(), sWorldWidth * sWorldWidth * 4);'),
    ('                    << x << \',\' << y;\n        }\n        dropWorldAtlas(value, atlas);',
     '                    << x << \',\' << y;\n            giTrace("pixel assertions complete / frame and fixture teardown enter");\n        }\n        giTrace("world atlas destroy enter");\n        dropWorldAtlas(value, atlas);\n        giTrace("world atlas destroy exit");'),
])

instrumented = once(instrumented,
    '                if (leg.mActorBounce)\n                    scene.mScene->buildActorBounce(\n                        main, receiverDepth, receiverColour.mImage != VK_NULL_HANDLE ? &receiverColour : nullptr);',
    '                if (leg.mActorBounce)\n                {\n                    giTrace("buildActorBounce enter");\n                    scene.mScene->buildActorBounce(\n                        main, receiverDepth, receiverColour.mImage != VK_NULL_HANDLE ? &receiverColour : nullptr);\n                    giTrace("buildActorBounce exit");\n                }')
assert re.findall(r'\b(?:ASSERT|EXPECT)_\w+', original) == re.findall(r'\b(?:ASSERT|EXPECT)_\w+', instrumented)
source = args.output / 'testgpuscenevklocalshadows-gi-trace.cpp'
source.write_text(instrumented)
(args.output / 'original-testgpuscenevklocalshadows.cpp').write_text(original)
(args.output / 'instrumentation.diff').write_text(''.join(difflib.unified_diff(
    original.splitlines(keepends=True), instrumented.splitlines(keepends=True),
    fromfile='apps/openmw_tests/mwrender/testgpuscenevklocalshadows.cpp', tofile=source.name)))
receipt = {'scope': 'Only stderr phase markers and teardown sentinels; original assertions/render calls unchanged.',
    'original_source': str(args.source), 'original_sha256': expected,
    'instrumented_sha256': sha(source), 'generator_sha256': sha(Path(__file__)),
    'assertion_macro_sequence_unchanged': True,
    'added_vs_previous_trace': 'Explicit buildActorBounce enter/exit brackets; no renderer state or submission changes.'}
(args.output / 'input-binding.json').write_text(json.dumps(receipt, indent=2) + '\n')
print(json.dumps(receipt, indent=2))
