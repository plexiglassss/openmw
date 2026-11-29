// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef OPENMW_VULKAN_PREVIEW_RENDERER_H
#define OPENMW_VULKAN_PREVIEW_RENDERER_H

#include "model.hpp"

namespace Preview
{
    struct RenderOptions
    {
        std::filesystem::path shaders;
        std::filesystem::path output;
        std::uint32_t width = 640, height = 480;
        bool validation = false;
        bool front = false;
        int frames = -1;
    };
    void render(const Model& model, const RenderOptions& options);
}
#endif
