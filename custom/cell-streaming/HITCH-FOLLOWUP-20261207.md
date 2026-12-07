# Exterior preload follow-up, 7 December 2026

Based on the cumulative RC1 tree `30719c0c8d19a78e50762f9e09229b74767efe6e`
at `ac63dfc026fa6ae2a3a345bd99a49bd51c670ce7`, identical to the delivered
`f6ef812b63` engine tree. This is a focused resource-prediction and cache-admission
repair; ordinary scene activation still runs synchronously on its owner thread.

## Evidence and limits

The supplied `openmw(20261207-093146).zip` has SHA-256
`6e77ea888834bf0f8d937990068b93ce56125db5111192c4ab987de170c46425`.
Its log contains 30 ordinary exterior-grid shifts, six interior-to-exterior
arrivals and one exterior save arrival. Ordinary grid operations have median
88.562 ms and maximum 968.377 ms. These are grid-operation timings, not a
continuous series of complete rendered-frame times.

At 08:57:22–23, the 968.377 ms grid operation spends 960.642 ms inserting
destination cells. Pelagiad's insertion takes 873.062 ms, including 854.489 ms
rendering and 654.425 ms preparing 14 previously unavailable templates. Terrain
wait is 0.5508 ms and navigation update 0.9006 ms. These timings nest and must not
be added together. Existing logging does not identify those 14 model paths.

Other crossings have substantial warm actor construction, and one recorded
post-load frame spends 143.591 ms in Lua finish after an 89.745 ms grid operation.
Some exterior arrivals spend hundreds of milliseconds in loading-progress
callbacks, which include actual input/OSG/graphics work. No single resource fix
is evidence that every visible hitch has been eliminated.

## Resource prediction

Preload snapshots retain the exact requested model as well as a distinct animated
variant when it exists. Previously, unconditional actor-path correction could
replace the exact body/equipment model that normal attachment would later request.
Optional weapon and shield sheathing models are collected from immutable base
inventories and already-existing equipped inventories under captured settings.
Prediction uses the rendering path's gendered equipment fallback. It never creates
an inventory, chooses a leveled spawn, advances the game RNG or runs a script.

Missing optional files retain ordinary demand loading. Existing cancellation,
per-job slicing, resource retention and global detached-instance limits remain in
force. Extra predictions are resource warming, not live actor assembly or early
physics/navigation publication.

## Admission at a full cache

Nearby door destinations used to refresh every entry in a full cache before the
next exterior border requested admission. The normal one-second recency protection
could then reject that border every frame. Reordering requests alone does not fix
an already-full, continuously refreshed cache.

Exterior-border admission now precedes door prediction and may reclaim a lower
priority prediction. Actual required exterior arrivals have the highest priority.
Within a priority, nearest-first admission and the existing recency/cost retention
policy remain in use. Priority expires independently after one second without a
request at that priority: an ordinary door hit cannot renew an old arrival lease.
Expired requests can acquire a fresh, lower priority when the route changes.

The configured cache capacity is unchanged, including zero-capacity behavior.
When a deliberately small cache is filled by current border/required requests,
optional door prediction can wait; the door's actual loading path remains intact.
This is a priority policy, not a guarantee that every speculative destination fits.

## Diagnostics

Each cell arrival reports whether its resource job was admitted, pending or
complete, the completed worker's queue/work time and asset counts, and cumulative
admission/priority-eviction counters. In-progress worker counters are never read.
Existing slow loading summaries gain bounded model-path/reason records and
admitted loading-draw phase times. Paths are escaped onto one line; diagnostic
records do not retain scene graphs or alter cache-hit loading.

Loading presentation frequency, incremental graphics-compile allowances, forced
refresh, framebuffer-copy semantics and readiness waits are preserved. This
revision does not lower draw distance, delay required visible objects, change
plugins/saves/Lua storage, or add content-specific exceptions.

## Validation and in-game comparison

Native component tests cover priority leases, full-cache starvation, required
arrival protection and invalid clocks. `test-transition-preload.py` executes the
actual admission and door-grid method bodies with counted resources/queue doubles,
including repeated door refresh, stable border work, tiny/disabled caches and
recovery after a route is abandoned. The actor-preload fixture executes the real
worker methods; engine tests cover dependency selection. Loading diagnostics tests
exercise fixed bounds, escaped paths, producer/wait reasons and session/thread
isolation. These correctness tests do not measure the user's modded frame rate.

The Windows cumulative workflow builds the entire current engine and tools, runs
the native component/engine/control suites and checks the portable distribution.
The separate graphics job retains real OSG/Mesa scenery and capture regressions.
Published build results, source identity and gameplay acceptance are distinct.

To compare in game, use the same save and ordinary-speed route through the same
cell boundaries, including a first visit and a return traversal. Keep graphics,
mods and cache settings fixed. Compare ordinary grid shifts separately from
door/exterior arrivals and save loads. The new job status and slow-template paths
allow any remaining boundary misses to be traced instead of inferred from totals.
