# clockwork/frame

Code that runs once per frame: the frame driver, record, the dispatches, the
passes, the upload ring and present. Namespace `MWRender::Clockwork::Frame`.
Files here support recording, submission, presentation, or frame diagnostics.

Ownership: the main and update threads own the registries under the scene
mutex, the render thread owns device objects, workers own tier work.
