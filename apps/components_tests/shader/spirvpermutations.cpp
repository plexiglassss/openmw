#include "shadertemplates.hpp"

#include <components/fx/technique.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/shader/materialmap.hpp>
#include <components/shader/materialmode.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/device.hpp>

#if __has_include(<SPIRV/spirv.hpp11>)
#include <SPIRV/spirv.hpp11>
#else
#include <glslang/SPIRV/spirv.hpp11>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <osg/Shader>

#include <gtest/gtest.h>

namespace
{
    using namespace Shader;

    constexpr std::array sComputeShaders = {
        "core/lighting/cluster.comp",
        "core/lighting/cull.comp",
        "core/lighting/slots.comp",
        "core/lighting/bound.comp",
        "compatibility/gpuscene_cull.comp",
        "compatibility/gpuscene_commands.comp",
        "compatibility/gpuscene_reflection.comp",
        "compatibility/gpuscene_compact.comp",
        "compatibility/gpuscene_slabs.comp",
        "compatibility/gpuscene_slabpack.comp",
        "compatibility/gpuscene_waterrect.comp",
        "compatibility/gpuscene_layerreset.comp",
        "compatibility/gpuscene_skin.comp",
        "compatibility/gpuscene_pose.comp",
        "compatibility/gpuscene_raycast.comp",
        "compatibility/gpuscene_downsample.comp",
        "compatibility/gpuscene_ambient.comp",
        "compatibility/gpuscene_ambientblur.comp",
        "compatibility/gpuscene_bounce.comp",
        "compatibility/gpuscene_voxelinject.comp",
        "compatibility/gpuscene_worldsoft.comp",
        "compatibility/gpuscene_slotshade.comp",
        "compatibility/gpuscene_fogfill.comp",
        "compatibility/gpuscene_fogintegrate.comp",
        "compatibility/gpuscene_fogspread.comp",
        "compatibility/gpuscene_layerlight.comp",
        "compatibility/gpuscene_sun.comp",
        "core/ripples_blobber.comp",
        "core/ripples_simulate.comp",
    };

    /// Vulkan-only stages outside the template table.
    struct ClockworkStage
    {
        const char* mName;
        osg::Shader::Type mStage;
        /// The debug drawer's shapes are its twin.
        bool mTwin;
    };

    constexpr std::array<ClockworkStage, 13> sClockworkStages = { {
        { "clockwork/blit.vert", osg::Shader::VERTEX, false },
        { "clockwork/blit.frag", osg::Shader::FRAGMENT, false },
        { "clockwork/debug.vert", osg::Shader::VERTEX, true },
        { "clockwork/debug.frag", osg::Shader::FRAGMENT, true },
        { "clockwork/layers.vert", osg::Shader::VERTEX, false },
        { "clockwork/layers.frag", osg::Shader::FRAGMENT, false },
        { "clockwork/present.frag", osg::Shader::FRAGMENT, false },
        { "clockwork/shadowhud.vert", osg::Shader::VERTEX, false },
        { "clockwork/shadowhud.frag", osg::Shader::FRAGMENT, false },
        { "clockwork/stats.vert", osg::Shader::VERTEX, false },
        { "clockwork/stats.frag", osg::Shader::FRAGMENT, false },
        { "clockwork/waterstamp.vert", osg::Shader::VERTEX, false },
        { "clockwork/waterstamp.frag", osg::Shader::FRAGMENT, false },
    } };

    struct Permutation
    {
        std::string mLabel;
        std::string mTemplate;
        ShaderManager::DefineMap mDefines;
        osg::Shader::Type mStage;
        SpirvTarget mTarget;
    };

    std::string_view targetSuffix(SpirvTarget target)
    {
        switch (target)
        {
            case SpirvTarget::Vulkan14:
                return "_vk14";
            case SpirvTarget::Vulkan13:
                return "_vk13";
            case SpirvTarget::Vulkan12:
                return "_vk12";
        }
        return {};
    }

    SpirvStage spirvStage(osg::Shader::Type stage)
    {
        if (stage == osg::Shader::VERTEX)
            return SpirvStage::Vertex;
        if (stage == osg::Shader::FRAGMENT)
            return SpirvStage::Fragment;
        return SpirvStage::Compute;
    }

    bool containsOpcode(const std::vector<std::uint32_t>& code, spv::Op expected)
    {
        for (std::size_t at = 5; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            const spv::Op opcode = static_cast<spv::Op>(code[at] & 0xffff);
            if (count == 0)
                return false;
            if (opcode == expected)
                return true;
            at += count;
        }
        return false;
    }

    /// One stage's interface variables and the types they use.
    struct StageInterface
    {
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> mTypes;
        std::unordered_map<std::uint32_t, std::uint32_t> mConstants;
        std::unordered_map<std::uint32_t, std::uint32_t> mLocations;
        std::unordered_map<std::uint32_t, std::uint32_t> mComponents;
        std::unordered_map<std::uint32_t, std::string> mNames;
        std::unordered_set<std::uint32_t> mBuiltIns;
        /// Pointer types of the entry's variables in one storage class.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> mVariables;

        spv::Op opcode(std::uint32_t type) const { return static_cast<spv::Op>(mTypes.at(type)[0] & 0xffff); }

        std::string typeName(std::uint32_t type) const
        {
            const std::vector<std::uint32_t>& words = mTypes.at(type);
            switch (opcode(type))
            {
                case spv::Op::OpTypeFloat:
                    return std::format("f{}", words[2]);
                case spv::Op::OpTypeInt:
                    return std::format("{}{}", words[3] != 0 ? 'i' : 'u', words[2]);
                case spv::Op::OpTypeVector:
                case spv::Op::OpTypeMatrix:
                    return std::format("{}x{}", typeName(words[2]), words[3]);
                case spv::Op::OpTypeArray:
                    return std::format("{}[{}]", typeName(words[2]), mConstants.at(words[3]));
                default:
                    return std::format("op{}", words[0] & 0xffff);
            }
        }

        std::uint32_t scalarWords(std::uint32_t type) const
        {
            return opcode(type) == spv::Op::OpTypeBool ? 1 : (mTypes.at(type)[2] + 31) / 32;
        }

        /// Location Assignment in the Vulkan specification.
        std::uint32_t locations(std::uint32_t type) const
        {
            const std::vector<std::uint32_t>& words = mTypes.at(type);
            switch (opcode(type))
            {
                case spv::Op::OpTypeVector:
                    return scalarWords(words[2]) == 2 && words[3] > 2 ? 2 : 1;
                case spv::Op::OpTypeMatrix:
                    return words[3] * locations(words[2]);
                case spv::Op::OpTypeArray:
                    return mConstants.at(words[3]) * locations(words[2]);
                case spv::Op::OpTypeStruct:
                {
                    std::uint32_t total = 0;
                    for (std::size_t member = 2; member < words.size(); ++member)
                        total += locations(words[member]);
                    return total;
                }
                default:
                    return 1;
            }
        }

        /// The validation layer counts one element per array.
        std::uint32_t components(std::uint32_t type) const
        {
            const std::vector<std::uint32_t>& words = mTypes.at(type);
            switch (opcode(type))
            {
                case spv::Op::OpTypeVector:
                    return words[3] * scalarWords(words[2]);
                case spv::Op::OpTypeMatrix:
                    return words[3] * components(words[2]);
                case spv::Op::OpTypeArray:
                    return components(words[2]);
                case spv::Op::OpTypeStruct:
                {
                    std::uint32_t total = 0;
                    for (std::size_t member = 2; member < words.size(); ++member)
                        total += components(words[member]);
                    return total;
                }
                default:
                    return scalarWords(type);
            }
        }

        /// The highest component slot, location times four plus component.
        std::uint32_t lastSlot(std::uint32_t type, std::uint32_t location, std::uint32_t component) const
        {
            const std::vector<std::uint32_t>& words = mTypes.at(type);
            switch (opcode(type))
            {
                case spv::Op::OpTypeMatrix:
                case spv::Op::OpTypeArray:
                case spv::Op::OpTypeStruct:
                {
                    const std::uint32_t last = opcode(type) == spv::Op::OpTypeStruct ? words.back() : words[2];
                    const std::uint32_t start = location + locations(type) - locations(last);
                    return lastSlot(last, start, opcode(type) == spv::Op::OpTypeArray ? component : 0);
                }
                default:
                    return location * 4 + component + components(type) - 1;
            }
        }
    };

    StageInterface readInterface(const std::vector<std::uint32_t>& code, spv::StorageClass storage)
    {
        StageInterface result;
        std::unordered_map<std::uint32_t, std::uint32_t> variables;
        std::vector<std::uint32_t> entry;
        for (std::size_t at = 5; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            if (count == 0 || at + count > code.size())
                throw std::runtime_error("Malformed SPIR-V");
            const std::span<const std::uint32_t> words(code.data() + at, count);
            at += count;
            switch (static_cast<spv::Op>(words[0] & 0xffff))
            {
                case spv::Op::OpEntryPoint:
                {
                    // The interface follows the padded entry name.
                    std::size_t word = 3;
                    while ((words[word] >> 24) != 0)
                        ++word;
                    entry.assign(words.begin() + word + 1, words.end());
                    break;
                }
                case spv::Op::OpDecorate:
                    if (static_cast<spv::Decoration>(words[2]) == spv::Decoration::Location)
                        result.mLocations[words[1]] = words[3];
                    else if (static_cast<spv::Decoration>(words[2]) == spv::Decoration::Component)
                        result.mComponents[words[1]] = words[3];
                    else if (static_cast<spv::Decoration>(words[2]) == spv::Decoration::BuiltIn)
                        result.mBuiltIns.insert(words[1]);
                    break;
                case spv::Op::OpName:
                    result.mNames[words[1]] = reinterpret_cast<const char*>(words.data() + 2);
                    break;
                case spv::Op::OpMemberDecorate:
                    if (static_cast<spv::Decoration>(words[3]) == spv::Decoration::BuiltIn)
                        result.mBuiltIns.insert(words[1]);
                    break;
                case spv::Op::OpConstant:
                    result.mConstants[words[2]] = words[3];
                    break;
                case spv::Op::OpVariable:
                    if (static_cast<spv::StorageClass>(words[3]) == storage)
                        variables[words[2]] = words[1];
                    break;
                case spv::Op::OpTypeBool:
                case spv::Op::OpTypeInt:
                case spv::Op::OpTypeFloat:
                case spv::Op::OpTypeVector:
                case spv::Op::OpTypeMatrix:
                case spv::Op::OpTypeArray:
                case spv::Op::OpTypeStruct:
                case spv::Op::OpTypePointer:
                    result.mTypes[words[1]].assign(words.begin(), words.end());
                    break;
                default:
                    break;
            }
        }
        for (const std::uint32_t id : entry)
            if (const auto found = variables.find(id); found != variables.end())
                result.mVariables.emplace_back(id, result.mTypes.at(found->second)[3]);
        return result;
    }

    /// The larger of the location rule and VUID-RuntimeSpirv-Location-06272.
    std::uint32_t interfaceComponents(const std::vector<std::uint32_t>& code, spv::StorageClass storage)
    {
        const StageInterface stage = readInterface(code, storage);
        std::uint32_t locationEnd = 0;
        std::uint32_t slotEnd = 0;
        std::uint32_t builtIn = 0;
        for (const auto& [id, type] : stage.mVariables)
        {
            if (stage.mBuiltIns.contains(id) || stage.mBuiltIns.contains(type))
            {
                builtIn += stage.components(type);
                continue;
            }
            const std::uint32_t location = stage.mLocations.at(id);
            const auto component = stage.mComponents.find(id);
            locationEnd = std::max(locationEnd, location + stage.locations(type));
            slotEnd = std::max(slotEnd,
                stage.lastSlot(type, location, component == stage.mComponents.end() ? 0 : component->second) + 1);
        }
        return std::max(locationEnd * 4, slotEnd + builtIn);
    }

    /// The admission row a stage's varyings count against.
    std::uint32_t varyingLimit(osg::Shader::Type stage)
    {
        const std::string_view name
            = stage == osg::Shader::FRAGMENT ? "maxFragmentInputComponents" : "maxVertexOutputComponents";
        for (const Vulkan::LimitRequirement& row : Vulkan::requiredLimits(Vulkan::Entry::Vulkan13))
            if (row.mName == name)
                return row.mMinimum;
        throw std::logic_error("Missing varying limit");
    }

    spv::StorageClass varyingStorage(osg::Shader::Type stage)
    {
        return stage == osg::Shader::FRAGMENT ? spv::StorageClass::Input : spv::StorageClass::Output;
    }

    std::uint32_t varyingComponents(osg::Shader::Type stage, const std::vector<std::uint32_t>& code)
    {
        return interfaceComponents(code, varyingStorage(stage));
    }

    /// One user-defined varying of a stage.
    struct Varying
    {
        std::uint32_t mLocation;
        std::uint32_t mComponent;
        std::string mType;
        std::string mName;
    };

    std::vector<Varying> userVaryings(const std::vector<std::uint32_t>& code, spv::StorageClass storage)
    {
        const StageInterface stage = readInterface(code, storage);
        std::vector<Varying> result;
        for (const auto& [id, type] : stage.mVariables)
        {
            if (stage.mBuiltIns.contains(id) || stage.mBuiltIns.contains(type))
                continue;
            const auto component = stage.mComponents.find(id);
            const auto name = stage.mNames.find(id);
            result.push_back({ stage.mLocations.at(id), component == stage.mComponents.end() ? 0 : component->second,
                stage.typeName(type), name == stage.mNames.end() ? std::string() : name->second });
        }
        return result;
    }

    /// Inputs no output matches in slot, type and name.
    std::string unmatchedInputs(const std::vector<Varying>& outputs, const std::vector<Varying>& inputs)
    {
        std::string errors;
        for (const Varying& input : inputs)
        {
            const auto output = std::find_if(outputs.begin(), outputs.end(), [&](const Varying& candidate) {
                return candidate.mLocation == input.mLocation && candidate.mComponent == input.mComponent;
            });
            if (output == outputs.end())
                errors += std::format(
                    "{} {} at {}.{} has no output\n", input.mType, input.mName, input.mLocation, input.mComponent);
            else if (output->mType != input.mType || output->mName != input.mName)
                errors += std::format("{} {} at {}.{} reads {} {}\n", input.mType, input.mName, input.mLocation,
                    input.mComponent, output->mType, output->mName);
        }
        return errors;
    }

    /// What the tests read from one compiled stage.
    struct CompiledStage
    {
        bool mCompiled = false;
        /// glslang's log, or the error output on failure.
        std::string mLog;
        bool mDemotes = false;
        std::uint32_t mComponents = 0;
        std::vector<Varying> mVaryings;
    };

    /// ShadowManager::getShadowDefines for one to three cascades.
    ShaderManager::DefineMap shadowDefines(unsigned int cascades)
    {
        std::string list;
        for (unsigned int cascade = 0; cascade < cascades; ++cascade)
        {
            if (cascade != 0)
                list += ',';
            list += std::to_string(cascade);
        }
        return { { "shadows_enabled", "1" }, { "shadow_texture_unit_list", list }, { "perspectiveShadowMaps", "1" },
            { "useShadowDebugOverlay", "0" }, { "disableNormalOffsetShadows", "0" }, { "shadowNormalOffset", "1.0" },
            { "limitShadowMapDistance", "1" }, { "localShadows", "1" }, { "localWorldShadows", "1" },
            { "localShadowStrength", "1" }, { "localShadowStrengthValue", "0.5" }, { "localWorldFaceSize", "256" },
            { "localWorldFaceTan", "1.032258" }, { "sunShadowSoftness", "1" }, { "distantShadows", "1" },
            { "farShadows", "1" } };
    }

    /// The families the depth prepass draws.
    bool isPrepassTemplate(const TestingOpenMW::ShaderTemplate& entry)
    {
        return entry.mVertex == "objects.vert" || entry.mVertex == "terrain.vert" || entry.mVertex == "bs/default.vert"
            || entry.mVertex == "bs/nolighting.vert";
    }

    /// Families whose depth arm tests alpha.
    bool isAlphaPrepassTemplate(const TestingOpenMW::ShaderTemplate& entry)
    {
        return entry.mVertex == "objects.vert" || entry.mVertex == "bs/default.vert"
            || entry.mVertex == "bs/nolighting.vert" || entry.mVertex == "groundcover.vert";
    }

    /// Families whose alpha test becomes coverage.
    bool isCoverageTemplate(const TestingOpenMW::ShaderTemplate& entry)
    {
        return entry.mVertex == "objects.vert" || entry.mVertex == "groundcover.vert";
    }

    /// Families whose fragment reads the fog.
    bool readsFog(const TestingOpenMW::ShaderTemplate& entry)
    {
        return entry.mVertex == "objects.vert" || entry.mVertex == "terrain.vert" || entry.mVertex == "groundcover.vert"
            || entry.mVertex == "bs/default.vert" || entry.mVertex == "bs/nolighting.vert"
            || entry.mVertex == "water.vert" || entry.mVertex == "sky.vert";
    }

    /// Water defines, each applied alone over the template defaults.
    constexpr std::array<std::pair<const char*, const char*>, 6> sWaterArms = { {
        { "waterRefraction", "1" },
        { "specularAntialiasing", "1" },
        { "rainRippleDetail", "1" },
        { "rainRippleDetail", "2" },
        { "sunlightScattering", "1" },
        { "wobblyShores", "1" },
    } };

    /// Templates that light a surface read occlusion.
    bool readsOcclusion(const TestingOpenMW::ShaderTemplate& entry)
    {
        return entry.mVertex == "objects.vert" || entry.mVertex == "terrain.vert" || entry.mVertex == "bs/default.vert";
    }

    /// The widest receiver and the terrain one.
    bool isShadowReceiver(const TestingOpenMW::ShaderTemplate& entry)
    {
        const auto gloss = entry.mDefines.find("glossMap");
        if (entry.mVertex == "objects.vert")
            return gloss != entry.mDefines.end() && gloss->second == "1";
        return entry.mVertex == "terrain.vert";
    }

    /// The weather light's surfaces: lit objects, terrain and groundcover.
    bool isWeatherReceiver(const TestingOpenMW::ShaderTemplate& entry)
    {
        return isShadowReceiver(entry) || entry.mVertex == "groundcover.vert";
    }

    /// Every weather light and normal term on, with occlusion.
    const std::array<std::pair<const char*, const char*>, 20> sWeatherArms{ {
        { "cloudShadows", "1" },
        { "waterCaustics", "1" },
        { "skyLight", "1" },
        { "backlitFoliage", "1" },
        { "skyVisibility", "1" },
        { "surfaceWeather", "1" },
        { "rainRippleDetail", "2" },
        { "ambientOcclusion", "1" },
        { "sunContact", "1" },
        { "pointContact", "1" },
        { "actorOcclusion", "1" },
        { "distantShadows", "1" },
        { "farShadows", "1" },
        { "specularAntialiasing", "1" },
        { "physicalFalloff", "1" },
        { "surfaceRelief", "1" },
        { "faceNormalCorrection", "1" },
        { "indirectLight", "1" },
        { "indirectLightValue", "0.4" },
        { "indirectOcclusion", "1" },
    } };

    bool enabled(const ShaderManager::DefineMap& defines, const char* name)
    {
        const auto found = defines.find(name);
        return found != defines.end() && found->second != "0";
    }

    /// The depth prepass twins the engine requests of each arm.
    void addDepthTwins(std::vector<Permutation>& result, std::size_t first, const TestingOpenMW::ShaderTemplate& entry,
        std::string_view suffix)
    {
        std::set<std::tuple<std::string, osg::Shader::Type, ShaderManager::DefineMap>> known;
        for (std::size_t index = first; index < result.size(); ++index)
            known.emplace(result[index].mTemplate, result[index].mStage, result[index].mDefines);
        const std::size_t last = result.size();
        for (std::size_t index = first; index < last; ++index)
        {
            const Permutation arm = result[index];
            // Twins are instanced; a depth twin's key has no layers.
            if (!enabled(arm.mDefines, "gpuInstanced") || enabled(arm.mDefines, "depthOnly")
                || enabled(arm.mDefines, "orderIndependent"))
                continue;
            const std::string_view stem = std::string_view(arm.mLabel).substr(0, arm.mLabel.size() - suffix.size());
            for (const bool tested : { true, false })
            {
                // An opaque twin's pipeline draws its vertex stage alone.
                const bool drawn = tested ? isAlphaPrepassTemplate(entry)
                                          : isPrepassTemplate(entry) && arm.mStage == osg::Shader::VERTEX;
                if (!drawn)
                    continue;
                ShaderManager::DefineMap defines = arm.mDefines;
                if (tested)
                    defines["alphaFunc"] = std::to_string(GL_GEQUAL);
                ShaderManager::applyDepthDefines(defines);
                if (!known.emplace(arm.mTemplate, arm.mStage, defines).second)
                    continue;
                result.push_back({ std::format("{}_{}{}", stem, tested ? "depthalpha" : "depthonly", suffix),
                    arm.mTemplate, std::move(defines), arm.mStage, arm.mTarget });
            }
        }
    }

    /// ShaderVisitor's defines for a particle with diffuse and one map.
    ShaderManager::DefineMap particleDefines(
        const TestingOpenMW::ShaderTemplate& entry, bool weather, std::size_t map, unsigned int flags)
    {
        ShaderManager::DefineMap defines = entry.mDefines;
        // Bit 4: every weather light term.
        if ((flags & 4) != 0)
        {
            for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                defines[key] = value;
            for (const auto& [key, value] : sWeatherArms)
                defines[key] = value;
        }
        defines["particle"] = "1";
        defines["simpleLighting"] = weather ? "1" : "0";
        defines["diffuseMap"] = "1";
        defines[sMaterialMapNames[map]] = "1";
        // Lighting maps need per-pixel lighting.
        defines["forcePPL"] = enabled(defines, "normalMap") || enabled(defines, "specularMap") ? "1" : "0";
        // Bit 2: soft particles.
        const char* soft = (flags & 2) != 0 ? "1" : "0";
        defines["softParticles"] = soft;
        defines["disableNormals"] = soft;
        // Bit 1: weather occlusion, or effect point lighting.
        defines[weather ? "particleOcclusion" : "particlePointLighting"] = (flags & 1) != 0 ? "1" : "0";
        return defines;
    }

    /// Particle twins through the engine's SPIR-V define rule.
    void addParticleTwins(std::vector<Permutation>& result, const TestingOpenMW::ShaderTemplate& entry,
        std::string_view stem, std::string_view suffix, SpirvTarget target)
    {
        constexpr unsigned int widest = 7;
        // GpuScene::Vk::twinDefines for a blended draw.
        std::vector<std::pair<std::string, ShaderManager::DefineMap>> twins{ { "", {} },
            { "_waterside", { { "waterSide", "1" } } }, { "_sunvolume", { { "sunVolume", "1" } } },
            { "_subgroups", { { "bindlessSubgroups", "1" } } } };
        // Per-fragment rectangles, as the occluded drops arm.
        for (const char* kind : { "1", "2", "3", "4" })
            twins.push_back({ std::format("_layers{}", kind),
                { { "orderIndependent", kind }, { "layerCoverage", "1" }, { "layerDepth", "1" } } });
        // Only 1.2 front twins demote by name.
        if (target == SpirvTarget::Vulkan12)
            for (const char* kind : { "1", "2" })
                twins.push_back(
                    { std::format("_front{}demote", kind), { { "layerFront", kind }, { "layerDemote", "1" } } });
        std::set<ShaderManager::DefineMap> known;
        for (const bool weather : { true, false })
            for (std::size_t map = 0; map < sObjectMapCount; ++map)
                for (const bool full : { false, true })
                    for (unsigned int flags = 0; flags <= widest; ++flags)
                        for (const auto& [twin, state] : twins)
                        {
                            // Twins only on the widest arm.
                            if (!twin.empty() && flags != widest)
                                continue;
                            ShaderManager::DefineMap defines = particleDefines(entry, weather, map, flags);
                            for (const auto& [key, value] : state)
                                defines[key] = value;
                            defines = ShaderManager::spirvTwinDefines(
                                std::move(defines), entry.mCapabilities, MaterialMode::Bindless, full, true);
                            if (!known.insert(defines).second)
                                continue;
                            const char* maps = !enabled(defines, "normalMap") ? "diffuse"
                                : enabled(defines, "forcePPL")                ? "uberppl"
                                                                              : "uber";
                            for (const auto& [stage, name] : { std::pair(osg::Shader::VERTEX, entry.mVertex),
                                     std::pair(osg::Shader::FRAGMENT, entry.mFragment) })
                                result.push_back({ std::format("{}_{}_particle_{}_{}_{}{}{}", stem,
                                                       stage == osg::Shader::VERTEX ? "vert" : "frag",
                                                       weather ? "weather" : "effect", maps, flags, twin, suffix),
                                    name, defines, stage, target });
                        }
    }

    std::vector<Permutation> buildPermutations()
    {
        std::vector<Permutation> result;
        // SpirvTargets compares the 1.3 entry with 1.4.
        for (const SpirvTarget target : { SpirvTarget::Vulkan14, SpirvTarget::Vulkan12 })
        {
            const std::string suffix(targetSuffix(target));
            const std::vector<TestingOpenMW::ShaderTemplate>& templates = TestingOpenMW::shaderTemplates();
            for (std::size_t index = 0; index < templates.size(); ++index)
            {
                const TestingOpenMW::ShaderTemplate& entry = templates[index];
                const std::string stem = TestingOpenMW::shaderTemplateLabel(entry) + "__" + std::to_string(index);
                const std::size_t first = result.size();
                for (const auto& [stage, name] : { std::pair(osg::Shader::VERTEX, entry.mVertex),
                         std::pair(osg::Shader::FRAGMENT, entry.mFragment) })
                {
                    std::string label = stem;
                    label += stage == osg::Shader::VERTEX ? "_vert" : "_frag";
                    result.push_back({ label + suffix, name, entry.mDefines, stage, target });
                    if (!hasCapability(entry.mCapabilities, ProgramCapability::Instanced))
                        continue;
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_bindless_clustered";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    if (stage == osg::Shader::VERTEX && isPrepassTemplate(entry))
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["depthOnly"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_depthonly";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    if (isAlphaPrepassTemplate(entry))
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["depthOnly"] = "1";
                        defines["depthAlpha"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_depthalpha";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // Casters dither a fading actor; objects blend it.
                    if (entry.mFragment == "objects.frag" || entry.mFragment == "shadowcasting.frag")
                    {
                        const bool casts = entry.mFragment == "shadowcasting.frag";
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines[casts ? "ditherFade" : "fadeBlend"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += casts ? "_dither" : "_fade";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // Sorted blends keep one side of the water.
                    if (entry.mFragment == "objects.frag" || entry.mFragment == "bs/default.frag"
                        || entry.mFragment == "bs/nolighting.frag")
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["waterSide"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_waterside";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // Grass casts from where the wind bends it.
                    if (entry.mVertex == "shadowcasting.vert" && stage == osg::Shader::VERTEX)
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["groundcoverCaster"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_grass";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // The sun's blocker pass peels behind its casters.
                    if (entry.mFragment == "shadowcasting.frag" && stage == osg::Shader::FRAGMENT)
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["cascadeBlocker"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_blocker";
                        arm += suffix;
                        result.push_back({ arm, name, defines, stage, target });
                        // Float blending devices test the casters first.
                        defines["earlyBlockers"] = "1";
                        arm += "_early";
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // GI casters leave colour cells for the bounce.
                    if (entry.mVertex == "shadowcasting.vert")
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["casterColour"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_colour";
                        arm += suffix;
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    // Blended objects keep sorted layers.
                    if (entry.mFragment == "objects.frag" && stage == osg::Shader::FRAGMENT)
                        for (const char* kind : { "1", "2", "3", "4" })
                            for (const char* coverage : { "0", "1" })
                            {
                                ShaderManager::DefineMap defines = entry.mDefines;
                                defines["orderIndependent"] = kind;
                                defines["layerCoverage"] = coverage;
                                // A depth writer marks its slots.
                                defines["layerDepth"] = coverage;
                                defines["gpuUber"] = "0";
                                ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                                const std::string arm = std::format("{}_layers{}{}{}", label, kind, coverage, suffix);
                                result.push_back({ arm, name, std::move(defines), stage, target });
                            }
                    // Sorted blends read the sun from the layer volume.
                    if (entry.mFragment == "objects.frag" && stage == osg::Shader::FRAGMENT)
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["sunVolume"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_sunvolume{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                    }
                    // Occlusion's varying beside the layers' sample mask.
                    if (entry.mFragment == "objects.frag" && stage == osg::Shader::FRAGMENT)
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["orderIndependent"] = "1";
                        defines["layerCoverage"] = "1";
                        defines["layerDepth"] = "1";
                        defines["ambientOcclusion"] = "1";
                        defines["forcePPL"] = "0";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_occlusionlayers{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                    }
                    if (isCoverageTemplate(entry))
                        for (const bool depth : { false, true })
                        {
                            ShaderManager::DefineMap defines = entry.mDefines;
                            defines["alphaToCoverage"] = "1";
                            defines["alphaFunc"] = std::to_string(GL_GEQUAL);
                            defines["gpuUber"] = "0";
                            if (depth)
                            {
                                defines["depthOnly"] = "1";
                                defines["depthAlpha"] = "1";
                            }
                            ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                            std::string arm = label;
                            arm += depth ? "_coveragedepth" : "_coverage";
                            arm += suffix;
                            result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                        }
                    if (readsFog(entry))
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["aerialPerspective"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        std::string arm = label;
                        arm += "_aerial";
                        arm += suffix;
                        result.push_back({ arm, name, defines, stage, target });
                        arm = label;
                        arm += "_volumetric";
                        arm += suffix;
                        defines["volumetricFog"] = "1";
                        result.push_back({ arm, name, defines, stage, target });
                        arm = label;
                        arm += "_foglights";
                        arm += suffix;
                        defines["fogLights"] = "1";
                        result.push_back({ arm, name, defines, stage, target });
                        arm = label;
                        arm += "_foggloom";
                        arm += suffix;
                        defines["fogGloom"] = "1";
                        defines["underwaterShafts"] = "1";
                        result.push_back({ std::move(arm), name, std::move(defines), stage, target });
                    }
                    if (entry.mVertex == "water.vert")
                    {
                        ShaderManager::DefineMap all = entry.mDefines;
                        for (const auto& [key, value] : sWaterArms)
                        {
                            ShaderManager::DefineMap defines = entry.mDefines;
                            defines[key] = value;
                            all[key] = value;
                            defines["gpuUber"] = "0";
                            ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                            const std::string arm = std::format("{}_{}{}{}", label, key, value, suffix);
                            result.push_back({ arm, name, std::move(defines), stage, target });
                        }
                        // The shadowed scattering reads the cascades.
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            all[key] = value;
                        all["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(all, MaterialMode::Bindless);
                        result.push_back(
                            { std::format("{}_waterall{}", label, suffix), name, std::move(all), stage, target });
                    }
                    if (readsOcclusion(entry))
                    {
                        for (const char* pixel : { "0", "1" })
                            for (const char* capsules : { "0", "1" })
                            {
                                ShaderManager::DefineMap defines = entry.mDefines;
                                defines["ambientOcclusion"] = "1";
                                defines["sunContact"] = "1";
                                defines["pointContact"] = "1";
                                defines["actorOcclusion"] = capsules;
                                defines["forcePPL"] = pixel;
                                defines["gpuUber"] = "0";
                                ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                                const std::string arm
                                    = std::format("{}_occlusion{}{}{}", label, pixel, capsules, suffix);
                                result.push_back({ arm, name, std::move(defines), stage, target });
                            }
                    }
                    if (isShadowReceiver(entry))
                    {
                        for (unsigned int cascades = 1; cascades <= Vulkan::Bindings::sShadowCascades; ++cascades)
                        {
                            ShaderManager::DefineMap defines = entry.mDefines;
                            for (const auto& [key, value] : shadowDefines(cascades))
                                defines[key] = value;
                            defines["gpuUber"] = "0";
                            ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                            const std::string arm = std::format("{}_shadow{}{}", label, cascades, suffix);
                            result.push_back({ arm, name, std::move(defines), stage, target });
                        }
                        ShaderManager::DefineMap defines = entry.mDefines;
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            defines[key] = value;
                        defines["localShadows"] = "0";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_shadowlocaloff{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                        ShaderManager::DefineMap hard = entry.mDefines;
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            hard[key] = value;
                        hard["sunShadowSoftness"] = "0";
                        hard["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(hard, MaterialMode::Bindless);
                        const std::string sun = std::format("{}_shadowsunhard{}", label, suffix);
                        result.push_back({ sun, name, std::move(hard), stage, target });
                    }
                    if (isWeatherReceiver(entry))
                        for (const char* pixel : { "0", "1" })
                        {
                            ShaderManager::DefineMap defines = entry.mDefines;
                            for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                                defines[key] = value;
                            for (const auto& [key, value] : sWeatherArms)
                                defines[key] = value;
                            defines["forcePPL"] = pixel;
                            defines["gpuUber"] = "0";
                            ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                            const std::string arm = std::format("{}_weather{}{}", label, pixel, suffix);
                            result.push_back({ arm, name, std::move(defines), stage, target });
                            if (entry.mFragment == "objects.frag" && *pixel == '0')
                                for (const char* coverage : { "1", "2" })
                                {
                                    ShaderManager::DefineMap layers = result.back().mDefines;
                                    layers["orderIndependent"] = "1";
                                    layers["layerCoverage"] = coverage;
                                    layers["layerDepth"] = "1";
                                    result.push_back(
                                        { arm + "_layers" + coverage, name, std::move(layers), stage, target });
                                }
                        }
                    if (isWeatherReceiver(entry))
                    {
                        // Every classic group takes its own branches.
                        ShaderManager::DefineMap defines = entry.mDefines;
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            defines[key] = value;
                        for (const char* group :
                            { "classicWeather", "classicLighting", "classicShadows", "classicParticles" })
                            defines[group] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_classic{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                    }
                    if (index == 0)
                    {
                        // Weather particles glow beside lamps.
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["particle"] = "1";
                        defines["simpleLighting"] = "1";
                        defines["forcePPL"] = "0";
                        defines["surfaceWeather"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_precipitation{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                        // Occluded weather drops may carry every other varying.
                        ShaderManager::DefineMap occluded = entry.mDefines;
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            occluded[key] = value;
                        occluded["diffuseMap"] = "1";
                        occluded["particle"] = "1";
                        occluded["simpleLighting"] = "1";
                        occluded["particleOcclusion"] = "1";
                        occluded["forcePPL"] = "0";
                        occluded["ambientOcclusion"] = "1";
                        occluded["orderIndependent"] = "1";
                        occluded["layerCoverage"] = "1";
                        occluded["layerDepth"] = "1";
                        occluded["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(occluded, MaterialMode::Bindless);
                        const std::string drops = std::format("{}_particleocclusion{}", label, suffix);
                        result.push_back({ drops, name, std::move(occluded), stage, target });
                    }
                    if (entry.mFragment == "sky.frag")
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["rainbow"] = "1";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_rainbow{}", label, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                    }
                    if (entry.mVertex != "shadowcasting.vert")
                        continue;
                    // ShadowsBin picks a twin per alpha function.
                    for (int function = GL_NEVER; function <= GL_ALWAYS; ++function)
                    {
                        ShaderManager::DefineMap defines = entry.mDefines;
                        defines["alphaFunc"] = std::to_string(function);
                        defines["alphaToCoverage"] = "0";
                        defines["adjustCoverage"] = "1";
                        defines["useGPUShader4"] = "0";
                        defines["gpuUber"] = "0";
                        ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                        const std::string arm = std::format("{}_cast{}{}", label, function, suffix);
                        result.push_back({ arm, name, std::move(defines), stage, target });
                    }
                }
                addDepthTwins(result, first, entry, suffix);
                if (index == 0)
                    addParticleTwins(result, entry, stem, suffix, target);
            }
            for (const std::string_view fragment : { "objects.frag", "groundcover.frag" })
            {
                const auto found = std::find_if(
                    templates.begin(), templates.end(), [&](const auto& entry) { return entry.mFragment == fragment; });
                if (found == templates.end())
                    throw std::logic_error("Missing shader template");
                ShaderManager::DefineMap defines = found->mDefines;
                defines["depthOnly"] = "1";
                defines["depthAlpha"] = "1";
                defines["disableNormals"] = "0";
                defines["gpuUber"] = "1";
                ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
                const std::string label
                    = std::format("{}_depthalpha_uber_normals{}", TestingOpenMW::shaderTemplateLabel(*found), suffix);
                result.push_back({ label, found->mFragment, std::move(defines), osg::Shader::FRAGMENT, target });
            }
            for (const ClockworkStage& entry : sClockworkStages)
                for (const bool twin : { false, true })
                {
                    if (twin && !entry.mTwin)
                        continue;
                    std::string label = "clockwork_";
                    label += std::filesystem::path(entry.mName).filename().string();
                    std::replace(label.begin(), label.end(), '.', '_');
                    if (twin)
                        label += "_shapes";
                    label += suffix;
                    result.push_back({ std::move(label), entry.mName, { { "debugShapes", twin ? "1" : "0" } },
                        entry.mStage, target });
                }
            result.push_back(
                { "clockwork_postinput_vert" + suffix, "clockwork/postinput.vert", {}, osg::Shader::VERTEX, target });
            for (const char* depth : { "0", "1" })
                for (const char* normals : { "0", "1" })
                    result.push_back(
                        { std::format("clockwork_postinput_frag_depth{}_normals{}{}", depth, normals, suffix),
                            "clockwork/postinput.frag", { { "postDepth", depth }, { "postNormals", normals } },
                            osg::Shader::FRAGMENT, target });
            for (const char* stage : { "0", "1", "2" })
                result.push_back({ std::format("clockwork_postbloom_frag_stage{}{}", stage, suffix),
                    "clockwork/postbloom.frag", { { "bloomStage", stage } }, osg::Shader::FRAGMENT, target });
            for (const char* eyes : { "postluminance", "postadapt" })
                result.push_back(
                    { std::format("clockwork_{}_frag{}", eyes, suffix), std::format("clockwork/{}.frag", eyes),
                        { { "hdrExposureTime", "0.9" } }, osg::Shader::FRAGMENT, target });
            for (const char* compute : sComputeShaders)
            {
                std::string label(std::filesystem::path(compute).stem().string());
                ShaderManager::DefineMap defines;
                if (std::string_view(compute).find("core/lighting/") == 0)
                {
                    defines["lightCullWrite"] = "1";
                    defines["workGroupSize"] = "512";
                    defines["maxLightsPerCluster"] = "512";
                }
                // The bounce passes read the clustered lights.
                if (std::string_view(compute).find("compatibility/gpuscene_bounce") == 0
                    || std::string_view(compute) == "compatibility/gpuscene_voxelinject.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_worldsoft.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_slotshade.comp")
                {
                    defines["lightingMethodClustered"] = "1";
                    defines["cubeVoxels"] = "1";
                }
                // The slot pass reads instanced receivers.
                if (std::string_view(compute) == "compatibility/gpuscene_slotshade.comp")
                    defines["gpuInstanced"] = "1";
                result.push_back({ label + suffix, compute, defines, osg::Shader::COMPUTE, target });
                // Integrated devices keep the room share alone.
                if (std::string_view(compute) == "compatibility/gpuscene_bounce.comp")
                {
                    ShaderManager::DefineMap shared = defines;
                    shared["cubeVoxels"] = "0";
                    result.push_back({ std::format("{}_shared{}", label, suffix), compute, std::move(shared),
                        osg::Shader::COMPUTE, target });
                }
                // The point collection, point trace and blur pipelines.
                if (std::string_view(compute) == "compatibility/gpuscene_bounce.comp")
                    for (const std::string_view pass : { "1", "2", "3" })
                    {
                        ShaderManager::DefineMap points = defines;
                        for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                            points[key] = value;
                        points["bouncePass"] = std::string(pass);
                        result.push_back({ std::format("{}_pass{}{}", label, pass, suffix), compute, std::move(points),
                            osg::Shader::COMPUTE, target });
                    }
                // The grid sort pipeline of the particle simulation.
                if (std::string_view(compute) == "compatibility/gpuscene_simulate.comp")
                {
                    ShaderManager::DefineMap sorted = defines;
                    sorted["gridSort"] = "1";
                    result.push_back({ std::format("{}_gridsort{}", label, suffix), compute, std::move(sorted),
                        osg::Shader::COMPUTE, target });
                }
                // The depth readers' multisampled arms.
                if (std::string_view(compute) == "compatibility/gpuscene_downsample.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_ambient.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_sun.comp"
                    || std::string_view(compute) == "core/lighting/bound.comp")
                {
                    ShaderManager::DefineMap sampled = defines;
                    sampled["multisample"] = "1";
                    result.push_back({ std::format("{}_multisample{}", label, suffix), compute, std::move(sampled),
                        osg::Shader::COMPUTE, target });
                }
                // The occlusion's contact arms, bounce rows included.
                if (std::string_view(compute) == "compatibility/gpuscene_ambient.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_ambientblur.comp"
                    || std::string_view(compute) == "compatibility/gpuscene_bounce.comp")
                {
                    ShaderManager::DefineMap contact = defines;
                    contact["sunContact"] = "1";
                    // Lamp contact reads the clustered lights.
                    contact["pointContact"] = "1";
                    contact["lightingMethodClustered"] = "1";
                    result.push_back({ std::format("{}_contact{}", label, suffix), compute, std::move(contact),
                        osg::Shader::COMPUTE, target });
                }
                if (std::string_view(compute) == "compatibility/gpuscene_fogfill.comp")
                {
                    // Every fog curve and the region test.
                    ShaderManager::DefineMap fog = defines;
                    fog["radialFog"] = "1";
                    fog["exponentialFog"] = "1";
                    fog["perspectiveShadowMaps"] = "1";
                    result.push_back({ std::format("{}_radial{}", label, suffix), compute, std::move(fog),
                        osg::Shader::COMPUTE, target });
                    ShaderManager::DefineMap clouds = defines;
                    clouds["cloudShadows"] = "1";
                    result.push_back({ std::format("{}_clouds{}", label, suffix), compute, std::move(clouds),
                        osg::Shader::COMPUTE, target });
                }
                if (std::string_view(compute) == "compatibility/gpuscene_layerlight.comp")
                {
                    // Every term the volume holds.
                    ShaderManager::DefineMap terms = defines;
                    for (const char* define :
                        { "distantShadows", "farShadows", "skyVisibility", "skyLight", "cloudShadows", "waterCaustics",
                            "sunShadowSoftness", "perspectiveShadowMaps", "limitShadowMapDistance" })
                        terms[define] = "1";
                    result.push_back({ std::format("{}_terms{}", label, suffix), compute, std::move(terms),
                        osg::Shader::COMPUTE, target });
                }
                if (std::string_view(compute).find("compatibility/gpuscene_fog") == 0)
                {
                    ShaderManager::DefineMap shafts = defines;
                    shafts["underwaterShafts"] = "1";
                    result.push_back(
                        { std::format("{}_shafts{}", label, suffix), compute, shafts, osg::Shader::COMPUTE, target });
                    shafts["fogLights"] = "1";
                    shafts["lightingMethodClustered"] = "1";
                    result.push_back({ std::format("{}_shafts_lights{}", label, suffix), compute, std::move(shafts),
                        osg::Shader::COMPUTE, target });
                    ShaderManager::DefineMap lit = defines;
                    lit["fogLights"] = "1";
                    lit["lightingMethodClustered"] = "1";
                    result.push_back(
                        { std::format("{}_lights{}", label, suffix), compute, lit, osg::Shader::COMPUTE, target });
                    // The cubes and the cones shade the light.
                    for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                        lit[key] = value;
                    result.push_back({ std::format("{}_lights_shadows{}", label, suffix), compute, std::move(lit),
                        osg::Shader::COMPUTE, target });
                }
                if (std::string_view(compute) != "compatibility/gpuscene_cull.comp")
                    continue;
                // A captured frame runs the cull's reason variant.
                defines["cullReason"] = "1";
                result.push_back({ std::format("{}_reason{}", label, suffix), compute, std::move(defines),
                    osg::Shader::COMPUTE, target });
            }
        }
        return result;
    }

    const std::vector<Permutation>& permutations()
    {
        static const std::vector<Permutation> built = buildPermutations();
        return built;
    }

    /// The vertex stage a pipeline pairs with a fragment stage.
    std::string pairedVertex(std::string_view fragment)
    {
        for (const TestingOpenMW::ShaderTemplate& entry : TestingOpenMW::shaderTemplates())
            if (entry.mFragment == fragment)
                return entry.mVertex;
        if (fragment == "clockwork/present.frag")
            return "compatibility/fullscreen_tri.vert";
        if (fragment.starts_with("clockwork/post"))
            return "clockwork/postinput.vert";
        return std::string(fragment.substr(0, fragment.rfind('.'))) + ".vert";
    }

    struct Fixture
    {
        ShaderManager mManager;
        SpirvCompiler mCompiler;

        explicit Fixture(const std::filesystem::path& shaderDir)
        {
            mManager.setShaderPath(shaderDir);
            ShaderManager::DefineMap globals = TestingOpenMW::collectVulkanDefaults(shaderDir);
            mManager.setGlobalDefines(globals);
        }
    };

    Fixture& sharedFixture(const char* shaderDir)
    {
        static Fixture fixture(shaderDir);
        return fixture;
    }

    /// Each stage compiles once per process.
    const CompiledStage& compiledStage(Fixture& fixture, const std::string& name,
        const ShaderManager::DefineMap& defines, osg::Shader::Type stage, SpirvTarget target)
    {
        using Key = std::tuple<std::string, osg::Shader::Type, SpirvTarget, ShaderManager::DefineMap>;
        static std::map<Key, CompiledStage> cache;
        Key key(name, stage, target, defines);
        if (const auto found = cache.find(key); found != cache.end())
            return found->second;
        CompiledStage entry;
        const std::optional<std::string> source = fixture.mManager.getUnifiedSource(name, defines, stage);
        if (!source.has_value())
            entry.mLog = "no source";
        else
        {
            testing::internal::CaptureStdout();
            const std::optional<SpirvResult> result
                = fixture.mCompiler.compile(spirvStage(stage), target, *source, name);
            entry.mLog = testing::internal::GetCapturedStdout();
            if (result.has_value())
            {
                entry.mCompiled = true;
                entry.mLog = result->mLog;
                entry.mDemotes = containsOpcode(result->mCode, spv::Op::OpDemoteToHelperInvocation);
                if (stage != osg::Shader::COMPUTE)
                {
                    entry.mComponents = varyingComponents(stage, result->mCode);
                    entry.mVaryings = userVaryings(result->mCode, varyingStorage(stage));
                }
            }
        }
        return cache.emplace(std::move(key), std::move(entry)).first->second;
    }

    std::string describe(const ShaderManager::DefineMap& defines)
    {
        std::string text;
        for (const auto& [name, value] : defines)
        {
            text += ' ';
            text += name;
            text += '=';
            text += value;
        }
        return text;
    }

    struct SpirvPermutations : ::testing::TestWithParam<std::size_t>
    {
    };

    TEST_P(SpirvPermutations, compiles)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        const Permutation& entry = permutations()[GetParam()];
        const CompiledStage& stage
            = compiledStage(fixture, entry.mTemplate, entry.mDefines, entry.mStage, entry.mTarget);
        ASSERT_TRUE(stage.mCompiled) << entry.mTemplate << describe(entry.mDefines) << '\n' << stage.mLog;
        EXPECT_EQ(stage.mLog, "") << entry.mTemplate << describe(entry.mDefines);
        if (entry.mTarget == SpirvTarget::Vulkan12)
        {
            const bool demotes = entry.mStage == osg::Shader::FRAGMENT && enabled(entry.mDefines, "layerDemote");
            EXPECT_EQ(stage.mDemotes, demotes) << entry.mLabel;
        }
        if (entry.mStage != osg::Shader::COMPUTE)
        {
            EXPECT_LE(stage.mComponents, varyingLimit(entry.mStage));
        }
        if (entry.mStage != osg::Shader::FRAGMENT)
            return;
        // glslang compiles each stage alone and misses a swap.
        const std::string vertex = pairedVertex(entry.mTemplate);
        const CompiledStage& outputs
            = compiledStage(fixture, vertex, entry.mDefines, osg::Shader::VERTEX, entry.mTarget);
        ASSERT_TRUE(outputs.mCompiled) << vertex << '\n' << outputs.mLog;
        EXPECT_EQ(unmatchedInputs(outputs.mVaryings, stage.mVaryings), "") << describe(entry.mDefines);
    }

    INSTANTIATE_TEST_SUITE_P(Shaders, SpirvPermutations, ::testing::Range(std::size_t{ 0 }, permutations().size()),
        [](const auto& paramInfo) { return permutations()[paramInfo.param].mLabel; });

    // glslang's 1.3 and 1.4 clients emit the same words.
    TEST(SpirvTargets, vulkan13_matches_vulkan14)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        std::size_t sampled = 0;
        for (std::size_t index = 0; index < permutations().size(); index += 32)
        {
            const Permutation& entry = permutations()[index];
            if (entry.mTarget != SpirvTarget::Vulkan14)
                continue;
            SCOPED_TRACE(entry.mLabel);
            const std::optional<std::string> source
                = fixture.mManager.getUnifiedSource(entry.mTemplate, entry.mDefines, entry.mStage);
            ASSERT_TRUE(source.has_value());
            const SpirvStage stage = spirvStage(entry.mStage);
            const std::optional<SpirvResult> vulkan13
                = fixture.mCompiler.compile(stage, SpirvTarget::Vulkan13, *source, entry.mTemplate);
            const std::optional<SpirvResult> vulkan14
                = fixture.mCompiler.compile(stage, SpirvTarget::Vulkan14, *source, entry.mTemplate);
            ASSERT_TRUE(vulkan13.has_value());
            ASSERT_TRUE(vulkan14.has_value());
            EXPECT_EQ(vulkan13->mLog, vulkan14->mLog);
            EXPECT_TRUE(vulkan13->mCode == vulkan14->mCode);
            ++sampled;
        }
        EXPECT_GT(sampled, 16u);
    }

    // The rows equal the widest stage; SpirvPermutations bounds every stage.
    TEST(SpirvInterface, widest_stages_set_the_varying_limits)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        // One stage at each limit; any tie would do.
        for (const std::string_view label :
            { "objects__1_vert_weather0_vk14", "objects__1_frag_weather0_vk14_layers1" })
        {
            const auto entry = std::ranges::find(permutations(), label, &Permutation::mLabel);
            ASSERT_NE(entry, permutations().end()) << label;
            const CompiledStage& stage
                = compiledStage(fixture, entry->mTemplate, entry->mDefines, entry->mStage, entry->mTarget);
            ASSERT_TRUE(stage.mCompiled) << label;
            EXPECT_EQ(stage.mComponents, varyingLimit(entry->mStage)) << label << " is not the widest stage";
        }
    }

    /// Fully inlined lit stages, all features on.
    constexpr std::uint64_t sLitInstructions = 22000;

    // The driver compiles each inlined copy again.
    TEST(SpirvInlining, lit_stages_bound_work)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        for (const TestingOpenMW::ShaderTemplate& entry : TestingOpenMW::shaderTemplates())
        {
            if (!isWeatherReceiver(entry))
                continue;
            ShaderManager::DefineMap defines = entry.mDefines;
            for (const auto& [key, value] : shadowDefines(Vulkan::Bindings::sShadowCascades))
                defines[key] = value;
            for (const auto& [key, value] : sWeatherArms)
                defines[key] = value;
            defines["gpuUber"] = "0";
            ShaderManager::applyInstancedDefines(defines, MaterialMode::Bindless);
            const std::optional<std::string> source
                = fixture.mManager.getUnifiedSource(entry.mFragment, defines, osg::Shader::FRAGMENT);
            ASSERT_TRUE(source.has_value()) << entry.mFragment;
            testing::internal::CaptureStdout();
            const std::optional<SpirvResult> compiled
                = fixture.mCompiler.compile(SpirvStage::Fragment, SpirvTarget::Vulkan14, *source, entry.mFragment);
            testing::internal::GetCapturedStdout();
            ASSERT_TRUE(compiled.has_value()) << entry.mFragment;
            std::uint64_t instructions = 0;
            std::uint32_t calls = 0;
            bool function = false;
            for (std::size_t at = 5; at < compiled->mCode.size();)
            {
                const std::uint32_t count = compiled->mCode[at] >> 16;
                ASSERT_GT(count, 0u);
                const spv::Op opcode = static_cast<spv::Op>(compiled->mCode[at] & 0xffff);
                if (opcode == spv::Op::OpFunction)
                    function = true;
                else if (opcode == spv::Op::OpFunctionEnd)
                    function = false;
                else if (function)
                {
                    ++instructions;
                    calls += opcode == spv::Op::OpFunctionCall;
                }
                at += count;
            }
            EXPECT_EQ(calls, 0u) << entry.mFragment;
            EXPECT_LE(instructions, sLitInstructions) << entry.mFragment;
            RecordProperty(entry.mFragment, std::to_string(instructions));
        }
    }

    /// Whether the entry point uses set 0's binding.
    bool readsBinding(const std::vector<std::uint32_t>& code, std::uint32_t binding)
    {
        std::unordered_set<std::uint32_t> zero;
        std::unordered_set<std::uint32_t> bound;
        std::vector<std::uint32_t> entry;
        for (std::size_t at = 5; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            if (count == 0 || at + count > code.size())
                throw std::runtime_error("Malformed SPIR-V");
            const std::span<const std::uint32_t> words(code.data() + at, count);
            at += count;
            const spv::Op opcode = static_cast<spv::Op>(words[0] & 0xffff);
            if (opcode == spv::Op::OpEntryPoint)
            {
                std::size_t word = 3;
                while ((words[word] >> 24) != 0)
                    ++word;
                entry.assign(words.begin() + word + 1, words.end());
            }
            else if (opcode == spv::Op::OpDecorate && count == 4)
            {
                const spv::Decoration decoration = static_cast<spv::Decoration>(words[2]);
                if (decoration == spv::Decoration::DescriptorSet && words[3] == 0)
                    zero.insert(words[1]);
                else if (decoration == spv::Decoration::Binding && words[3] == binding)
                    bound.insert(words[1]);
            }
        }
        return std::ranges::any_of(entry, [&](std::uint32_t id) { return zero.contains(id) && bound.contains(id); });
    }

    // Effects take local shadows per corner, objects per pixel.
    TEST(SpirvParticles, splits_particle_shadows)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        std::size_t checked = 0;
        for (const Permutation& entry : permutations())
        {
            // Effect particles with all light terms, except additive layers.
            const bool wanted = entry.mLabel.find("_particle_effect_diffuse_7") != std::string::npos
                && entry.mLabel.find("_layers2") == std::string::npos
                && entry.mLabel.find("_layers3") == std::string::npos;
            if (entry.mTarget != SpirvTarget::Vulkan14 || !wanted)
                continue;
            SCOPED_TRACE(entry.mLabel);
            const std::optional<std::string> source
                = fixture.mManager.getUnifiedSource(entry.mTemplate, entry.mDefines, entry.mStage);
            ASSERT_TRUE(source.has_value());
            testing::internal::CaptureStdout();
            const std::optional<SpirvResult> compiled
                = fixture.mCompiler.compile(spirvStage(entry.mStage), entry.mTarget, *source, entry.mTemplate);
            testing::internal::GetCapturedStdout();
            ASSERT_TRUE(compiled.has_value());
            for (const std::uint32_t binding : { Vulkan::Bindings::sWorldAtlas, Vulkan::Bindings::sWorldFine })
                EXPECT_TRUE(readsBinding(compiled->mCode, binding)) << binding;
            // The volume twin skips actor slots.
            if (entry.mLabel.find("_sunvolume") == std::string::npos)
            {
                EXPECT_TRUE(readsBinding(compiled->mCode, Vulkan::Bindings::sLocalDepth));
            }
            // Effect pipelines specialise the per-pixel path away.
            if (entry.mStage == osg::Shader::FRAGMENT)
            {
                EXPECT_NE(spirvSpecializations(compiled->mCode) & (1u << 5), 0u);
            }
            ++checked;
        }
        // Both stages of six twins: plain, water, volume, subgroups, layers.
        EXPECT_EQ(checked, 12u);
    }

    /// GLSL.std.450's SMax instruction number.
    constexpr std::uint32_t sSMax = 42;

    struct SourceIndices
    {
        std::size_t mAccesses = 0;
        std::size_t mUnbounded = 0;
    };

    /// Counts hizSource accesses and indices that may be negative.
    SourceIndices hizSourceIndices(const std::vector<std::uint32_t>& code)
    {
        std::unordered_map<std::uint32_t, std::span<const std::uint32_t>> values;
        std::vector<std::span<const std::uint32_t>> chains;
        std::uint32_t source = 0;
        std::uint32_t glsl = 0;
        for (std::size_t at = 5; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            if (count == 0 || at + count > code.size())
                throw std::runtime_error("Malformed SPIR-V");
            const std::span<const std::uint32_t> words(code.data() + at, count);
            at += count;
            switch (static_cast<spv::Op>(words[0] & 0xffff))
            {
                case spv::Op::OpName:
                    if (std::string_view(reinterpret_cast<const char*>(words.data() + 2)) == "hizSource")
                        source = words[1];
                    break;
                case spv::Op::OpExtInstImport:
                    if (std::string_view(reinterpret_cast<const char*>(words.data() + 2)) == "GLSL.std.450")
                        glsl = words[1];
                    break;
                case spv::Op::OpConstant:
                case spv::Op::OpExtInst:
                    values[words[2]] = words;
                    break;
                case spv::Op::OpAccessChain:
                    chains.push_back(words);
                    break;
                default:
                    break;
            }
        }
        const auto nonNegative = [&](const auto& self, std::uint32_t id) -> bool {
            const auto found = values.find(id);
            if (found == values.end())
                return false;
            const std::span<const std::uint32_t> words = found->second;
            if (static_cast<spv::Op>(words[0] & 0xffff) == spv::Op::OpConstant)
                return static_cast<std::int32_t>(words[3]) >= 0;
            return words[3] == glsl && words[4] == sSMax && (self(self, words[5]) || self(self, words[6]));
        };
        SourceIndices result;
        for (const std::span<const std::uint32_t> words : chains)
        {
            if (words[3] != source)
                continue;
            ++result.mAccesses;
            if (words.size() < 5 || !nonNegative(nonNegative, words[4]))
                ++result.mUnbounded;
        }
        return result;
    }

    // Drivers may load a guarded descriptor before its test.
    TEST(SpirvDownsample, hiz_index_never_negative)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        if (shaderDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture& fixture = sharedFixture(shaderDir);
        std::size_t checked = 0;
        for (const Permutation& entry : permutations())
        {
            if (entry.mTemplate != "compatibility/gpuscene_downsample.comp")
                continue;
            SCOPED_TRACE(entry.mLabel);
            const std::optional<std::string> source
                = fixture.mManager.getUnifiedSource(entry.mTemplate, entry.mDefines, entry.mStage);
            ASSERT_TRUE(source.has_value());
            testing::internal::CaptureStdout();
            const std::optional<SpirvResult> compiled
                = fixture.mCompiler.compile(spirvStage(entry.mStage), entry.mTarget, *source, entry.mTemplate);
            testing::internal::GetCapturedStdout();
            ASSERT_TRUE(compiled.has_value());
            const SourceIndices indices = hizSourceIndices(compiled->mCode);
            EXPECT_GT(indices.mAccesses, 0u);
            EXPECT_EQ(indices.mUnbounded, 0u);
            ++checked;
        }
        // Single and multisampled depth on the 1.4 and 1.2 targets.
        EXPECT_EQ(checked, 4u);
    }

    /// One pass of a shipped post technique.
    struct PostPass
    {
        std::string_view mTechnique;
        std::size_t mPass;
        SpirvTarget mTarget;
    };

    std::vector<PostPass> buildPostPasses()
    {
        constexpr std::array<std::pair<std::string_view, std::size_t>, 4> techniques
            = { { { "adjustments", 1 }, { "bloomlinear", 4 }, { "debug", 1 }, { "internal_distortion", 1 } } };
        std::vector<PostPass> result;
        for (const SpirvTarget target : { SpirvTarget::Vulkan14, SpirvTarget::Vulkan13, SpirvTarget::Vulkan12 })
            for (const auto& [name, passes] : techniques)
                for (std::size_t pass = 0; pass < passes; ++pass)
                    result.push_back({ name, pass, target });
        return result;
    }

    const std::vector<PostPass>& postPasses()
    {
        static const std::vector<PostPass> built = buildPostPasses();
        return built;
    }

    struct SpirvPostPermutations : ::testing::TestWithParam<std::size_t>
    {
    };

    TEST_P(SpirvPostPermutations, links)
    {
        const PostPass& entry = postPasses()[GetParam()];
        const std::filesystem::path path = std::filesystem::path{ OPENMW_PROJECT_SOURCE_DIR } / "files" / "data"
            / "shaders" / (std::string(entry.mTechnique) + ".omwfx");
        std::ifstream stream(path, std::ios::binary);
        std::stringstream buffer;
        buffer << stream.rdbuf();
        TestingOpenMW::VFSTestFile file(buffer.str());
        const VFS::Path::Normalized name = Fx::Technique::makeFileName(entry.mTechnique);
        const std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({ { name, &file } });
        Resource::ImageManager images(vfs.get(), 0);
        Fx::Technique technique(*vfs, images, name, std::string(entry.mTechnique), 1920, 1080, true, true);
        ASSERT_TRUE(technique.compile());
        ASSERT_LT(entry.mPass, technique.getPasses().size());
        const Fx::Pass& pass = *technique.getPasses()[entry.mPass];

        const SpirvCompiler compiler;
        const SpirvLinked linked
            = compiler.compileLinked(entry.mTarget, pass.getVulkanSource(technique, osg::Shader::VERTEX),
                pass.getVulkanSource(technique, osg::Shader::FRAGMENT), pass.getName());
        EXPECT_EQ(linked.mError, "");
        EXPECT_FALSE(linked.mVertex.empty());
        EXPECT_FALSE(linked.mFragment.empty());
        EXPECT_LE(varyingComponents(osg::Shader::VERTEX, linked.mVertex), varyingLimit(osg::Shader::VERTEX));
        EXPECT_LE(varyingComponents(osg::Shader::FRAGMENT, linked.mFragment), varyingLimit(osg::Shader::FRAGMENT));
        EXPECT_EQ(unmatchedInputs(userVaryings(linked.mVertex, spv::StorageClass::Output),
                      userVaryings(linked.mFragment, spv::StorageClass::Input)),
            "");
    }

    INSTANTIATE_TEST_SUITE_P(Post, SpirvPostPermutations, ::testing::Range(std::size_t{ 0 }, postPasses().size()),
        [](const auto& paramInfo) {
            const PostPass& entry = postPasses()[paramInfo.param];
            return std::format("{}_{}{}", entry.mTechnique, entry.mPass, targetSuffix(entry.mTarget));
        });
}
