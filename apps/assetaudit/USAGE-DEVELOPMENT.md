# Asset usage follow-up: scoped implementation ledger

Date: 2026-12-01. Base: standalone auditor 71484490b6689a9a32213563d52f0666f754335f.
Branch: experimental/asset-usage-20261201. This branch builds a diagnostic tool;
it does not replace or merge into the user's cumulative game engine.

The user approved a usage-analysis follow-up to the 3,424 raw error findings,
failed-load tracing, shared-cause grouping and safe reuse of previous results.
CURRENT.json version 23 / OMW-MCP-4.3.1 was rechecked before publication.
This work is a scoped diagnostic-tool change, not a full audit or repair of the
user's mod installation. No ESM/ESP, mesh, texture, config, save or mod is changed.

Implementation:
- Native read-only CELL/master/definition export; moved-reference leases and
  tombstones follow this engine's semantics. Inventory, leveled, body/race,
  spell/effect and LAND/LTEX links are exported. Ignored records are skipped.
- Candidate Lua roots include manifests and embedded LUAL. Lua/MWScript literal
  traversal is conservative; dynamic execution remains unresolved.
- Optional saves supply conservative persisted IDs, not full reconstructed state.
- Selected assets and dependencies are fingerprinted and checked with the native
  loaders; strict executable/decoder, VFS, input and dependency bindings guard reuse.
- Runtime collector tails existing native load-error messages, deduplicates them
  and preserves time/origin/context limits. Historical/unbound traces do not
  establish that the current installed bytes failed in gameplay.
- Searchable offline report groups shared missing-resource causes, retains exact
  diagnostics and separately reports prior findings not reproduced.

Validation contract:
- Original native asset fixtures must still pass.
- New native fixtures cover master remapping, deletion, moved leases, CELL
  tombstones, global LTEX overrides, inventory, leveled cycles, grass candidates,
  hidden markers, LUAL, save binding, exact cache reuse and invalidation.
- Python cases cover streamed JSON boundaries, grouping, cache binding, trace
  provenance, partial lines, repeated messages and rotated/truncated logs.
- Windows packaging must execute both native suites and the new scripts using
  the shipped checksum-pinned Python runtime, and verify all PE imports/source bytes.
- Independent source review is required before delivery; source identity and
  synthetic fixture success do not constitute a gameplay/performance claim.

Open limits: complete dynamic Lua/engine consumers, full save reconstruction,
GPU rendering, audio decoding, native crash isolation and the user's current
whole-modlist usage scan are not established. No automatically-safe-to-delete
category is emitted from missing static links. No fix is claimed for town stutter.
