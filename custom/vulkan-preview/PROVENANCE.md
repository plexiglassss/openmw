# Source and dependency provenance

## Engine base

Initial experiment base: `plexiglassss/openmw`, `openmw-0.52-rc1-custom`, commit `e0e11148592690f5381bd613e0d24328b3101502` (29 November 2026). The experiment may subsequently incorporate accepted backports by ordinary Git ancestry; its build identifies the actual commit. The CMake source list compiles parser/VFS files from that checked-out source tree without copying or modifying them.

The explicitly reused implementation areas are:

- `components/nif`: current NIF binary parsing, records, transforms, and validation.
- `components/vfs`: current normalized-path lookup and source precedence.
- `components/bsa/bsafile.cpp`: current Morrowind BSA reader.
- `components/files`, `components/platform/file*`, `components/debug`, `components/toutf8`, and `extern/smhasher`: the small dependencies required by those existing implementations.

The exact file list is in `CMakeLists.txt`. No older vsgopenmw gameplay, Lua, UI, or save implementation is included. The texture lookup helper follows the lookup order in the current `components/misc/resourcehelpers.cpp`; image orientation and TGA alpha handling follow the current `components/resource/imagemanager.cpp`. Actual decoding is performed by OSG's image readers without creating an OpenGL context.

New preview sources, shaders, and synthetic fixture/test code use the repository's GPL-3.0-or-later license. The repository's `LICENSE` is included in the installed preview component. The synthetic fixtures are generated locally and contain no third-party game assets.

## VulkanSceneGraph

- Project: <https://github.com/vsg-dev/VulkanSceneGraph>
- Tag: `v1.1.18`
- Commit: `f0110c5fc83858d662101cdcb2018d38b43a1054`
- Source archive: <https://codeload.github.com/vsg-dev/VulkanSceneGraph/tar.gz/f0110c5fc83858d662101cdcb2018d38b43a1054>
- Archive SHA-256: `9f606ccaacb136109a9b2205fcc932afe4761a70237f978a0b2cb9680187f60b`
- License: MIT; its full `LICENSE.md` is copied to `licenses/VulkanSceneGraph-LICENSE.md` during installation.

The renderer uses VSG's Vulkan instance/device/resource/command abstractions, camera, window, and trackball. Graphics shaders are original small GLSL 450 preview shaders compiled to SPIR-V targeting Vulkan 1.1. Runtime shader compilation and vsgXchange are not needed.

VSG API usage was checked against the pinned source headers and the project's `vsgdraw`/`vsgheadless` examples. The preview's asset conversion, render pass, readback, validation accounting, and test logic are contained in this directory.

## Context for the migration

These primary sources informed the design; they are not incorporated as an alternate game engine:

- OpenMW Vulkan proposal: <https://gitlab.com/OpenMW/openmw/-/work_items/8000>
- vsgopenmw rewrite description: <https://github.com/vsgopenmw-dev/vsgopenmw/blob/2830e7e2b4f18ef08ee24eff45a13568ec917061/vsgopenmw-readme.md>
- vsgopenmw merge status/known bugs: <https://github.com/vsgopenmw-dev/vsgopenmw/blob/2830e7e2b4f18ef08ee24eff45a13568ec917061/VSG_MERGE_PLAN.md>
- vsgopenmw feature-parity roadmap: <https://github.com/vsgopenmw-dev/vsgopenmw/blob/2830e7e2b4f18ef08ee24eff45a13568ec917061/vsgopenmw-roadmap.doc>
- VSG platform build documentation: <https://github.com/vsg-dev/VulkanSceneGraph/blob/f0110c5fc83858d662101cdcb2018d38b43a1054/INSTALL.md>

At the inspected vsgopenmw commit, the public README still identifies its baseline as 0.49.0. Its own roadmap lists missing normal maps, paged instanced objects, water ripples, weather particles, alpha-to-coverage, and several NIF features. The merge plan records the need to revisit the 0.49-to-0.51 integration and a known movement problem. These are reasons to reuse ideas selectively while retaining the current custom engine's independent gameplay lineage.
