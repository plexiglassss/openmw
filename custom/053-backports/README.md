# Selected OpenMW 0.53 changes for the cumulative custom 0.52 RC1

This remains the custom **0.52 RC1** engine. It selectively ports changes reviewed
against `e0e11148592690f5381bd613e0d24328b3101502`, including that build's Custom
settings scrolling and stat colours. It does not replace the engine with 0.53.

## Included

| Upstream change | Result in this branch |
| --- | --- |
| [!5754](https://gitlab.com/OpenMW/openmw/-/merge_requests/5754), `086836dd7678d71eb8ac7160cebcdea8119a5810` | Buffer complete ESM/save records and fill their lengths in memory, avoiding backward seeks for every record and subrecord. Retain cached encoded records and the custom atomic worker-based save writer. |
| [!5674](https://gitlab.com/OpenMW/openmw/-/merge_requests/5674), `06a88fe9926a7dcd6336054ecf199344e1f25d87` | Request SQLite WAL for the navmesh cache; use NORMAL synchronization only after WAL is confirmed, with a working rollback-journal fallback. This affects the rebuildable navigation cache, not save-file publication. |
| [!5782](https://gitlab.com/OpenMW/openmw/-/merge_requests/5782), `d9b61c60297ef2d5fea562a32bb8fab873d01d59` | Prevent SafePtr from retaining unregistered objects whose destruction would not invalidate a cached pointer. |
| [!5780](https://gitlab.com/OpenMW/openmw/-/merge_requests/5780), `787892c6322c5a094c7780df66e760d9e7f5f786` | Mark changed ownership and charge for saving and route Lua lock changes through the shared methods. Also fix zero-level locks, where changing locked state need not change the numeric lock level. |
| [!5793](https://gitlab.com/OpenMW/openmw/-/merge_requests/5793), `2e8e9c220e59976e44cdb3b5a4b4be20895bb041` | Display progress during the existing startup cell-reference scan, discard stale progress between phases, and keep the window responsive during work without progress updates. There is no additional scan or post-load waiting stage. |
| [!5788](https://gitlab.com/OpenMW/openmw/-/merge_requests/5788), `d559b39faf7c357ffe2b7727794210899597d56c` | Capture the requested frame for loading/saving backgrounds so an older render frame or swap-buffer image cannot replace it. Preserve the custom progress batching, admitted graphics work and asynchronous save publication. |

The save/content format version remains unchanged. Existing saved-AI target
remapping, stock menu layout, Custom settings, automatic negative-light handling,
world-map/Smart Map work, view distance, scenery readiness and frame-generation
separation remain part of the cumulative branch.

## Deliberately retained custom implementations

Upstream !5778's chunked/temporary-file save path is already superseded by the
custom asynchronous durable atomic writer. Upstream !5809's reference-search
improvement is already superseded by the custom transient per-type cell-reference
indexes. Neither custom implementation is replaced by the narrower upstream one.

The broader !5762 SQLite error-type/diagnostic refactor is outside this batch.
Unmerged proposals and the older Vulkan engine fork are not imported into the
normal engine.

## Verification

The normal cumulative Windows workflow compiles the current sources, runs all
inherited native and fallback-mode suites, and requires the selected backport
regressions by exact test identity with `verify-tests.py`. The package includes
`backport-native-verification.json` and the full native XML results. Source-plan
and historical preservation gates retain their independent baselines.

The frame-copy tests execute the actual production callback/selection bodies,
with portable Windows coverage and actual OSG texture copies on Linux Mesa/EGL.
Two deliberately broken variants must compile and reproduce the specific bad
capture, so a build failure cannot masquerade as a useful negative test. See
`LOADING-FRAME-COPY.md` and `loading-frame-copy-tests.json` in the package.

Before promoting a build, compare every predecessor execution record with:

```text
python custom/053-backports/verify-tests.py --current NEW_EVIDENCE --predecessor PREVIOUS_EVIDENCE --output comparison.json
```

This rejects missing, failed, disabled, skipped or unexecuted previous cases. The
preceding accepted run is [run 231](https://github.com/plexiglassss/openmw/actions/runs/46297757910);
its native-evidence ZIP has SHA-256
`42045a3d76ba829fd0a17162f4885743b0da72bfa93172f5908b31980336a2fd`.

Native and graphics regressions do not establish FPS gains, installed-modlist
compatibility or the visual result in a particular save. Those require running
the user's game. Upstream performance percentages are not estimates for this
custom engine, which already has its own save and loading optimizations.

## Installing the complete Windows package

Use the artifact named `openmw-0.52-rc1-custom-windows-complete-<commit>` from a
successful reviewed run. It is a complete cumulative engine distribution: extract
it into a new engine directory and point the existing shortcut/launcher at that
directory. **Do not install an author's 0.53 build first.** Keep the previous
engine directory available for rollback. The existing user configuration, mods
and saves remain in their usual locations; no save conversion is part of this
update.

This engine package is separate from optional mod-adapter ZIPs. When applying an
author update plus a custom mod override, install the author's update first and
then the matching override; follow the particular adapter's instructions. The
Vulkan experiment is a separate branch and is not an engine replacement package.
