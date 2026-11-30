# clockwork/scene

Code that runs when the world changes rather than every frame: the registries,
the capture of the scene graph, the extractor and the kinds. Namespace
`MWRender::Clockwork::Scene`.

Ownership: the main and update threads own the registries under the scene
mutex, the render thread owns device objects, workers own tier work.
