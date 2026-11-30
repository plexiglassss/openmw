# components/vulkan

The Vulkan device library: instance and device creation, memory, command
pools, descriptors and the frame ring. It knows nothing about Morrowind, so
the renderer and the tools can both use it. `frame*` and `descriptors*` are
its hot files.

Ownership: the main and update threads own the registries under the scene
mutex, the render thread owns device objects, workers own tier work.
