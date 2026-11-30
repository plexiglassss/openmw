#include "shadertemplates.hpp"

#include <components/vulkan/bindings.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace TestingOpenMW
{
    namespace
    {
        constexpr Shader::ProgramCapability sMaterial
            = Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial;
        constexpr Shader::ProgramCapability sObject = sMaterial | Shader::ProgramCapability::UberMaterial;

        constexpr std::array sObjectMaps = { "diffuseMap", "darkMap", "detailMap", "decalMap", "emissiveMap",
            "normalMap", "envMap", "specularMap", "bumpMap", "glossMap" };

        ShaderTemplate pair(
            const std::string& name, Shader::ShaderManager::DefineMap defines, Shader::ProgramCapability capabilities)
        {
            // getInstancedProgram reads the shader's defines.
            for (const char* map : sObjectMaps)
                defines.emplace(map, "0");
            return { name + ".vert", name + ".frag", std::move(defines), capabilities };
        }

        ShaderTemplate fullscreen(const std::string& fragment, Shader::ShaderManager::DefineMap defines)
        {
            return { "fullscreen_tri.vert", fragment, std::move(defines), Shader::ProgramCapability::None };
        }

        struct ScannedTree
        {
            std::size_t mFiles = 0;
            std::uintmax_t mBytes = 0;
            std::filesystem::file_time_type mNewest;
            std::set<std::string> mTokens;
            std::set<std::string> mIterators;
        };

        // Rescans a tree only when its files change.
        const ScannedTree& scanTree(const std::filesystem::path& dir)
        {
            static std::map<std::filesystem::path, ScannedTree> cache;
            ScannedTree scanned;
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(dir))
            {
                if (!entry.is_regular_file())
                    continue;
                ++scanned.mFiles;
                scanned.mBytes += entry.file_size();
                scanned.mNewest = std::max(scanned.mNewest, entry.last_write_time());
                files.push_back(entry.path());
            }
            ScannedTree& cached = cache[dir];
            if (cached.mFiles == scanned.mFiles && cached.mBytes == scanned.mBytes && cached.mNewest == scanned.mNewest)
                return cached;
            const std::regex token("@([A-Za-z_][A-Za-z0-9_]*)");
            const std::regex iterator("@foreach\\s+([A-Za-z_][A-Za-z0-9_]*)");
            for (const std::filesystem::path& file : files)
            {
                std::ifstream stream(file);
                std::stringstream buffer;
                buffer << stream.rdbuf();
                const std::string source = buffer.str();
                for (auto it = std::sregex_iterator(source.begin(), source.end(), iterator);
                     it != std::sregex_iterator(); ++it)
                    scanned.mIterators.insert((*it)[1].str());
                for (auto it = std::sregex_iterator(source.begin(), source.end(), token); it != std::sregex_iterator();
                     ++it)
                    scanned.mTokens.insert((*it)[1].str());
            }
            cached = std::move(scanned);
            return cached;
        }
    }

    std::string shaderTemplateLabel(const ShaderTemplate& entry)
    {
        std::string label = entry.mFragment;
        const std::size_t dot = label.rfind('.');
        if (dot != std::string::npos)
            label.erase(dot);
        std::replace(label.begin(), label.end(), '/', '_');
        return label;
    }

    const std::vector<ShaderTemplate>& shaderTemplates()
    {
        static const std::vector<ShaderTemplate> templates = {
            pair("objects", {}, sObject),
            pair("objects",
                { { "diffuseMap", "1" }, { "darkMap", "1" }, { "detailMap", "1" }, { "decalMap", "1" },
                    { "emissiveMap", "1" }, { "normalMap", "1" }, { "envMap", "1" }, { "specularMap", "1" },
                    { "bumpMap", "1" }, { "glossMap", "1" } },
                sObject),
            pair("objects", { { "diffuseMap", "1" }, { "normalMap", "1" }, { "parallax", "1" } }, sObject),
            pair("objects", { { "diffuseMap", "1" }, { "diffuseParallax", "1" } }, sObject),
            pair("terrain", { { "normalMap", "1" }, { "blendMap", "1" } }, sMaterial),
            pair("groundcover", { { "diffuseMap", "1" }, { "normalMap", "1" } }, sObject),
            pair("bs/default", { { "diffuseMap", "1" }, { "normalMap", "1" }, { "emissiveMap", "1" } }, sObject),
            pair("bs/nolighting", { { "diffuseMap", "1" } }, sObject),
            pair("water", {}, Shader::ProgramCapability::Instanced),
            pair("sky", {}, Shader::ProgramCapability::Instanced),
            pair("puddles", { { "surfaceWeather", "1" } }, Shader::ProgramCapability::Instanced),
            pair("shadowcasting", {}, sMaterial),
            pair("depthclipped", {}, sMaterial),
            pair("gui", {}, Shader::ProgramCapability::None),
            pair("globalmap", {}, Shader::ProgramCapability::None),
            pair("debug", {}, Shader::ProgramCapability::None),
            pair("outline", {}, Shader::ProgramCapability::None),
            pair("fullscreen_tri", {}, Shader::ProgramCapability::None),
            pair("multiview_resolve", {}, Shader::ProgramCapability::None),
            pair("terrain_composite", { { "blendMap", "1" } }, Shader::ProgramCapability::None),
            fullscreen("luminance/luminance.frag", { { "hdrExposureTime", "0.1" } }),
            fullscreen("luminance/resolve.frag", { { "hdrExposureTime", "0.1" } }),
            fullscreen("ripples_blobber.frag", { { "rippleMapSize", "512.0" } }),
            fullscreen("ripples_simulate.frag", { { "rippleMapSize", "512.0" } }),
        };
        return templates;
    }

    Shader::ShaderManager::DefineMap collectShaderDefaults(const std::filesystem::path& dir)
    {
        Shader::ShaderManager::DefineMap defines = Shader::getDefaultDefines();
        const std::map<std::string, std::string> known = {
            { "glslVersion", "120" },
            { "maxLights", "8" },
            { "alphaFunc", "516" },
            { "numViews", "1" },
            { "distorionRTRatio", "1" },
            { "groundcoverFadeStart", "1000.0" },
            { "groundcoverFadeEnd", "2000.0" },
            { "groundcoverStompMode", "0" },
            { "groundcoverStompIntensity", "0" },
            { "rippleMapSize", "512.0" },
            { "rippleMapWorldScale", "2.5" },
            { "shadow_texture_unit_list", "" },
            { "lightingMethodClustered", "0" },
            { "legacyLightList", "1" },
            { "actorCapsules", std::to_string(Vulkan::Bindings::sAmbientCapsules) },
        };
        for (const auto& [key, value] : known)
            defines[key] = value;
        const ScannedTree& tree = scanTree(dir);
        for (const std::string& name : tree.mTokens)
        {
            if (name == "link" || name == "foreach" || name == "endforeach" || tree.mIterators.contains(name))
                continue;
            if (!defines.contains(name))
                defines[name] = "0";
        }
        return defines;
    }

    Shader::ShaderManager::DefineMap collectVulkanDefaults(const std::filesystem::path& dir)
    {
        Shader::ShaderManager::DefineMap defines = collectShaderDefaults(dir);
        defines["glslVersion"] = "450";
        defines["classicFalloff"] = "0";
        return defines;
    }
}
