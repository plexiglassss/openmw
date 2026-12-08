# OpenMW 0.52.0 RC2 — cumulative custom engine

Official upstream RC2 tag: `openmw-52-rc2` at 6faeafe1b60997cb2234b1a0d682f4cd451c77c4.
Preserved original RC1 custom branch: `openmw-0.52-rc1-custom`, recorded full source head `2b35648a03f045cdbf0adbeff455d01bdb1ad957`.

The new `openmw-0.52-rc2-custom` branch has a true two-parent Git merge, with original RC1 custom history and the RC2 release tag as ancestors. Seven overlapping C++ areas were combined manually: native startup, Lua UI lifetime/resource ownership, cursor inheritance, and parallel VFS loading with stock RC2 progress. `verify-source.py` checks every tracked file's physical blob and the unchanged exclusive paths from both source histories.

Use the official RC2 `2026-11-05` Windows dependency bundle, not the RC1 `2026-10-10` bundle. Current source reports use `rc2-*` names, while prior reports remain historical evidence. A successfully merged source tree alone is not native test or gameplay proof.

Use a new install directory for the verified custom RC2 build and preserve the older executable for rollback. The uploaded official RC2 Windows installer is stock OpenMW, not our modified engine. Keep your OpenMW mod data, configuration, shaders, profiles and saves independent.
