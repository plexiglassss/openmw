# Experimental Vulkan asset preview

This is the first isolated renderer experiment for the current custom OpenMW 0.52 RC1 source tree. It reads real Morrowind NIF assets through the current engine's NIF parser and virtual filesystem, uploads their static geometry and base textures to Vulkan, and renders them through VulkanSceneGraph. It also supports a headless Vulkan image capture with validation and CPU readback.

**This executable is an asset preview, not a playable Vulkan version of OpenMW.** It does not implement cells, actors, gameplay, Lua, game UI, save loading, or the normal engine's lighting. The experimental branch keeps the normal engine source and renderer intact. No existing `openmw.exe`, settings, plugins, or saves need to be replaced to use this tool.

## Running the preview

Keep the preview package in its own directory. It contains `openmw-vulkan-preview.exe` on Windows, its runtime dependencies, and an adjacent `shaders` directory. A Vulkan-capable driver is needed for rendering. `--inspect` parses assets without creating a Vulkan device.

Use an actual static model from your own Morrowind/mod installation. Substitute the model path and directories in these examples:

```powershell
.\openmw-vulkan-preview.exe --bsa "F:\Morrowind\Data Files\Morrowind.bsa" --data "F:\Morrowind\Data Files" --model "meshes\path\static-model.nif"
```

The default opens an orbitable window. Use the mouse to orbit, pan, and zoom; Escape closes it. `--front` selects an orthographic front view. `--frames 30` closes after 30 rendered frames, which is useful for startup checks.

```powershell
.\openmw-vulkan-preview.exe --data "F:\My Mod\Data Files" --model "meshes\path\static-model.nif" --inspect
.\openmw-vulkan-preview.exe --data "F:\My Mod\Data Files" --model "meshes\path\static-model.nif" --front --offscreen preview.ppm --width 1280 --height 720
```

`--offscreen` creates a real Vulkan graphics device and framebuffer, draws the model, copies the result into host-visible memory, and writes a binary PPM image. It does not use an OpenGL context, software image painter, or an image of a previous engine frame. A software Vulkan driver such as Mesa lavapipe is suitable for functional tests; those results say nothing about performance on a gaming GPU.

Add `--validate` when the Khronos validation layer is installed. The program requires the layer when this flag is present and exits with a failure if validation reports an error. It does not silently label a run as validated when the layer is missing.

### Source order

Repeat `--bsa` and `--data` from lowest to highest priority. The last source wins for matching normalized asset paths. This is the current OpenMW VFS implementation, including case-insensitive path normalization. The tool does not read or change `openmw.cfg`; pass only the source directories and archives needed by the asset being inspected.

```powershell
.\openmw-vulkan-preview.exe --bsa "F:\Morrowind\Data Files\Morrowind.bsa" --data "F:\Morrowind\Data Files" --data "F:\My Texture Replacer" --model "meshes\path\static-model.nif" --inspect
```

`--inspect` prints JSON with the model's winning source, mesh/triangle counts, transformed bounds, skipped hidden-node count, resolved base textures and their sources, and explicit preview warnings. Texture lookup prefers an existing DDS replacement for a NIF's TGA reference, as OpenMW does.

## What this milestone renders

The preview accepts Morrowind NIF version 4.0.0.2 with static `NiNode`, `NiTriShape`, and `NiTriStrips` nodes. It applies inherited transforms, material diffuse color, vertex colors, base texture coordinates, and texture wrapping. Hidden geometry, collision-root geometry, avoidance geometry, and `MRK` markers are excluded. Loose files and uncompressed Morrowind BSA archives are read using the current source tree.

Base images are decoded through OSG's image plugins and copied into Vulkan RGBA textures. TGA, uncompressed DDS, and DXT1/S3TC DDS have executed regression coverage. Other formats depend on the shipped image decoders and are not thereby proven compatible. DDS and TGA orientation follows the current engine's conventions. This experiment intentionally retains OSG's parser/math/image dependencies while replacing the actual graphics API for this small target.

The preview is unlit, opaque, and two-sided. It uses only the base texture level; no anisotropic filtering, mipmap parity, automatic companion maps, or engine gamma/postprocessing is claimed. Some non-texturing NIF properties are reported as ignored in the preview's warnings. These limitations apply to this separate asset tool. They do not change the normal game's quality or settings.

The program rejects unsupported animation controllers, skinning, particles, billboard/LOD/switch nodes, alpha blending/testing, embedded textures, dynamic effects, and extra texture stages. Missing images fail explicitly. This prevents a partial static model from being presented as a complete conversion of a more complicated asset.

## Building

The standalone CMake project requires a C++20 compiler, CMake 3.24+, Vulkan 1.1 headers/loader, a build-time `glslangValidator`, OSG 3.6 with `osgDB` image plugins, and Bullet Collision/LinearMath. Bullet is needed by the current NIF node implementation even though the preview runs no physics simulation. VulkanSceneGraph v1.1.18 is fetched at an immutable commit and checked against a SHA-256 archive digest; see `PROVENANCE.md`.

```sh
cmake -S custom/vulkan-preview -B build/vulkan-preview -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/vulkan-preview --parallel 4
ctest --test-dir build/vulkan-preview --output-on-failure
cmake --install build/vulkan-preview --prefix preview-package --component VulkanPreview
```

This does not configure or build OpenMW's normal game target. Runtime OSG/Bullet/image-plugin dependencies must accompany a Windows package. Installing only the `VulkanPreview` component avoids including VSG's development headers and static libraries.

For cross-host CI, `-DPREVIEW_PRECOMPILED_SHADER_DIR=<directory>` accepts `preview.vert.spv` and `preview.frag.spv` produced from the same source commit by the Linux build. In that mode a Windows shader compiler is not required. The workflow must preserve the exact source/artifact pairing; arbitrary downloaded or stale SPIR-V is not an accepted replacement. The default build compiles the GLSL locally.

## Validation

The fixtures are generated from original Python code. They contain no Morrowind assets and require no installed game. The test executes the real source-tree parser, archive reader, virtual filesystem, and executable. It checks transformed geometry, hidden nodes, triangle strips, source precedence, case normalization, BSA reading, DDS substitution, and meaningful malformed/unsupported inputs.

```sh
python custom/vulkan-preview/tests/smoke.py --exe build/vulkan-preview/openmw-vulkan-preview --work build/preview-cpu --cpu-only
python custom/vulkan-preview/tests/smoke.py --exe build/vulkan-preview/openmw-vulkan-preview --work build/preview-gpu
```

The second command requires a working Vulkan ICD and `VK_LAYER_KHRONOS_validation`. It renders six captures and checks actual sampled pixels for texture quadrants/orientation, VFS overrides, triangle strips, combined material/vertex colors, and uncompressed/S3TC DDS loading. It also verifies the cleared border and zero reported validation errors. Execution commands, stdout/stderr, exit statuses, sampled pixels, and capture hashes are recorded in `execution.json` beside the PPM files.

For CTest integration, configure with `-DPREVIEW_ENABLE_GPU_TESTS=ON`. Keep it off on CI hosts without a Vulkan driver; a successful CPU test is not a rendering test.

## Work remaining before a playable backend

| Area | Required work beyond this asset preview |
|---|---|
| Live scene | A renderer interface around the current engine's cell/object lifecycle, paging, culling, streaming, transforms, and resource lifetime |
| Materials and lighting | NIF material parity, normal/specular/parallax maps, transparency, correct ambient and point lights, existing lighting profiles, shadows, fog, gamma, and reproducible A/B comparisons |
| Animation | Current skeleton/morph/particle semantics, attachments, first-person animation, and GPU resource synchronization |
| World | Terrain, distant terrain/objects, groundcover, weather, water/reflections/ripples, and matched view distances |
| Postprocessing | Reimplement the current shader-chain interface and Lua postprocessing bindings with Vulkan/SPIR-V resources; existing OpenGL effects cannot simply be enabled on this pipeline |
| UI and maps | MyGUI/Lua UI rendering, inventory previews, local/world maps, fog of war, loading/video/screenshots, and input/window behavior |
| Custom frame generation | The current DLL intercepts OpenGL and runs GLSL compute. A Vulkan presentation/interpolation implementation needs separate work |
| Release acceptance | Windows driver coverage, long-session resource checks, save/load regression coverage using copies, visual parity, and performance measured on the user's hardware |

The existing `vsgopenmw` renderer rewrite is useful reference material, but its current master is based on OpenMW 0.49 and documents incomplete feature parity and a troubled attempt to merge newer gameplay. Importing it wholesale would conflict with retaining the current custom 0.52 behavior. This experiment begins from the current custom tree and adds an independent, limited graphics path instead. The ordinary engine remains the gameplay baseline throughout the migration.
