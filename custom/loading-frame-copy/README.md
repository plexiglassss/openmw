# Loading and saving background frame copy

This ports upstream [OpenMW !5788](https://gitlab.com/OpenMW/openmw/-/merge_requests/5788),
merge commit `d559b39faf7c357ffe2b7727794210899597d56c`, onto the cumulative
0.52 RC1 tree at `e0e11148592690f5381bd613e0d24328b3101502`.

The previous loading background callback was attached to the main camera and
used a mutable one-shot flag. It could capture an older framebuffer containing
the menu, or run against a frame already in flight when the request was made.

The port follows upstream's frame-numbered requests. A GUI-camera callback
captures the requested image before GUI drawing for ordinary transitions. Save
screenshots explicitly request an after-GUI copy of the same frame; the loading
screen reuses that copy on the immediately following frame instead of reading
an arbitrary older swap-buffer image. The request shared with the render thread
is atomic. The existing texture orientation and viewport dimensions are kept.

## Cumulative behavior retained

The custom forced refresh API, nested loading scopes, progress counter batching,
draw admission, graphics compilation budget, traversal order and frame advance
remain unchanged. Saving still captures its thumbnail before the progress
overlay, performs serialization on the owning thread, writes immutable bytes
through the existing asynchronous atomic-publication helper, and updates slot
metadata only after success. The only change inside `StateManager::saveGame`
is the frame-copy request immediately before its existing screenshot call.

No optional Frame Generation implementation is changed. Its existing real-GL
framebuffer retention regression must continue to run separately.

The loading-quality gate retains the historical Reporter blobs and pins the
complete reviewed LoadingScreen port blob. It checks every progress method and
the complete draw method, allowing only the callback-selection rename. It also
compares the save body to the preceding cumulative version after removing the
single reviewed screenshot hook. The immutable RC1 inventory remains unchanged;
the integrating branch must update its normal source plan for these edits.

## Focused regression commands

From the repository root, the portable fixture runs with Python and a C++20
compiler (MSVC or GCC):

```
python custom/loading-frame-copy/test-frame-copy.py --output loading-frame-copy-tests.json
python custom/performance-tests/test-loading-progress.py --output loading-progress-tests.json
python custom/performance-tests/verify-loading-quality.py --output loading-quality-preservation.json
```

The quality gate requires the reviewed source to be committed. The graphics
fixture uses the same production callback and selection bodies with actual OSG
textures and a surfaceless EGL context:

```
python3 custom/loading-frame-copy/test-frame-copy.py --graphics --output loading-frame-copy-gl.json
```

It needs `g++`, OSG/OpenThreads, GL/EGL headers and libraries, and a Mesa software
renderer. These dependencies are already installed by the cumulative workflow's
`GLRegression` job. The script itself invokes the full compiler command.

Both modes exercise delayed older rendering, after-GUI screenshot capture,
retention while the driver exposes a stale back buffer, repeated loading draws,
before-GUI capture for a subsequent transition, window resizing and unsigned
frame-number wrapping. Two mutation controls must compile, execute and fail at
the intended incorrect capture: removing the frame guard and recapturing the
already saved screenshot. A compilation failure is not counted as a reproduced
regression.

The graphics fixture executes real OSG framebuffer-to-texture copies, but uses
small MyGUI widget/viewer boundaries. Full Windows compilation, the cumulative
native suite, optional FG tests and in-game appearance remain separate evidence.
