"""Bind the loading-progress optimization to the accepted visual/activation baseline.

This source-preservation check is additional to native graphics/readiness tests;
it does not establish visual parity or performance on the user's installed mods.
The accepted optimization is checked against its original baseline. The Reporter
blobs remain exact; LoadingScreen accepts the pinned upstream frame-copy repair
and enumerated diagnostic scopes. P29 adds a separately pinned adaptive paint policy. Removing exactly those scopes
must reproduce the full earlier file, preserving progress, admission and graphics service. Other
cumulative changes are checked by the RC1 source plan and feature regressions.
"""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess

ROOT = Path(__file__).resolve().parents[2]
BASE = '8f466b0b6c736c12d7f5a76eebf6cf46434a0017'
PERFORMANCE = 'ffca70e561427c3b54ec3e1972db3ce0fc20a0a3'
FRAME_COPY_UPSTREAM = 'd559b39faf7c357ffe2b7727794210899597d56c'
FRAME_COPY_PORT_BLOB = 'ba893b9cd0093084186694185c2e91bfaac6754f'
LOADING_DIAGNOSTICS_BLOB = '536e96d9f95e17175e2673dc98962c627f5a55a9'
FRAME_COPY_BASE = 'e0e11148592690f5381bd613e0d24328b3101502'
LOADING_SCREEN = 'apps/openmw/mwgui/loadingscreen.cpp'


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT)


def body(source, signature):
    start = source.index('{', source.index(signature))
    end, depth = start + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def without_loading_diagnostics(source):
    """Remove only the exact reviewed RAII additions, never arbitrary diagnostics/code."""
    replacements = [
        ('#include <components/diagnostics/loading.hpp>\n', ''),
        ('        Diagnostics::Loading::Timer drawTiming(Diagnostics::Loading::Stage::LoadingDraw);\n\n', ''),
    ]
    for stage, statement in [
        ('LoadingInput', 'MWBase::Environment::get().getInputManager()->update(0, true, true);'),
        ('LoadingEvent', 'mViewer->eventTraversal();'),
        ('LoadingUpdate', 'mViewer->updateTraversal();'),
        ('LoadingRender', 'mViewer->renderingTraversals();'),
        ('LoadingAdvance', 'mViewer->advance(mViewer->getFrameStamp()->getSimulationTime());'),
    ]:
        wrapped = (
            '        {\n'
            f'            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::{stage});\n'
            f'            {statement}\n'
            '        }'
        )
        replacements.append((wrapped, '        ' + statement))
    for inserted, original in replacements:
        if source.count(inserted) != 1:
            raise RuntimeError('Missing, duplicated or modified reviewed loading diagnostic scope: ' + inserted)
        source = source.replace(inserted, original, 1)
    return source


P29_SCREEN = "de0716d7baa55fd2af18a5ae089089e5f0965f7e"
P29_HEADER = "c37b42a47b35ecf5a9326f1b5b77969a646a531f"


def verify_adaptive(current):
    # First pin both the new files and the entire old implementation. Compare
    # every byte outside the enumerated P29 edits, then run all historical
    # checks on that validated parent. The counted viewer exercises the policy.
    header = LOADING_SCREEN[:-3] + "hpp"
    if git("rev-parse", "HEAD:" + header).decode().strip() != P29_HEADER or (
            (ROOT / header).read_text() != git("cat-file", "blob", P29_HEADER).decode()):
        raise RuntimeError("Unexpected adaptive progress header")
    parent = git("cat-file", "blob", LOADING_DIAGNOSTICS_BLOB).decode()
    if current != git("cat-file", "blob", P29_SCREEN).decode():
        raise RuntimeError("Unexpected adaptive progress implementation")
    changes = [
        ("#include <array>", "#include <algorithm>"),
        ("        mImportantLabel = important;", "        mPendingCaptionOrRange = true;"),
        ("        mLoadingOnTime = mTimer.time_m();", "        mLoadingOnTime = mTimer.time_m();"),
        ("        mViewer->getSceneData()->setComputeBoundingSphereCallback(nullptr);", "        if (mCoalesced)"),
        ("        mProgressBar->setScrollRange(range + 1);", "        mPendingCaptionOrRange = true;"),
    ]
    ends = ["#include <atomic>", "        mLoadingText->setCaptionWithReplacing(label);",
            "        // Assign dummy", "        mViewer->getSceneData()->dirtyBound();", "        mProgress = 0;"]
    for (old, new), end in zip(changes, ends):
        current = current[:current.index(new)] + parent[parent.index(old):parent.index(end, parent.index(old))] + current[current.index(end, current.index(new)):]
    current = current.replace("draw(false, true);", "draw();").replace(
        "draw(bool force, bool progressOnly)", "draw(bool force)")
    start = current.index("        // Preserve the first eligible paint")
    end = "        mProgressBar->setScrollPosition(0);"
    current = (current[:start] + parent[parent.index("        Diagnostics::Loading::Timer drawTiming"):parent.index(end)]
               + current[current.index(end):])
    current = current.replace("        mLastDrawCost = mLastRenderTime - start;\n        mLastPollTime = mLastRenderTime;\n", "", 1)
    if current != parent:
        raise RuntimeError("Adaptive delta changed an unrelated method or admitted graphics service")
    return current


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    subprocess.run(['git', 'merge-base', '--is-ancestor', BASE, PERFORMANCE], cwd=ROOT, check=True)
    subprocess.run(['git', 'merge-base', '--is-ancestor', PERFORMANCE, 'HEAD'], cwd=ROOT, check=True)
    changes = set(git('diff', '--name-only', BASE, PERFORMANCE, '--', 'apps', 'components', 'files',
                      'CMakeLists.txt', 'cmake').decode().splitlines())
    expected = {'apps/openmw/mwgui/loadingscreen.cpp', 'components/loadinglistener/reporter.cpp',
                'components/loadinglistener/reporter.hpp'}
    if changes != expected:
        raise RuntimeError(f'Unexpected accepted optimization changes: {sorted(changes ^ expected)}')
    for path in sorted(expected):
        accepted = git('show', PERFORMANCE + ':' + path)
        if path == LOADING_SCREEN:
            # This is the reviewed !5788 backport plus diagnostic scopes, not
            # permission to change admission, loading or graphics behavior.
            if git('rev-parse', 'HEAD:' + path).decode().strip() != P29_SCREEN:
                raise RuntimeError('Reviewed loading diagnostics source changed: ' + path)
            accepted = git('show', 'HEAD:' + path)
            previous = git('cat-file', 'blob', FRAME_COPY_PORT_BLOB).decode()
            if without_loading_diagnostics(verify_adaptive(accepted.decode())) != previous:
                raise RuntimeError('Loading diagnostics changed behavior outside the exact reviewed scopes')
        if git('show', 'HEAD:' + path) != accepted:
            raise RuntimeError('Accepted loading optimization changed in committed build: ' + path)
        # Git's Windows checkout can use CRLF. Compare normalized text bytes so
        # checkout line endings do not change the result, while all source text is
        # still required to match the accepted optimization exactly.
        current = (ROOT / path).read_bytes().replace(b'\r\n', b'\n')
        if current != accepted.replace(b'\r\n', b'\n'):
            raise RuntimeError('Accepted loading optimization changed in combined build: ' + path)
    path = LOADING_SCREEN
    before = git('show', BASE + ':' + path).decode()
    optimized = git('show', PERFORMANCE + ':' + path).decode()
    after = without_loading_diagnostics(verify_adaptive((ROOT / path).read_text()))
    unchanged = [
        'double LoadingScreen::getTargetFrameRate() const',
        'void LoadingScreen::loadingOn()', 'void LoadingScreen::loadingOff()',
        'bool LoadingScreen::needToDrawLoadingScreen()', 'void LoadingScreen::refresh(bool force)',
    ]
    for signature in unchanged:
        if body(before, signature) != body(after, signature):
            raise RuntimeError('Loading/graphics behavior changed: ' + signature)
    marker = '        if (mShowWallpaper && mTimer.time_m()'
    before_draw = body(before, 'void LoadingScreen::draw(bool force)')
    after_draw = body(after, 'void LoadingScreen::draw(bool force)')
    if after_draw.count('showFrameCopy();') != 1:
        raise RuntimeError('Expected exactly one reviewed frame-copy selection')
    after_draw = after_draw.replace('showFrameCopy();', 'setupCopyFramebufferToTextureCallback();')
    if before_draw[before_draw.index(marker):] != after_draw[after_draw.index(marker):]:
        raise RuntimeError('Admitted graphics service or compilation budget changed')
    if body(optimized, 'void LoadingScreen::draw(bool force)') != after_draw:
        raise RuntimeError('Accepted progress presentation or draw admission changed')
    preserved_progress = [
        'void LoadingScreen::setProgressRange(size_t range)',
        'void LoadingScreen::setProgress(size_t value)',
        'void LoadingScreen::increaseProgress(size_t increase)',
    ]
    for signature in preserved_progress:
        if body(optimized, signature) != body(after, signature):
            raise RuntimeError('Accepted progress accounting changed: ' + signature)
    state_path = 'apps/openmw/mwstate/statemanagerimp.cpp'
    save_signature = 'void MWState::StateManager::saveGame(std::string_view description, const Slot* slot)'
    prior_save = body(git('show', FRAME_COPY_BASE + ':' + state_path).decode(), save_signature)
    current_save = body((ROOT / state_path).read_text(), save_signature)
    screenshot_hook = (
        '        // Older frames may still show the menu closed for saving, so the loading screen copies the screenshot frame\n'
        '        MWBase::Environment::get().getWindowManager()->copyNextFrameToLoadingScreen();\n'
    )
    if current_save.count(screenshot_hook + '        writeScreenshot(profile.mScreenshot);') != 1:
        raise RuntimeError('The reviewed frame-copy request must immediately precede the save screenshot')
    if current_save.replace(screenshot_hook, '', 1) != prior_save:
        raise RuntimeError('Save feedback, serialization or asynchronous atomic publication changed')
    result = {
        'result': 'PASS', 'baseline': BASE, 'accepted_performance_commit': PERFORMANCE,
        'commit': git('rev-parse', 'HEAD').decode().strip(),
        'accepted_optimization_production_changes': sorted(changes), 'unchanged_loading_methods': [v for v in unchanged if 'loadingOn' not in v and 'loadingOff' not in v],
        'p29_checked_implementation': P29_SCREEN, 'p29_checked_header': P29_HEADER,
        'adaptive_progress': 'Only intermediate progress paints may be coalesced. Polls continue on eligible updates. Draw service and budget per paint preserved.',
        'admitted_graphics_service_unchanged': True,
        'accepted_optimization_all_other_production_files_unchanged': True,
        'loading_optimization_preserved_in_combined_build': True,
        'source_comparison': 'exact Reporter Git blobs and pinned loading-diagnostics blob; '
                             'removal of exactly seven reviewed additions reproduces the full frame-copy port blob; '
                             'P29 exact implementation and header plus normalized progress and draw service bodies verified; '
                             'working source bytes after CRLF normalization',
        'frame_copy_upstream': FRAME_COPY_UPSTREAM,
        'frame_copy_port_blob': FRAME_COPY_PORT_BLOB,
        'loading_diagnostics_blob': LOADING_DIAGNOSTICS_BLOB,
        'loading_diagnostics_semantic_delta': 'none; enumerated RAII timing scopes only',
        'save_body_preserved_from': FRAME_COPY_BASE,
        'save_body_only_change': 'request the next loading background immediately before the existing screenshot',
        'normalized_progress_methods': preserved_progress,
        'candidate_sha256': {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in sorted(changes)},
        'limitations': 'Loading optimization source preservation only. Other combined changes are verified separately '
                       'by the RC1 source plan and feature regressions; native graphics/readiness tests and user '
                       'gameplay are separate.',
    }
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS: exact diagnostic scopes preserve the accepted loading implementation; scene activation, view distance, resources, readiness and admitted graphics work unchanged')


if __name__ == '__main__':
    main()
