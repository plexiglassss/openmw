#ifndef OPENMW_COMPONENTS_SETTINGS_RENDERERENTRY_H
#define OPENMW_COMPONENTS_SETTINGS_RENDERERENTRY_H

namespace Settings
{
    enum class RendererEntry
    {
        OpenGL,
        Vulkan14,
        Vulkan13,
        Vulkan12,
    };

    /// The validation layer parts a Vulkan entry runs.
    struct ValidationModes
    {
        bool mCore = false;
        bool mSync = false;
        bool mGpu = false;

        bool any() const { return mCore || mSync || mGpu; }
    };
}

#endif
