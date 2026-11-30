# clockwork/device

Code that runs rarely: the instance, the device, the swapchain, the pipelines
and the descriptor tables. The renderer builds them at startup and when the
entry changes. Namespace `MWRender::Clockwork::Device`.

Ownership: the main and update threads own the registries under the scene
mutex, the render thread owns device objects, workers own tier work.
