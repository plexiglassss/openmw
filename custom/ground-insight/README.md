# Ground Insight diagnostic

Base: c387788b9239ae511c5ca39a4fa87a9f45664499 (combined RC2 rings, shoreline waves and weather diagnostics).

## Native use

Open the console, enter `TFH` (ToggleFullHelp), close the console and point at exterior Morrowind terrain within a diagnostic ray range of 2048 world units measured from the camera. A separate native Ground Insight tooltip appears when there is no focused object and the diagnostic ray hits terrain. Enter TFH again to turn it off. Existing TFH object information is unchanged. Diagnostic raycasts are limited to about 5 Hz and independent of normal terrain-obstructs-focus settings.

The displayed texture is the raw 16x16 LAND/VTEX tile (zero-based indices) at the hit point, resolved through the winning LAND plugin's palette and VFS. It is not the blended rendered pixel. VTEX -1 denotes absent texture data; unresolved LTEX uses the default fallback and is marked. The nearest authored groundcover placement within 128 horizontal world units is reported, using the groundcover store's override/deletion order. That is not a mesh triangle hit or a guarantee of rendering (density, view distance, culling, missing assets and settings can suppress it). Non-grass ordinary statics are not counted. No grass-generation rules, rendering, records, settings or saves are modified. There is a bounded eight-cell lazy diagnostic cache; the first inspected cell may require reading its groundcover references.

## Lua integration

`nearby.inspectGround(position)` accepts a world-space hit position and returns nil outside TES3 exteriors, out of range, or without LAND. Call only when the diagnostic setting is enabled, using an existing terrain ray hit, and at most around 5 Hz. On stock engines feature-detect the function safely. The result contains cellX, cellY, tileX, tileY, vtex, landPlugin, texture, textureProvider, textureResolved, textureExists, groundcoverEnabled, groundcoverDensity, grassAvailable, grassRadius, grassCount; when a placement is found also grassMesh, grassRefId, grassDistance, grassZ, grassProvider, grassMeshExists. Only interpret grassCount when grassAvailable is true. If groundcover was disabled at startup the engine did not load its placement records; the diagnostic marks them unavailable rather than claiming zero placements.

The current IER/Object Insight Tooltip Lua archive is not part of this engine repository. The native TFH tooltip is a working-path candidate independent of the mod, and the new API is intended for subsequent integration into the exact installed Lua source. No assertion of runtime validation is made.

## Validation checklist

- Raw LAND tile coordinates at positive and negative world positions and across cell boundaries.
- VTEX 0, nonzero palette and missing palette/asset; match editor/generator data.
- Grass placement override/deletion, empty areas, radius crossing a cell seam, density disabled, missing NIF.
- Exterior to interior, no focus, inventory, menu, new/load game; no stale diagnostic.
- Existing object tooltip, IER and other native systems unchanged when TFH is off.
- Full Windows build, source preservation gate and actual in-game tests required.
