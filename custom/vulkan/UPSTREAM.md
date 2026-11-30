# Native Vulkan integration provenance

This experimental branch starts at the custom OpenMW 0.52 RC1 commit
`7bc8fd3da202238dc9a4873b4c8a5f1120aaf481` (tree
`3521fd71f7ea47bd8591a7a7c850b1191477bb91`).

The renderer donor is Thomas Portal / OursCodeur’s Clockwork branch:

- Repository: https://gitlab.com/OursCodeur/openmw
- Branch: `clockwork-alpha`
- Pinned commit: `c5e5a9a6362c35512823884753d2d5284af204fa` (19 October 2026)
- Shared ancestor: `baf128a7a8da7b64dbf39aaf6f949b8a5b143de0`
- Upstream pipeline: https://gitlab.com/OursCodeur/openmw/-/pipelines/2963110898

Clockwork owns Vulkan device creation, swapchain presentation, GPU resources,
pipelines and native draw/compute submission. The existing scene graph is the
CPU scene source. This is the game engine backend; the earlier standalone asset
preview is a separate experiment.

## Integration boundaries

The transplant retains the custom engine’s Lua/LuaJIT and sol3 runtime,
serialization and save format, asynchronous save writer, saved AI target remap,
existing settings defaults and in-game controls. Clockwork’s bundled Luau
migration and unrelated scripting edits are excluded.

Current distant-object selection, cache generations, bounded preparation,
coverage handover and exact ray queries remain in ObjectPaging. Its completed
scene graphs are captured by Clockwork and drawn through Vulkan. This branch
does not use Clockwork’s alternative GPU-resident paging selection algorithm.

Location rendering profiles and their ordinary-versus-profile normal/specular
map choices are carried into the native scene/material data. Inventory preview
views retain their explicit profile override. Current live weather records
remain authoritative instead of restoring the donor’s old weather constructor
or removed model settings. Save/loading framebuffer requests name a specific
frame and GUI boundary in both backends.

OpenGL remains the default renderer. The separate package and copied-profile
launcher select Vulkan explicitly. See `VULKAN-EXPERIMENTAL.txt` for installation
and profile isolation instructions.

## Evidence and limits

Upstream pipeline results are evidence for the donor only. They do not validate
this combined source. The experimental workflow separately runs inherited
custom-engine preservation gates, the Vulkan Windows build and native GPU
regressions. Passing source checks or compilation alone is not a gameplay or
modlist compatibility result. Exact execution logs and any skipped GPU tests
must accompany an acceptance decision.

The host-game gate runs OpenMW's pinned open example game with the preserved
Lua host: controlled horizontal movement, screenshots, a saved state, movement
away from that state, reload and position restoration, then clean shutdown.
It requires native Vulkan capture metadata and active core/synchronization
validation. The isolated fixture supplies missing texture aliases from that
same game's artwork and omits unavailable commercial weather-particle meshes.
It is not a Morrowind modlist playthrough or a hardware performance comparison.

The material preparation catalogue discovers registered known model formats
without feeding invalid empty resources to their parsers. Real model loading
still goes through SceneManager. Its cache identity version changes with this
discovery representation, and a regression test forbids dummy parse calls.

The 21 November user configuration includes an external post-processing chain
(`ssao_hq`, underwater effects, clouds, godrays, wetworld, bloomlinear, hdr,
war_adjustments, SSR, sunshafts, water and detd_rainbows). The external effect
sources are not part of this repository; their complete runtime compatibility
has not been established by the built-in effect tests. Lumenaire’s generated
lighting addon and shared lighting profiles are separate from that effect chain.

No original save or active user installation is modified by this branch. No
performance improvement or native Vulkan frame-generation support is claimed
without corresponding runtime evidence.
