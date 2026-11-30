# files/shaders/clockwork

The Clockwork shaders: the compute passes and the draw stages the Vulkan
renderer compiles to SPIR-V. The classic renderer keeps its own shaders under
`files/shaders/compatibility` and `files/shaders/lib`.

Ownership: the main and update threads own the registries under the scene
mutex, the render thread owns device objects, workers own tier work.
