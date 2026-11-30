"""Bind the loading-progress optimization to the accepted visual/activation baseline.

This source-preservation check is additional to native graphics/readiness tests;
it does not establish visual parity or performance on the user's installed mods.
The accepted optimization is checked against its original baseline. Reporter
blobs remain exact. The separately reviewed native renderer hooks are pinned to
one source blob, and their OpenGL projection must preserve progress, admission,
graphics service and save behavior. Native frame-copy execution is required by
the Vulkan workflow; source identity is not runtime or visual evidence.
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
FRAME_COPY_BASE = 'e0e11148592690f5381bd613e0d24328b3101502'
VULKAN_CUSTOM_BASE = '7bc8fd3da202238dc9a4873b4c8a5f1120aaf481'
VULKAN_DONOR = 'c5e5a9a6362c35512823884753d2d5284af204fa'
VULKAN_LOADING_BLOB = '212fbee5b838557b47dc8c16a99c62b34bf43a0b'
NATIVE_LOADING_TESTS = {
    'MWRenderFrameDriver.loading_copy_waits_for_the_requested_frame',
    'MWRenderFrameDriver.loading_copy_observes_the_gui_boundary',
    'MWRenderGpuSceneVk.loading_copy_keeps_its_display_encoding',
}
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


def replace_once(source, old, new, reason):
    if source.count(old) != 1:
        raise RuntimeError('Reviewed Vulkan adaptation changed: ' + reason)
    return source.replace(old, new, 1)


def opengl_projection(source):
    """Remove only the explicitly reviewed native hooks and diagnostic writes.

    This is not a general C++ preprocessor. The entire production file is also
    pinned, the resulting method bodies are compared to the historical source,
    and actual GL/native frame-copy tests run separately.
    """
    source = replace_once(source, '        MWRender::captureEvent("loading start", {});\n\n', '', 'start marker')
    source = replace_once(source, '        mLongestPause = 0.0;\n', '', 'pause reset')
    native_start = '''        // A load's pipeline builds keep its screen.
        const MWRender::RenderingManager* const rendering
            = MWBase::Environment::get().getWorld()->getRenderingManager();
        const bool continued = rendering != nullptr && rendering->isLoadedSceneHidden();
        if (!continued)
            mShowWallpaper
                = MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame;

        if (mShowWallpaper && !continued)
            changeWallpaper();
        else if (mShowWallpaper)
            mSceneImage->setVisible(false);
        else
        {
            mSplashImage->setVisible(false);
            // Vulkan frames show this window before draw() first runs.
            mFrozen = freezeScene();
            if (mFrozen)
                showScene();
        }
'''
    classic_start = '''        mShowWallpaper = MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame;

        if (mShowWallpaper)
        {
            changeWallpaper();
        }
'''
    source = replace_once(source, native_start, classic_start, 'native pipeline-discovery background')
    native_end = '''        mFrozen = false;
        MWRender::captureEvent("loading end", {});
        const double now = mTimer.time_m();
        mLongestPause = std::max(mLongestPause, now - std::max(mLastRenderTime, mLoadingOnTime));
        const bool shown = mLastRenderTime >= mLoadingOnTime;

        if (!shown)'''
    source = replace_once(source, native_end, '        if (mLastRenderTime < mLoadingOnTime)', 'end diagnostics')
    native_trim = '''
        // Runs after the screen hides, before play resumes.
        const std::optional<HeapTrim> trim
            = Diagnostics::runtime().mRendererEntry == "opengl" ? std::nullopt : trimAfterLoad(shown);
        std::string heap;
        if (trim.has_value())
            heap = std::format(", heap trim {:.3f} s returned {} MiB", trim->mSeconds,
                trim->mReturnedBytes / (std::int64_t{ 1 } << 20));
        Log(Debug::Info) << "Loading took " << (now - mLoadingOnTime) / 1000.0 << " s, longest pause "
                         << mLongestPause / 1000.0 << " s" << heap;
'''
    source = replace_once(source, native_trim, '', 'native-only heap policy and duration log')
    source = replace_once(source, 'if (!mShowWallpaper && !mFrozen && mLastRenderTime < mLoadingOnTime)',
                          'if (!mShowWallpaper && mLastRenderTime < mLoadingOnTime)', 'frozen native frame selection')
    source = replace_once(source,
                          '        mLongestPause = std::max(mLongestPause, mTimer.time_m() - std::max(mLastRenderTime, mLoadingOnTime));\n',
                          '', 'pause measurement')
    source = replace_once(source, '''        // A viewer without a context stops at its events.
        if (Diagnostics::runtime().mRendererEntry != "opengl")
            mViewer->setDone(false);
''', '', 'native viewer event traversal')
    source = replace_once(source, '        mRenderFrame();\n', '        mViewer->renderingTraversals();\n',
                          'renderer frame callback')
    return source


def verify_renderer_contract():
    window = (ROOT / 'apps/openmw/mwgui/windowmanagerimp.cpp').read_text()
    expected_dispatch = '''{
        // Vulkan draws before World::init through the engine.
        const bool drawn = rendering != nullptr ? rendering->renderFrame() : engineFrame && engineFrame();
        if (!drawn)
            viewer.renderingTraversals();
    }'''
    if body(window, 'void drawFrame(') != expected_dispatch:
        raise RuntimeError('OpenGL loading-frame fallback changed')
    if window.count('mResourceSystem, mViewer, [this] { renderFrame(); }, [this](bool covered) { coverWindows(covered); }') != 1:
        raise RuntimeError('Loading-screen frame callback is not bound to the reviewed renderer dispatch')
    rendering = (ROOT / 'apps/openmw/mwrender/renderingmanager.cpp').read_text()
    for signature in ('bool RenderingManager::renderFrame()',
                      'bool RenderingManager::freezeView(const osg::Texture2D& texture)'):
        method = body(rendering, signature)
        if '#ifdef OPENMW_USE_VULKAN\n        if (mClockwork != nullptr)' not in method or not method.endswith('#endif\n        return false;\n    }'):
            raise RuntimeError('Native adapter must decline OpenGL frames: ' + signature)
    manifest = json.loads((ROOT / 'custom/vulkan/required-runtime-tests.json').read_text())
    if not NATIVE_LOADING_TESTS.issubset(manifest['required_tests']):
        raise RuntimeError('A required native loading-copy execution gate was removed')
    workflow = (ROOT / '.github/workflows/experimental-vulkan.yml').read_text()
    if 'CI/check_vulkan_preservation.py --input build-vulkan/vulkan-tests' not in workflow:
        raise RuntimeError('Native loading-copy completion checks are not invoked by the Vulkan workflow')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    subprocess.run(['git', 'merge-base', '--is-ancestor', BASE, PERFORMANCE], cwd=ROOT, check=True)
    subprocess.run(['git', 'merge-base', '--is-ancestor', PERFORMANCE, 'HEAD'], cwd=ROOT, check=True)
    subprocess.run(['git', 'merge-base', '--is-ancestor', VULKAN_CUSTOM_BASE, 'HEAD'], cwd=ROOT, check=True)
    if git('rev-parse', VULKAN_CUSTOM_BASE + ':' + LOADING_SCREEN).decode().strip() != FRAME_COPY_PORT_BLOB:
        raise RuntimeError('Original reviewed frame-copy port identity changed')
    changes = set(git('diff', '--name-only', BASE, PERFORMANCE, '--', 'apps', 'components', 'files',
                      'CMakeLists.txt', 'cmake').decode().splitlines())
    expected = {'apps/openmw/mwgui/loadingscreen.cpp', 'components/loadinglistener/reporter.cpp',
                'components/loadinglistener/reporter.hpp'}
    if changes != expected:
        raise RuntimeError(f'Unexpected accepted optimization changes: {sorted(changes ^ expected)}')
    for path in sorted(expected):
        accepted = git('show', PERFORMANCE + ':' + path)
        if path == LOADING_SCREEN:
            # This exact adaptation adds native frame hooks and exception-safe
            # label presentation. Other loading changes are not authorized here.
            if git('rev-parse', 'HEAD:' + path).decode().strip() != VULKAN_LOADING_BLOB:
                raise RuntimeError('Reviewed native frame-copy adaptation changed: ' + path)
            accepted = git('show', 'HEAD:' + path)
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
    after = (ROOT / path).read_text()
    projected = opengl_projection(after)
    verify_renderer_contract()
    unchanged = [
        'double LoadingScreen::getTargetFrameRate() const',
        'bool LoadingScreen::needToDrawLoadingScreen()', 'void LoadingScreen::refresh(bool force)',
    ]
    for signature in unchanged:
        if body(before, signature) != body(after, signature):
            raise RuntimeError('Loading/graphics behavior changed: ' + signature)
    projected_methods = ['void LoadingScreen::loadingOn()', 'void LoadingScreen::loadingOff()']
    for signature in projected_methods:
        if body(before, signature) != body(projected, signature):
            raise RuntimeError('Original loading lifecycle changed outside reviewed native hooks: ' + signature)
    marker = '        if (mShowWallpaper && mTimer.time_m()'
    before_draw = body(before, 'void LoadingScreen::draw(bool force)')
    after_draw = body(projected, 'void LoadingScreen::draw(bool force)')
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
        'accepted_optimization_production_changes': sorted(changes), 'unchanged_loading_methods': unchanged,
        'opengl_projection_methods': projected_methods + ['void LoadingScreen::draw(bool force)'],
        'opengl_admitted_graphics_service_preserved': True,
        'accepted_optimization_all_other_production_files_unchanged': True,
        'loading_optimization_preserved_in_combined_build': True,
        'source_comparison': 'exact Reporter Git blobs and pinned native frame-copy adaptation; '
                             'original progress/admission bodies and reviewed OpenGL service projection preserved; '
                             'working source bytes after CRLF normalization',
        'frame_copy_upstream': FRAME_COPY_UPSTREAM,
        'frame_copy_port_blob': FRAME_COPY_PORT_BLOB,
        'vulkan_custom_baseline': VULKAN_CUSTOM_BASE,
        'vulkan_donor': VULKAN_DONOR,
        'vulkan_loading_blob': VULKAN_LOADING_BLOB,
        'required_native_loading_tests': sorted(NATIVE_LOADING_TESTS),
        'native_tests_executed_by_this_source_gate': False,
        'save_body_preserved_from': FRAME_COPY_BASE,
        'save_body_only_change': 'request the next loading background immediately before the existing screenshot',
        'unchanged_progress_methods': preserved_progress,
        'candidate_sha256': {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in sorted(changes)},
        'limitations': 'Loading optimization source preservation only. Other combined changes are verified separately '
                       'by the RC1 source plan and feature regressions; native graphics/readiness tests and user '
                       'gameplay are separate.',
    }
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS: exact loading adaptation, accepted progress/admission, OpenGL service projection and save behavior preserved; native execution is a separate required gate')


if __name__ == '__main__':
    main()
