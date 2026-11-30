#ifndef OPENMW_COMPONENTS_TESTS_SHADER_SHADERTEMPLATES_H
#define OPENMW_COMPONENTS_TESTS_SHADER_SHADERTEMPLATES_H

#include <components/shader/shadermanager.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace TestingOpenMW
{
    // One shipped version 120 program.
    struct ShaderTemplate
    {
        std::string mVertex;
        std::string mFragment;
        Shader::ShaderManager::DefineMap mDefines;
        Shader::ProgramCapability mCapabilities;
    };

    std::string shaderTemplateLabel(const ShaderTemplate& entry);

    const std::vector<ShaderTemplate>& shaderTemplates();

    // Unset tokens use zero.
    Shader::ShaderManager::DefineMap collectShaderDefaults(const std::filesystem::path& dir);

    // Global defines for a Vulkan entry.
    Shader::ShaderManager::DefineMap collectVulkanDefaults(const std::filesystem::path& dir);
}

#endif
