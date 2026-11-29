// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef OPENMW_VULKAN_PREVIEW_MODEL_H
#define OPENMW_VULKAN_PREVIEW_MODEL_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

namespace Preview
{
    struct Source
    {
        std::filesystem::path path;
        bool archive = false;
    };

    struct Texture
    {
        std::string path;
        std::string source;
        std::uint32_t width = 1, height = 1;
        std::vector<std::uint8_t> rgba{255, 255, 255, 255};
    };

    struct Vertex
    {
        std::array<float, 3> position{};
        std::array<float, 4> color{1, 1, 1, 1};
        std::array<float, 2> uv{};
    };

    struct Mesh
    {
        std::string name;
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::size_t texture = 0;
        bool wrapS = true, wrapT = true;
        bool linear = true;
    };

    struct Model
    {
        std::string path;
        std::string source;
        std::vector<Mesh> meshes;
        std::vector<Texture> textures;
        std::array<double, 3> minimum{}, maximum{};
        std::size_t hiddenNodes = 0;
        std::vector<std::string> warnings;
    };

    Model load(const std::vector<Source>& sources, const std::string& modelPath);
    void inspect(const Model& model, std::ostream& out);
}

#endif
