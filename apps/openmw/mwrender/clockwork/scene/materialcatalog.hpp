#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_MATERIALCATALOG_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_MATERIALCATALOG_H

#include "../../gpuscenematerial.hpp"
#include "../frame/pipelinetable.hpp"

#include <components/settings/categories.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vfs/pathutil.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace VFS
{
    class Manager;
}

namespace MWRender::Clockwork
{
    using MaterialIdentity = std::array<std::uint64_t, 2>;

    struct MaterialPipeline
    {
        PipelineKey mKey;
        std::uint32_t mProgram = 0;
    };

    struct MaterialCatalog
    {
        std::vector<Shader::ShaderManager::SpirvRequest> mPrograms;
        std::vector<MaterialPipeline> mPipelines;
    };

    struct MaterialDescription
    {
        Shader::ShaderManager::ProgramSource mSource;
        MaterialRecipe mRecipe;

        bool operator<(const MaterialDescription& other) const;
    };

    struct MaterialAsset
    {
        std::map<std::string, MaterialIdentity> mDependencies;
        std::vector<std::uint32_t> mMaterials;
    };

    struct MaterialIndex
    {
        std::vector<MaterialDescription> mMaterials;
        std::map<std::pair<std::string, bool>, MaterialAsset> mAssets;
    };

    /// Source stamp of every VFS file; names view the VFS.
    using MaterialStamps = std::vector<std::pair<std::string_view, MaterialIdentity>>;

    Settings::CategorySettingValueMap materialSettings();

    /// Reads each source once; empty when one cannot be read.
    std::optional<MaterialStamps> materialStamps(const VFS::Manager& vfs);

    /// Configuration includes effective settings, pass formats and factory inputs.
    std::optional<MaterialIdentity> materialIdentity(const MaterialStamps& stamps,
        const std::filesystem::path& shaderDirectory, const Shader::ShaderManager::DefineMap& globals,
        Shader::SpirvTarget target, const Vulkan::VulkanCaps& caps, std::string_view configuration);

    std::optional<MaterialCatalog> readMaterialCatalog(
        const std::filesystem::path& path, const MaterialIdentity& identity);

    bool writeMaterialCatalog(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialCatalog& catalog, std::string* failure = nullptr);

    MaterialIdentity materialRecipeIdentity(
        std::string_view configuration, const std::vector<const osg::StateSet*>& inherited);

    std::optional<MaterialIdentity> materialSourceStamp(const VFS::Manager& vfs, VFS::Path::NormalizedView path);

    std::optional<MaterialIndex> readMaterialIndex(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialStamps& stamps);

    bool writeMaterialIndex(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialIndex& index, std::string* failure = nullptr);
} // namespace MWRender::Clockwork

#endif
