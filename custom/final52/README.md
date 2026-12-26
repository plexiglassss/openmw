# OpenMW 0.52 final cumulative custom baseline

Official upstream final: 6624b6b9355a58d3f6f79a629c9694d904dc1b3c.
Previous tested cumulative custom RC2: 1247c4844250a0855419e12e57a8e74d996620cd.
Merge: 4be8ba3b7ee8187b3a00bdca3df16abe2a917642 (official final first parent; full custom history second).
The historical RC1/RC2 manifests retain their name and original anchors. The new source-plan verifies the entire final merge and all post-merge changes.

Fork of Horripilation (ItsThatNova; GPLv3, upstream OpenMW and other contributors):
https://github.com/ItsThatNova/openmw-fork-of-horripilation
- Clustered lighting: initialise the maximum light count for deterministic defines (344b74081571a01f797dc9205e721f3d1b5950ce).
- CPU skinning: row-parallel SSE affine transform adapted from 65158c21ebc4b52cd070b0dfa86e53a2b48c0b7b; only math is ported. GPU skinning, lazy CPU picking, double buffering, normal/tangent arrays and previous lifetime repairs remain unchanged. Scalar fallback for non-affine or nonfinite input and non-x64.

- Experimental model VBO mode (25f53e838): `[Models] use vertex buffers = true` to opt in (restart required). Default off for NVIDIA and all other drivers. Runs once, after template preparation and before compile/cache publication; skips sky, specialised/dynamic and callback-owned geometry. Does not change existing paging, GPU rig, or priority compile behaviour.

No automatic profiling enabled. Existing command-line startup diagnostics remain opt-in. The cumulative Windows workflow still packages the complete executable, dependency runtime, tools and regression evidence. Native tests and in-game FPS/visual acceptance remain distinct.
