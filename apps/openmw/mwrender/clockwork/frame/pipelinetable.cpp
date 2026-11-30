#include "pipelinetable.hpp"

#include "debugpass.hpp"
#include "preparation.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <osg/BlendEquation>
#include <osg/BlendFunc>
#include <osg/ColorMask>
#include <osg/ColorMaski>
#include <osg/CullFace>
#include <osg/Depth>
#include <osg/Multisample>
#include <osg/PolygonOffset>
#include <osg/StateSet>
#include <osg/Stencil>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/thread.hpp>
#include <components/myguiplatform/guibatch.hpp>
#include <components/resource/statsoverlay.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/shader/shadermanager.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        using GpuVertex = SceneUtil::PackedVertex;
        using GuiVertex = MyGUIPlatform::GuiVertex;

        VkPipeline requiredPipeline(VkPipeline pipeline)
        {
            if (pipeline == VK_NULL_HANDLE)
                throw PreparationError{};
            return pipeline;
        }

        std::mutex sFadeMutex;
        std::shared_ptr<const std::vector<std::uint32_t>> sFadeFragment;

        std::shared_ptr<const std::vector<std::uint32_t>> fadeFragment()
        {
            const std::lock_guard<std::mutex> lock(sFadeMutex);
            return sFadeFragment;
        }

        /// Texture units share the vertex stream.
        constexpr std::array<std::uint32_t, 7> sUvLocations = { 3, 5, 8, 9, 10, 11, 12 };

        constexpr std::uint32_t sNormalLocation = 1;
        constexpr std::uint32_t sTexCoord7Location = 13;
        constexpr std::uint32_t sPaletteLocation = 4;
        constexpr std::uint32_t sMaterialLocation = 7;
        constexpr std::uint32_t sSlotLocation = 6;
        /// Fragment specialisation: the pipeline blends.
        constexpr std::uint32_t sBlendedConstant = 0;
        /// Fragment specialisation: a translucent object sheet.
        constexpr std::uint32_t sSheetConstant = 1;
        /// Fragment specialisation: samples a fade spreads over.
        constexpr std::uint32_t sFadeSamplesConstant = 2;
        /// Fragment specialisation: the colour draw cuts fade holes.
        constexpr std::uint32_t sFadeHolesConstant = 3;
        constexpr std::uint32_t sLocalSlotsConstant = 4;
        /// Fragment specialisation: slots come from the slot pass.
        constexpr std::uint32_t sSlotReadConstant = 6;
        /// Fade fragment specialisation: it writes the slot surface.
        constexpr std::uint32_t sSlotWritesConstant = 7;
        constexpr std::uint32_t sClearColourConstant = 9;
        /// Fragment specialisation: layered stores run the world test.
        constexpr std::uint32_t sLocalWorldConstant = 10;

        PipelineKey normalizeKey(PipelineKey key, const Shader::SpirvProgram* program, bool libraries)
        {
            // Libraries already share fragments between vertex variants.
            if (!libraries)
                key.mSkinning = true;
            // Slotless keys pay off for blends only.
            const bool slotless = !key.mLocalSlots && key.mBlend && !key.mDepthOnly && program != nullptr
                && (program->mFragmentConstants & (1u << sLocalSlotsConstant)) != 0;
            if (!slotless)
                key.mLocalSlots = true;
            // Slot preparation holds the registers; slotted keys keep the test.
            if (key.mLocalWorld || key.mLocalSlots || !key.mBlend || key.mDepthOnly || program == nullptr
                || (program->mFragmentConstants & (1u << sLocalWorldConstant)) == 0)
                key.mLocalWorld = true;
            if (key.mDynamicTests)
            {
                key.mCullMode = VK_CULL_MODE_NONE;
                key.mDepthCompare = VK_COMPARE_OP_ALWAYS;
            }
            if (!key.mBlend)
            {
                key.mSourceFactor = VK_BLEND_FACTOR_ONE;
                key.mDestinationFactor = VK_BLEND_FACTOR_ZERO;
                key.mBlendOp = VK_BLEND_OP_ADD;
            }
            if (key.mNormalsFormat == VK_FORMAT_UNDEFINED)
                key.mNormalsWrite = true;
            if (!key.mStencil)
            {
                key.mStencilCompare = VK_COMPARE_OP_ALWAYS;
                key.mStencilFail = VK_STENCIL_OP_KEEP;
                key.mStencilPass = VK_STENCIL_OP_KEEP;
                key.mStencilDepthFail = VK_STENCIL_OP_KEEP;
                key.mStencilMask = 0xffffffffu;
                key.mStencilReference = 0;
            }
            if (!key.mDepthOnly && program != nullptr)
            {
                if ((program->mFragmentConstants & (1u << sFadeHolesConstant)) == 0)
                    key.mFadeHoles = false;
                if ((program->mFragmentConstants & (1u << sSlotReadConstant)) == 0)
                    key.mSlotRead = false;
                if ((program->mFragmentConstants & (1u << sParticleCornersConstant)) == 0)
                    key.mParticleCorners = false;
            }
            if (key.mDepthOnly)
                key.mParticleCorners = false;
            if (key.mDepthOnly)
                key.mSlotRead = false;
            return key;
        }

        /// A blended object receiving its own shadows.
        bool translucentSheet(const PipelineKey& key, const Shader::SpirvProgram& program)
        {
            const auto defined = [&](const char* name) {
                const auto found = program.mDefines.find(name);
                return found != program.mDefines.end() && found->second == "1";
            };
            // A layer may write its depth later; fades are actors.
            return key.mBlend && program.mTemplate == "compatibility/objects" && !defined("layerDepth")
                && !defined("fadeBlend");
        }

        bool clearColour(const PipelineKey& key)
        {
            return key.mBlend && key.mBlendOp == VK_BLEND_OP_ADD && key.mSourceFactor == VK_BLEND_FACTOR_SRC_ALPHA
                && (key.mDestinationFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                    || key.mDestinationFactor == VK_BLEND_FACTOR_ONE);
        }

        std::optional<std::vector<std::uint32_t>> inputLocations(std::span<const std::uint32_t> code)
        {
            constexpr std::uint32_t opEntryPoint = 15;
            constexpr std::uint32_t opVariable = 59;
            constexpr std::uint32_t opDecorate = 71;
            constexpr std::uint32_t vertexModel = 0;
            constexpr std::uint32_t inputStorage = 1;
            constexpr std::uint32_t locationDecoration = 30;
            std::unordered_map<std::uint32_t, std::uint32_t> locations;
            std::unordered_set<std::uint32_t> inputs;
            std::vector<std::uint32_t> interfaces;
            bool found = false;
            const bool valid
                = Shader::visitInstructions(code, [&](std::uint32_t opcode, std::span<const std::uint32_t> operands) {
                      if (opcode == opDecorate && operands.size() >= 3 && operands[1] == locationDecoration)
                          locations[operands[0]] = operands[2];
                      else if (opcode == opVariable && operands.size() >= 3 && operands[2] == inputStorage)
                          inputs.insert(operands[1]);
                      else if (opcode == opEntryPoint && operands.size() >= 3 && operands[0] == vertexModel)
                      {
                          std::size_t first = 2;
                          while (first < operands.size())
                          {
                              const std::uint32_t word = operands[first++];
                              if ((word & 0xff) == 0 || (word & 0xff00) == 0 || (word & 0xff0000) == 0
                                  || (word & 0xff000000) == 0)
                                  break;
                          }
                          interfaces.insert(interfaces.end(), operands.begin() + first, operands.end());
                          found = true;
                      }
                      return true;
                  });
            if (!valid || !found)
                return std::nullopt;
            std::vector<std::uint32_t> result;
            for (const std::uint32_t id : interfaces)
                if (const auto location = locations.find(id); inputs.contains(id) && location != locations.end())
                    result.push_back(location->second);
            return result;
        }

        /// True unless the code proves whole-pixel shading.
        bool sampleShading(std::span<const std::uint32_t> code)
        {
            constexpr std::uint32_t opCapability = 17;
            constexpr std::uint32_t sampleRateShading = 35;
            bool sample = false;
            // Capabilities lead the module.
            const bool valid
                = Shader::visitInstructions(code, [&](std::uint32_t opcode, std::span<const std::uint32_t> operands) {
                      sample = opcode == opCapability && !operands.empty() && operands[0] == sampleRateShading;
                      return opcode == opCapability && !sample;
                  });
            return !valid || sample;
        }

        /// True when a fragment library needs the sample state.
        bool fragmentSamples(const PipelineKey& key, const Shader::SpirvProgram& program, bool renderPasses)
        {
            // Render passes and fades carry the sample count.
            return renderPasses || key.mDepthOnly
                || (Shader::spirvSpecializations(program.mFragment) & (1u << sFadeSamplesConstant)) != 0
                || sampleShading(program.mFragment);
        }

        /// Fragment library keys one driver compile serves.
        PipelineKey compileUnit(const PipelineKey& library, const Shader::SpirvProgram& program)
        {
            // Depth writes stay: NVIDIA compiles them apart.
            PipelineKey unit = library;
            // Programs sharing fragment SPIR-V share the compile.
            if (program.mFragmentCode != 0)
                unit.mFragment = program.mFragmentCode;
            const PipelineKey defaults;
            unit.mColourFormat = defaults.mColourFormat;
            unit.mColourMask = defaults.mColourMask;
            unit.mAlphaToCoverage = defaults.mAlphaToCoverage;
            unit.mDepthTest = defaults.mDepthTest;
            unit.mDepthCompare = defaults.mDepthCompare;
            unit.mStencil = defaults.mStencil;
            unit.mStencilCompare = defaults.mStencilCompare;
            unit.mStencilFail = defaults.mStencilFail;
            unit.mStencilPass = defaults.mStencilPass;
            unit.mStencilDepthFail = defaults.mStencilDepthFail;
            unit.mStencilMask = defaults.mStencilMask;
            unit.mStencilReference = defaults.mStencilReference;
            return unit;
        }

        constexpr VkColorComponentFlags sAllChannels
            = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        bool enabled(const osg::StateSet& state, osg::StateAttribute::GLMode mode, bool fallback)
        {
            const osg::StateAttribute::GLModeValue value = state.getMode(mode);
            if (value == osg::StateAttribute::INHERIT)
                return fallback;
            return (value & osg::StateAttribute::ON) != 0;
        }

        template <class T>
        const T* attribute(const osg::StateSet& state, osg::StateAttribute::Type type)
        {
            return dynamic_cast<const T*>(state.getAttribute(type));
        }

        VkBlendFactor blendFactor(osg::BlendFunc::BlendFuncMode mode)
        {
            switch (mode)
            {
                case osg::BlendFunc::ZERO:
                    return VK_BLEND_FACTOR_ZERO;
                case osg::BlendFunc::ONE:
                    return VK_BLEND_FACTOR_ONE;
                case osg::BlendFunc::SRC_COLOR:
                    return VK_BLEND_FACTOR_SRC_COLOR;
                case osg::BlendFunc::ONE_MINUS_SRC_COLOR:
                    return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                case osg::BlendFunc::DST_COLOR:
                    return VK_BLEND_FACTOR_DST_COLOR;
                case osg::BlendFunc::ONE_MINUS_DST_COLOR:
                    return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
                case osg::BlendFunc::SRC_ALPHA:
                    return VK_BLEND_FACTOR_SRC_ALPHA;
                case osg::BlendFunc::ONE_MINUS_SRC_ALPHA:
                    return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                case osg::BlendFunc::DST_ALPHA:
                    return VK_BLEND_FACTOR_DST_ALPHA;
                case osg::BlendFunc::ONE_MINUS_DST_ALPHA:
                    return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
                case osg::BlendFunc::CONSTANT_COLOR:
                    return VK_BLEND_FACTOR_CONSTANT_COLOR;
                case osg::BlendFunc::ONE_MINUS_CONSTANT_COLOR:
                    return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
                case osg::BlendFunc::CONSTANT_ALPHA:
                    return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                case osg::BlendFunc::ONE_MINUS_CONSTANT_ALPHA:
                    return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
                case osg::BlendFunc::SRC_ALPHA_SATURATE:
                    return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
                default:
                    return VK_BLEND_FACTOR_ONE;
            }
        }

        VkBlendOp blendOp(osg::BlendEquation::Equation equation)
        {
            switch (equation)
            {
                case osg::BlendEquation::FUNC_SUBTRACT:
                    return VK_BLEND_OP_SUBTRACT;
                case osg::BlendEquation::FUNC_REVERSE_SUBTRACT:
                    return VK_BLEND_OP_REVERSE_SUBTRACT;
                case osg::BlendEquation::RGBA_MIN:
                case osg::BlendEquation::ALPHA_MIN:
                    return VK_BLEND_OP_MIN;
                case osg::BlendEquation::RGBA_MAX:
                case osg::BlendEquation::ALPHA_MAX:
                    return VK_BLEND_OP_MAX;
                default:
                    return VK_BLEND_OP_ADD;
            }
        }

        VkCompareOp compareOp(osg::Stencil::Function function)
        {
            switch (function)
            {
                case osg::Stencil::NEVER:
                    return VK_COMPARE_OP_NEVER;
                case osg::Stencil::LESS:
                    return VK_COMPARE_OP_LESS;
                case osg::Stencil::EQUAL:
                    return VK_COMPARE_OP_EQUAL;
                case osg::Stencil::LEQUAL:
                    return VK_COMPARE_OP_LESS_OR_EQUAL;
                case osg::Stencil::GREATER:
                    return VK_COMPARE_OP_GREATER;
                case osg::Stencil::NOTEQUAL:
                    return VK_COMPARE_OP_NOT_EQUAL;
                case osg::Stencil::GEQUAL:
                    return VK_COMPARE_OP_GREATER_OR_EQUAL;
                default:
                    return VK_COMPARE_OP_ALWAYS;
            }
        }

        VkCompareOp compareOp(osg::Depth::Function function)
        {
            switch (function)
            {
                case osg::Depth::NEVER:
                    return VK_COMPARE_OP_NEVER;
                case osg::Depth::LESS:
                    return VK_COMPARE_OP_GREATER;
                case osg::Depth::EQUAL:
                    return VK_COMPARE_OP_EQUAL;
                case osg::Depth::LEQUAL:
                    return VK_COMPARE_OP_GREATER_OR_EQUAL;
                case osg::Depth::GREATER:
                    return VK_COMPARE_OP_LESS;
                case osg::Depth::NOTEQUAL:
                    return VK_COMPARE_OP_NOT_EQUAL;
                case osg::Depth::GEQUAL:
                    return VK_COMPARE_OP_LESS_OR_EQUAL;
                default:
                    return VK_COMPARE_OP_ALWAYS;
            }
        }

        VkStencilOp stencilOp(osg::Stencil::Operation operation)
        {
            switch (operation)
            {
                case osg::Stencil::ZERO:
                    return VK_STENCIL_OP_ZERO;
                case osg::Stencil::REPLACE:
                    return VK_STENCIL_OP_REPLACE;
                case osg::Stencil::INCR:
                    return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
                case osg::Stencil::DECR:
                    return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
                case osg::Stencil::INVERT:
                    return VK_STENCIL_OP_INVERT;
                case osg::Stencil::INCR_WRAP:
                    return VK_STENCIL_OP_INCREMENT_AND_WRAP;
                case osg::Stencil::DECR_WRAP:
                    return VK_STENCIL_OP_DECREMENT_AND_WRAP;
                default:
                    return VK_STENCIL_OP_KEEP;
            }
        }

        std::uint32_t colourMask(const osg::ColorMask& mask)
        {
            std::uint32_t result = 0;
            if (mask.getRedMask())
                result |= VK_COLOR_COMPONENT_R_BIT;
            if (mask.getGreenMask())
                result |= VK_COLOR_COMPONENT_G_BIT;
            if (mask.getBlueMask())
                result |= VK_COLOR_COMPONENT_B_BIT;
            if (mask.getAlphaMask())
                result |= VK_COLOR_COMPONENT_A_BIT;
            return result;
        }

        std::uint32_t cullMode(const osg::StateSet& state)
        {
            if (!enabled(state, GL_CULL_FACE, true))
                return VK_CULL_MODE_NONE;
            const osg::CullFace* const face = attribute<osg::CullFace>(state, osg::StateAttribute::CULLFACE);
            if (face == nullptr)
                return VK_CULL_MODE_BACK_BIT;
            switch (face->getMode())
            {
                case osg::CullFace::FRONT:
                    return VK_CULL_MODE_FRONT_BIT;
                case osg::CullFace::FRONT_AND_BACK:
                    return VK_CULL_MODE_FRONT_AND_BACK;
                default:
                    return VK_CULL_MODE_BACK_BIT;
            }
        }

        VkPipelineLayout pipelineLayout(const Vulkan::Layouts& layouts, const PipelineKey& key)
        {
            return key.mLayout != VK_NULL_HANDLE ? key.mLayout : layouts.pipeline();
        }

        /// @note Null when the device refuses it.
        VkPipeline buildLibrary(const Vulkan::Device& device, const Vulkan::Layouts& layouts,
            const Vulkan::PipelineCache& cache, LibraryPart part, const PipelineKey& key,
            const Shader::SpirvProgram& program);

        /// Links one library per part, optimised across them.
        VkPipeline linkLibraries(const Vulkan::Device& device, const Vulkan::PipelineCache& cache,
            const PipelineInfo& output, std::span<const VkPipeline> libraries);
    }

    std::size_t PipelineKeyHash::operator()(const PipelineKey& key) const
    {
        std::size_t seed = 0;
        std::apply(
            [&](const auto&... field) {
                ((seed = seed * 1099511628211ull ^ std::hash<std::decay_t<decltype(field)>>{}(field)), ...);
            },
            key.fields());
        return seed;
    }

    bool alphaToCoverage(const osg::StateSet& state)
    {
        return enabled(state, GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, false);
    }

    PipelineKey pipelineKey(
        const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat colour, VkFormat depth)
    {
        PipelineKey key;
        key.mVertex = program.mVertexHash;
        key.mFragment = program.mFragmentHash;
        key.mColourFormat = colour;
        key.mDepthFormat = depth;
        key.mCullMode = cullMode(state);

        key.mBlend = enabled(state, GL_BLEND, false);
        key.mAlphaToCoverage = alphaToCoverage(state);
        if (const osg::BlendFunc* const blend = attribute<osg::BlendFunc>(state, osg::StateAttribute::BLENDFUNC))
        {
            key.mSourceFactor = blendFactor(static_cast<osg::BlendFunc::BlendFuncMode>(blend->getSource()));
            key.mDestinationFactor = blendFactor(static_cast<osg::BlendFunc::BlendFuncMode>(blend->getDestination()));
        }
        else if (key.mBlend)
        {
            key.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
        if (const osg::BlendEquation* const equation
            = attribute<osg::BlendEquation>(state, osg::StateAttribute::BLENDEQUATION))
            key.mBlendOp = blendOp(equation->getEquation());

        key.mDepthTest = depth != VK_FORMAT_UNDEFINED && enabled(state, GL_DEPTH_TEST, true);
        if (const osg::Depth* const depthState = attribute<osg::Depth>(state, osg::StateAttribute::DEPTH))
        {
            key.mDepthCompare = compareOp(depthState->getFunction());
            key.mDepthWrite = depthState->getWriteMask();
        }
        // A pass without depth cannot write it.
        key.mDepthWrite = key.mDepthWrite && depth != VK_FORMAT_UNDEFINED;
        key.mDepthClamp = enabled(state, GL_DEPTH_CLAMP, false);

        if (const osg::ColorMask* const mask = attribute<osg::ColorMask>(state, osg::StateAttribute::COLORMASK))
            key.mColourMask = colourMask(*mask);
        // The shader visitor masks normals off blended objects.
        if (const auto* const normals
            = dynamic_cast<const osg::ColorMaski*>(state.getAttribute(osg::StateAttribute::COLORMASK, 1)))
            key.mNormalsWrite
                = normals->getRedMask() || normals->getGreenMask() || normals->getBlueMask() || normals->getAlphaMask();

        key.mStencil = enabled(state, GL_STENCIL_TEST, false);
        if (const osg::Stencil* const stencil = attribute<osg::Stencil>(state, osg::StateAttribute::STENCIL))
        {
            key.mStencilCompare = compareOp(stencil->getFunction());
            key.mStencilFail = stencilOp(stencil->getStencilFailOperation());
            key.mStencilDepthFail = stencilOp(stencil->getStencilPassAndDepthFailOperation());
            key.mStencilPass = stencilOp(stencil->getStencilPassAndDepthPassOperation());
            key.mStencilMask = stencil->getWriteMask();
            key.mStencilReference = static_cast<std::uint32_t>(stencil->getFunctionRef());
        }

        key.mOffset = enabled(state, GL_POLYGON_OFFSET_FILL, false);
        if (const osg::PolygonOffset* const offset
            = attribute<osg::PolygonOffset>(state, osg::StateAttribute::POLYGONOFFSET))
        {
            // Scene states carry forward depth; the pass stores reversed.
            key.mOffsetFactor = -offset->getFactor();
            key.mOffsetUnits = -offset->getUnits();
        }
        return key;
    }

    PipelineKey prepassKey(const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth)
    {
        PipelineKey key = pipelineKey(state, program, VK_FORMAT_UNDEFINED, depth);
        key.mSlotOutput = true;
        const auto defined = [&](const char* name) {
            const auto found = program.mDefines.find(name);
            return found != program.mDefines.end() && found->second == "1";
        };
        if (!defined("depthAlpha"))
        {
            // Buckets sharing a shape share one.
            key.mFragment = 0;
            key.mDepthOnly = true;
            key.mFadeFragment = true;
        }
        else
        {
            // The shader writes its coverage; some drivers ignore the state.
            key.mAlphaToCoverage = false;
        }
        // The main pass owns colour and stencil.
        key.mBlend = false;
        key.mStencil = false;
        return key;
    }

    PipelineKey postDepthKey(const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth)
    {
        PipelineKey key = pipelineKey(state, program, VK_FORMAT_UNDEFINED, depth);
        // The classic override: no blend, default depth.
        key.mBlend = false;
        key.mStencil = false;
        key.mDepthTest = true;
        key.mDepthWrite = true;
        key.mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
        return key;
    }

    PipelineKey layerKey(
        const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat colour, VkFormat depth, bool multiply)
    {
        PipelineKey key = pipelineKey(state, program, colour, depth);
        // Farther layers must still reach the slots.
        key.mDepthWrite = false;
        key.mNormalsWrite = false;
        key.mAlphaToCoverage = false;
        // A multiply keeps its blend to scale the scene behind.
        if (multiply)
            return key;
        // Stores write no colour; the blend marks them transparent.
        key.mBlend = true;
        key.mSourceFactor = VK_BLEND_FACTOR_ONE;
        key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        key.mBlendOp = VK_BLEND_OP_ADD;
        // Some drivers drop stores without colour writes.
        key.mColourMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
        return key;
    }

    PipelineKey castingKey(
        const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat depth, const ShadowCasting& casting)
    {
        PipelineKey key = pipelineKey(state, program, VK_FORMAT_UNDEFINED, depth);
        // Only the culled faces follow the bucket.
        key.mCullMode = casting.mFrontFaceCulling && enabled(state, GL_CULL_FACE, true) ? VK_CULL_MODE_FRONT_BIT
                                                                                        : VK_CULL_MODE_NONE;
        key.mBlend = false;
        key.mStencil = false;
        key.mDepthTest = true;
        key.mDepthWrite = true;
        // Stored depth grows away from the light.
        key.mDepthCompare = VK_COMPARE_OP_LESS;
        key.mDepthClamp = casting.mClamp;
        key.mOffset = true;
        key.mOffsetFactor = casting.mOffsetFactor;
        // Clamped maps take the constant through the projection.
        key.mOffsetUnits = casting.mClamp ? 0.f : casting.mOffsetUnits;
        return key;
    }

    DepthRange depthRange(const osg::StateSet& state)
    {
        const osg::Depth* const depth = attribute<osg::Depth>(state, osg::StateAttribute::DEPTH);
        if (depth == nullptr)
            return {};
        const double near = std::clamp(depth->getZNear(), 0.0, 1.0);
        const double far = std::clamp(depth->getZFar(), 0.0, 1.0);
        return { static_cast<float>(1.0 - far), static_cast<float>(1.0 - near) };
    }

    std::size_t compileWorkers(std::size_t threads, std::size_t reserved, std::uint64_t memoryBytes)
    {
        const std::size_t byThreads = threads > reserved ? threads - reserved : 1;
        // A driver compile can peak near this much.
        constexpr std::uint64_t compileBytes = std::uint64_t{ 128 } << 20;
        // Compiles in flight get an eighth of memory.
        const std::size_t byMemory
            = memoryBytes == 0 ? byThreads : static_cast<std::size_t>(memoryBytes / 8 / compileBytes);
        constexpr std::size_t maxWorkers = 16;
        return std::clamp<std::size_t>(std::min(byThreads, byMemory), 1, maxWorkers);
    }

    CompileCount compileCount(const CompileProgress& now, const CompileProgress& since)
    {
        // Builds pending at since end after it too.
        return CompileCount{ now.mBuilt - since.mBuilt, now.mQueued - since.mBuilt };
    }

    std::size_t compileSteps(const CompileProgress& now, const CompileProgress& since)
    {
        const auto [done, total] = compileCount(now, since);
        // Running this long shows half a build.
        constexpr double halfway = 2e6;
        const std::size_t counted = std::min(now.mRunning.size(), total - done);
        double running = 0;
        for (std::size_t i = 0; i < counted; ++i)
        {
            const double elapsed = static_cast<double>(std::max<std::int64_t>(now.mRunning[i], 0));
            // Nears a whole build, never reaches it.
            running += elapsed / (elapsed + halfway);
        }
        return done * sBuildSteps + static_cast<std::size_t>(running * static_cast<double>(sBuildSteps - 1));
    }

    std::size_t CompileBar::step(const CompileProgress& now, const CompileProgress& since)
    {
        const std::size_t total = compileCount(now, since).mTotal;
        if (total == 0)
            return mShown;
        // Builds queued later shrink no share already shown.
        const std::size_t steps = compileSteps(now, since) * sRange / (total * sBuildSteps);
        mShown = std::max(mShown, std::min(steps, sRange));
        return mShown;
    }

    std::size_t DiscoveryBar::step(const CompileProgress& now)
    {
        if (mTotal == 0)
            return mShown;
        const std::size_t round = mRound.step(now, mSince);
        const std::size_t done = std::min(mDone, mTotal);
        const std::size_t taken = std::clamp(mTaken, done, mTotal);
        const std::size_t steps = (done * CompileBar::sRange + (taken - done) * round) / mTotal;
        mShown = std::max(mShown, std::min(steps, CompileBar::sRange));
        return mShown;
    }

    void DiscoveryBar::settle(const CompileProgress& now)
    {
        mDone = std::max(mDone, std::min(mTaken, mTotal));
        mSince = now;
        mRound = CompileBar{};
    }

    PipelineTable::PipelineTable(const Vulkan::Device& device, const Vulkan::Layouts& layouts,
        const Vulkan::PipelineCache& cache, std::size_t workers, bool libraries)
        : mDevice(device)
        , mLayouts(layouts)
        , mCache(cache)
        , mStarted(std::max<std::size_t>(workers, 1))
        , mPool(mStarted.size())
        , mActive(mPool)
        , mLibraries(libraries && device.caps().mPipelineLibrary)
    {
        for (std::size_t index = 0; index < mStarted.size(); ++index)
            mWorkers.emplace_back([this, index] { work(index); });
    }

    void PipelineTable::setHelpers(std::size_t count)
    {
        std::vector<std::thread> stopped;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mActive = mPool + count;
            if (mStarted.size() < mActive)
                mStarted.resize(mActive);
            while (mWorkers.size() > mActive)
            {
                stopped.push_back(std::move(mWorkers.back()));
                mWorkers.pop_back();
            }
        }
        mWork.notify_all();
        for (std::thread& helper : stopped)
            helper.join();
        while (mWorkers.size() < mActive)
        {
            const std::size_t index = mWorkers.size();
            mWorkers.emplace_back([this, index] { work(index); });
        }
    }

    PipelineTable::~PipelineTable()
    {
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mWork.notify_all();
        for (std::thread& worker : mWorkers)
            worker.join();
        collect();
        mDevice.waitIdle();
        for (const auto& [key, pipeline] : mPipelines)
            if (pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(mDevice.handle(), pipeline, nullptr);
        for (const auto& libraries : mLibraryMaps)
            for (const auto& [key, library] : libraries)
                if (library.mPipeline != VK_NULL_HANDLE)
                    vkDestroyPipeline(mDevice.handle(), library.mPipeline, nullptr);
    }

    std::array<std::size_t, sLibraryParts> PipelineTable::libraryCounts() const
    {
        const std::lock_guard<std::mutex> lock(mLibraryMutex);
        return mLibraryCounts;
    }

    VkPipeline PipelineTable::library(LibraryPart part, const PipelineKey& key, const Shader::SpirvProgram& program)
    {
        const std::size_t index = static_cast<std::size_t>(part);
        std::unique_lock<std::mutex> lock(mLibraryMutex);
        // The 1.2 entry translates dynamic rendering to render passes.
        const bool passes = mDevice.caps().mEntry == Vulkan::Entry::Vulkan12;
        const auto found = mLibraryMaps[index].try_emplace(libraryKey(part, key, program, passes));
        // References outlive a rehash.
        Library& entry = found.first->second;
        if (!found.second)
        {
            // A second compile of a running build is wasted.
            mLibraryBuilt.wait(lock, [&entry] { return entry.mReady; });
            return entry.mPipeline;
        }
        std::optional<PipelineKey> unit;
        if (part == LibraryPart::Fragment)
        {
            unit = compileUnit(found.first->first, program);
            const auto building = mUnits.try_emplace(*unit, &entry);
            if (!building.second)
            {
                // The driver's cache then serves this build.
                const Library* other = building.first->second;
                mLibraryBuilt.wait(lock, [other] { return other->mReady; });
                unit.reset();
            }
        }
        lock.unlock();
        VkPipeline built = VK_NULL_HANDLE;
        std::exception_ptr error;
        try
        {
            built = buildLibrary(mDevice, mLayouts, mCache, part, key, program);
        }
        catch (...)
        {
            error = std::current_exception();
        }
        lock.lock();
        entry.mPipeline = built;
        entry.mReady = true;
        if (unit.has_value())
            mUnits.erase(*unit);
        if (built != VK_NULL_HANDLE)
            ++mLibraryCounts[index];
        lock.unlock();
        mLibraryBuilt.notify_all();
        {
            const std::lock_guard<std::mutex> queued(mMutex);
            mWork.notify_all();
        }
        if (error != nullptr)
        {
            try
            {
                std::rethrow_exception(error);
            }
            catch (const std::exception& exception)
            {
                Log(Debug::Error) << "No pipeline library for bucket state: " << exception.what();
            }
            catch (...)
            {
                Log(Debug::Error) << "Unknown pipeline library failure";
            }
        }
        return built;
    }

    VkPipeline PipelineTable::link(const PipelineKey& key, const Shader::SpirvProgram& program)
    {
        std::array<VkPipeline, sLibraryParts> parts{};
        for (std::size_t part = 0; part < sLibraryParts; ++part)
        {
            parts[part] = library(static_cast<LibraryPart>(part), key, program);
            if (parts[part] == VK_NULL_HANDLE)
                return VK_NULL_HANDLE;
        }
        const PipelineInfo output(
            key, program, pipelineLayout(mLayouts, key), mDevice.caps().mDepthClamp, libraryParts(LibraryPart::Output),
            mDevice.caps().mEntry == Vulkan::Entry::Vulkan12);
        return linkLibraries(mDevice, mCache, output, parts);
    }

    PipelineTable::Built PipelineTable::build(const Job& job)
    {
        const auto begin = std::chrono::steady_clock::now();
        VkPipeline pipeline = VK_NULL_HANDLE;
        try
        {
            if (job.mProgram == nullptr)
                throw std::runtime_error("No shader program for pipeline");
            // Programs without stage hashes cannot share libraries.
            if (mLibraries && !job.mKey.mDepthOnly && job.mProgram->mVertexHash != 0
                && job.mProgram->mFragmentHash != 0)
                pipeline = link(job.mKey, *job.mProgram);
            if (pipeline == VK_NULL_HANDLE)
                pipeline = buildPipeline(mDevice, mLayouts, mCache, job.mKey, *job.mProgram);
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "No pipeline for bucket state: " << error.what();
        }
        catch (...)
        {
            Log(Debug::Error) << "Unknown pipeline build failure";
        }
        const std::int64_t cost
            = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
        return Built{ job.mKey, pipeline, PipelineRecord{ job.mProgram, cost } };
    }

    void PipelineTable::keep(Built built)
    {
        mMicroseconds += built.mRecord.mBuildMicroseconds;
        mRecords.push_back(std::move(built.mRecord));
        mPipelines.emplace(built.mKey, built.mPipeline);
    }

    void PipelineTable::collect()
    {
        std::vector<Built> done;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            done.swap(mDone);
            for (const Built& built : done)
                mPending.erase(built.mKey);
        }
        for (Built& built : done)
            keep(std::move(built));
    }

    VkPipeline PipelineTable::get(
        const PipelineKey& requested, const std::shared_ptr<const Shader::SpirvProgram>& program)
    {
        const PipelineKey key = normalizeKey(requested, program.get(), mLibraries);
        auto found = mPipelines.find(key);
        if (found != mPipelines.end())
            return requiredPipeline(found->second);
        collect();
        found = mPipelines.find(key);
        if (found != mPipelines.end())
            return requiredPipeline(found->second);

        CompileScope::require("scene pipeline");
        ++mBlocks;
        std::optional<Job> taken;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            if (mPending.contains(key))
            {
                // Waiting in line could outlast every build ahead.
                const auto queued = std::find_if(
                    mQueue.begin(), mQueue.end(), [&](const Job& job) { return !job.mTask && job.mKey == key; });
                if (queued == mQueue.end())
                {
                    mBuilt.wait(lock, [&] {
                        return std::any_of(
                            mDone.begin(), mDone.end(), [&](const Built& built) { return built.mKey == key; });
                    });
                    lock.unlock();
                    collect();
                    return requiredPipeline(mPipelines.at(key));
                }
                taken = std::move(*queued);
                mQueue.erase(queued);
            }
        }

        Built built = build(taken.has_value() ? *taken : Job{ key, program, {} });
        const VkPipeline pipeline = built.mPipeline;
        if (program != nullptr)
            Log(Debug::Verbose) << "Built a " << program->mTemplate << " pipeline on first use in "
                                << built.mRecord.mBuildMicroseconds / 1000 << " ms";
        if (taken.has_value() || pipeline == VK_NULL_HANDLE)
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            if (pipeline == VK_NULL_HANDLE && mPreparationError == nullptr)
                mPreparationError = std::make_exception_ptr(PreparationError{});
            if (taken.has_value())
            {
                mPending.erase(key);
                ++mProgress.mBuilt;
                mProgress.mMicroseconds += built.mRecord.mBuildMicroseconds;
            }
        }
        if (taken.has_value())
            mBuilt.notify_all();
        keep(std::move(built));
        return requiredPipeline(pipeline);
    }

    VkPipeline PipelineTable::find(const PipelineKey& requested, const Shader::SpirvProgram* program)
    {
        const PipelineKey key = normalizeKey(requested, program, mLibraries);
        auto found = mPipelines.find(key);
        if (found == mPipelines.end())
        {
            collect();
            found = mPipelines.find(key);
        }
        return found != mPipelines.end() ? found->second : VK_NULL_HANDLE;
    }

    VkPipeline PipelineTable::request(
        const PipelineKey& requested, const std::shared_ptr<const Shader::SpirvProgram>& program)
    {
        const PipelineKey key = normalizeKey(requested, program.get(), mLibraries);
        auto found = mPipelines.find(key);
        if (found != mPipelines.end())
            return requiredPipeline(found->second);
        collect();
        found = mPipelines.find(key);
        if (found != mPipelines.end())
            return requiredPipeline(found->second);
        CompileScope::require("scene pipeline");
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            if (!mPending.insert(key).second)
                return VK_NULL_HANDLE;
            mQueue.push_back(Job{ key, program, {} });
            ++mProgress.mQueued;
        }
        mWork.notify_one();
        return VK_NULL_HANDLE;
    }

    std::size_t PipelineTable::size() const
    {
        // Moves with progress(), which counts a build once it ends.
        const std::lock_guard<std::mutex> lock(mMutex);
        return mPipelines.size() + mDone.size();
    }

    std::vector<PipelineKey> PipelineTable::keys() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        std::vector<PipelineKey> result;
        result.reserve(mPipelines.size() + mDone.size());
        for (const auto& [key, pipeline] : mPipelines)
            result.push_back(key);
        for (const Built& built : mDone)
            result.push_back(built.mKey);
        return result;
    }

    CompileProgress PipelineTable::progress() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        CompileProgress result = mProgress;
        const auto now = std::chrono::steady_clock::now();
        for (const std::optional<std::chrono::steady_clock::time_point>& started : mStarted)
            if (started.has_value())
                result.mRunning.push_back(
                    std::chrono::duration_cast<std::chrono::microseconds>(now - *started).count());
        return result;
    }

    void PipelineTable::checkPreparation() const
    {
        std::exception_ptr error;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            error = mPreparationError;
        }
        if (error != nullptr)
            rethrowPreparation(error);
    }

    bool PipelineTable::waitDone(std::chrono::milliseconds timeout) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mBuilt.wait_for(lock, timeout, [&] { return mProgress.pending() == 0; });
    }

    void PipelineTable::post(std::function<void()> task, bool counted)
    {
        CompileScope::require("compile task");
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mQueue.push_back(Job{ {}, nullptr, std::move(task), counted });
            if (counted)
            {
                ++mProgress.mQueued;
                ++mProgress.mTasks;
            }
        }
        mWork.notify_one();
    }

    void PipelineTable::work(std::size_t index)
    {
        // Pool workers yield to loading screens and the record thread.
        if (index < mPool && sIdlePool.load(std::memory_order_relaxed))
            Misc::setCurrentThreadIdlePriority();
        Diagnostics::nameThread("pipelines");
        const auto ready = [&](Job& job) {
            if (job.mTask || !mLibraries || job.mKey.mDepthOnly || job.mProgram == nullptr
                || job.mProgram->mVertexHash == 0 || job.mProgram->mFragmentHash == 0)
                return true;
            const std::lock_guard<std::mutex> libraries(mLibraryMutex);
            if (job.mWaiting != nullptr && !job.mWaiting->mReady)
                return false;
            job.mWaiting = nullptr;
            const bool passes = mDevice.caps().mEntry == Vulkan::Entry::Vulkan12;
            for (std::size_t part = 0; part < sLibraryParts; ++part)
            {
                const auto key = libraryKey(static_cast<LibraryPart>(part), job.mKey, *job.mProgram, passes);
                const auto found = mLibraryMaps[part].find(key);
                if (found != mLibraryMaps[part].end() && !found->second.mReady)
                {
                    job.mWaiting = &found->second;
                    return false;
                }
                // Builds of one compile unit run one at a time.
                const auto unit
                    = found == mLibraryMaps[part].end() && part == static_cast<std::size_t>(LibraryPart::Fragment)
                    ? mUnits.find(compileUnit(key, *job.mProgram))
                    : mUnits.end();
                if (unit != mUnits.end())
                {
                    job.mWaiting = unit->second;
                    return false;
                }
            }
            return true;
        };
        std::unique_lock<std::mutex> lock(mMutex);
        while (true)
        {
            auto next = mQueue.end();
            mWork.wait(lock, [&] {
                if (mStop || index >= mActive)
                    return true;
                for (next = mQueue.begin(); next != mQueue.end(); ++next)
                    if (ready(*next))
                        return true;
                return false;
            });
            if (mStop || index >= mActive)
                return;
            const Job job = std::move(*next);
            mQueue.erase(next);
            if (!job.mTask || job.mCounted)
                mStarted[index] = std::chrono::steady_clock::now();
            lock.unlock();
            if (job.mTask)
            {
                std::exception_ptr error;
                try
                {
                    job.mTask();
                }
                catch (...)
                {
                    error = std::current_exception();
                }
                lock.lock();
                if (mPreparationError == nullptr)
                    mPreparationError = std::move(error);
                if (job.mCounted)
                {
                    mStarted[index].reset();
                    ++mProgress.mBuilt;
                    mBuilt.notify_all();
                }
                continue;
            }
            Built built = build(job);
            lock.lock();
            if (built.mPipeline == VK_NULL_HANDLE && mPreparationError == nullptr)
                mPreparationError = std::make_exception_ptr(PreparationError{});
            mStarted[index].reset();
            ++mProgress.mBuilt;
            mProgress.mMicroseconds += built.mRecord.mBuildMicroseconds;
            mDone.push_back(std::move(built));
            mBuilt.notify_all();
        }
    }

    void showCompiles(const PipelineTable& table, Loading::Listener& listener, const CompileProgress& since,
        const CompileStep& step, const std::function<std::string(std::size_t, std::size_t)>& label)
    {
        CompileProgress now = table.progress();
        table.checkPreparation();
        if (now.pending() == 0)
            return;
        const Loading::ScopedLoad load(&listener);
        listener.setProgressRange(CompileBar::sRange);
        std::optional<CompileCount> shown;
        while (true)
        {
            // Builds queued meanwhile join the count.
            const CompileCount count = compileCount(now, since);
            if (shown != count)
            {
                listener.setLabel(label(count.mDone, count.mTotal));
                shown = count;
            }
            listener.setProgress(step(now));
            if (now.pending() == 0)
                break;
            // Draws and takes window events meanwhile.
            listener.increaseProgress(0);
            table.waitDone(std::chrono::milliseconds(33));
            now = table.progress();
            table.checkPreparation();
        }
    }

    DiscoveryRounds::DiscoveryRounds(const CompileProgress& start)
        : mStart(start)
        , mSince(start)
        , mBegin(std::chrono::steady_clock::now())
    {
    }

    DiscoveryRounds::Verdict DiscoveryRounds::next(const CompileProgress& now, std::size_t misses)
    {
        Verdict verdict;
        verdict.mQueued = now.mQueued - mSince.mQueued;
        mSince = now;
        ++mRound;
        mEmpty = verdict.mQueued != 0 ? 0 : mEmpty + 1;
        // Frames right after a loading screen miss some passes.
        constexpr int settledRounds = 2;
        constexpr int maxRounds = 8;
        verdict.mLast = mEmpty >= settledRounds || mRound >= maxRounds;
        // Discovery goes on while the workers build.
        verdict.mWait = (verdict.mQueued == 0 || verdict.mLast) && misses != 0;
        if (verdict.mWait)
            mEmpty = 0;
        return verdict;
    }

    void setFadeFragment(std::vector<std::uint32_t> code)
    {
        auto shared = std::make_shared<const std::vector<std::uint32_t>>(std::move(code));
        const std::lock_guard<std::mutex> lock(sFadeMutex);
        sFadeFragment = std::move(shared);
    }

    namespace
    {
        constexpr std::array<VkDynamicState, 5> sDynamicStates{ VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP };

        constexpr VkGraphicsPipelineLibraryFlagsEXT sVertexParts
            = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT
            | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
    }

    VkGraphicsPipelineLibraryFlagsEXT libraryParts(LibraryPart part)
    {
        switch (part)
        {
            case LibraryPart::Vertex:
                return sVertexParts;
            case LibraryPart::Fragment:
                return VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
            case LibraryPart::Output:
                break;
        }
        return VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
    }

    void PipelineInfo::addStage(std::span<const std::uint32_t> code, VkShaderStageFlagBits stage)
    {
        mCode[mStageCount] = code;
        VkPipelineShaderStageCreateInfo& entry = mStages[mStageCount];
        entry.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        entry.stage = stage;
        entry.pName = "main";
        if (stage == VK_SHADER_STAGE_FRAGMENT_BIT)
        {
            const std::uint32_t mask = Shader::spirvSpecializations(code);
            std::uint32_t used = 0;
            for (std::size_t index = 0; index < mEntries.size(); ++index)
                if ((mask & (1u << mEntries[index].constantID)) != 0)
                {
                    mConstants[used] = mConstants[index];
                    mEntries[used] = { mEntries[index].constantID,
                        static_cast<std::uint32_t>(used * sizeof(std::uint32_t)), sizeof(std::uint32_t) };
                    ++used;
                }
            mSpecialization.mapEntryCount = used;
            mSpecialization.dataSize = used * sizeof(std::uint32_t);
            entry.pSpecializationInfo = used != 0 ? &mSpecialization : nullptr;
        }
        ++mStageCount;
    }

    PipelineInfo::PipelineInfo(const PipelineKey& key, const Shader::SpirvProgram& program, VkPipelineLayout layout,
        bool depthClamp, VkGraphicsPipelineLibraryFlagsEXT parts, bool renderPasses)
    {
        const bool whole = parts == 0;
        const bool vertexParts = whole || (parts & sVertexParts) != 0;
        const bool fragmentPart = whole || (parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) != 0;
        const bool outputPart = whole || (parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) != 0;
        if (vertexParts)
        {
            addStage(program.mVertex, VK_SHADER_STAGE_VERTEX_BIT);
            // Skinning and effect corners specialize the vertex stage.
            const std::uint32_t mask = Shader::spirvSpecializations(program.mVertex);
            std::uint32_t used = 0;
            for (const auto& [id, value] :
                { std::pair{ 0u, key.mSkinning }, std::pair{ sParticleCornersConstant, key.mParticleCorners } })
                if ((mask & (1u << id)) != 0)
                {
                    mVertexConstants[used] = value ? VK_TRUE : VK_FALSE;
                    mVertexEntries[used]
                        = { id, static_cast<std::uint32_t>(used * sizeof(VkBool32)), sizeof(VkBool32) };
                    ++used;
                }
            if (used != 0)
            {
                mVertexSpecialization
                    = { used, mVertexEntries.data(), used * sizeof(VkBool32), mVertexConstants.data() };
                mStages[0].pSpecializationInfo = &mVertexSpecialization;
            }
        }
        // Fixed-function state specializes fragment work.
        mConstants = { key.mBlend ? VK_TRUE : VK_FALSE, translucentSheet(key, program) ? VK_TRUE : VK_FALSE,
            key.mSamples, key.mFadeHoles ? VK_TRUE : VK_FALSE, key.mLocalSlots ? VK_TRUE : VK_FALSE,
            key.mSlotRead ? VK_TRUE : VK_FALSE, key.mSlotWrite ? VK_TRUE : VK_FALSE,
            key.mParticleCorners ? VK_TRUE : VK_FALSE, clearColour(key) ? VK_TRUE : VK_FALSE,
            key.mLocalWorld ? VK_TRUE : VK_FALSE };
        mEntries = { {
            { sBlendedConstant, 0, sizeof(VkBool32) },
            { sSheetConstant, sizeof(VkBool32), sizeof(VkBool32) },
            { sFadeSamplesConstant, 2 * sizeof(VkBool32), sizeof(std::uint32_t) },
            { sFadeHolesConstant, 3 * sizeof(VkBool32), sizeof(VkBool32) },
            { sLocalSlotsConstant, 4 * sizeof(VkBool32), sizeof(VkBool32) },
            { sSlotReadConstant, 5 * sizeof(VkBool32), sizeof(VkBool32) },
            { sSlotWritesConstant, 6 * sizeof(VkBool32), sizeof(VkBool32) },
            { sParticleCornersConstant, 7 * sizeof(VkBool32), sizeof(VkBool32) },
            { sClearColourConstant, 8 * sizeof(VkBool32), sizeof(VkBool32) },
            { sLocalWorldConstant, 9 * sizeof(VkBool32), sizeof(VkBool32) },
        } };
        mSpecialization
            = { static_cast<std::uint32_t>(mEntries.size()), mEntries.data(), sizeof(mConstants), mConstants.data() };
        if (fragmentPart && !key.mDepthOnly)
            addStage(program.mFragment, VK_SHADER_STAGE_FRAGMENT_BIT);
        else if (fragmentPart && key.mFadeFragment)
        {
            // Fading statics leave dithered holes in the depth.
            mFade = fadeFragment();
            if (mFade != nullptr && !mFade->empty())
                addStage(*mFade, VK_SHADER_STAGE_FRAGMENT_BIT);
        }

        mBindings = { {
            { 0, sizeof(GpuVertex), VK_VERTEX_INPUT_RATE_VERTEX },
            { 1, sizeof(std::uint32_t), VK_VERTEX_INPUT_RATE_INSTANCE },
        } };
        mAttributes = {
            { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, mPosition) },
            { 1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, mNormal) },
            { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuVertex, mColor) },
            { sTexCoord7Location, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(GpuVertex, mTexCoord7) },
            { sPaletteLocation, 0, VK_FORMAT_R32G32_UINT, offsetof(GpuVertex, mPalette) },
            { sMaterialLocation, 0, VK_FORMAT_R32_UINT, offsetof(GpuVertex, mMaterial) },
            { sSlotLocation, 1, VK_FORMAT_R32_UINT, 0 },
        };
        mAttributes.push_back({ sUvLocations[0], 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GpuVertex, mUv) });
        // Sets 1-6 sit in a wide mesh's next record.
        for (std::size_t unit = 1; unit < sUvLocations.size(); ++unit)
            mAttributes.push_back({ sUvLocations[unit], 0, VK_FORMAT_R32G32_SFLOAT,
                static_cast<std::uint32_t>(
                    sizeof(GpuVertex) + offsetof(SceneUtil::PackedUvs, mUv) + (unit - 1) * 2 * sizeof(float)) });
        const bool packedVertex = !key.mGuiVertex && !key.mDebugVertex && !key.mDebugShape && !key.mStatsQuad;
        if (key.mGuiVertex)
        {
            constexpr std::uint32_t uv = offsetof(GuiVertex, mUv);
            mBindings[0].stride = sizeof(GuiVertex);
            mAttributes = {
                { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GuiVertex, mPosition) },
                { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GuiVertex, mColour) },
                { sUvLocations[0], 0, VK_FORMAT_R32G32_SFLOAT, uv },
            };
            // The vertex profile declares inputs the GUI drops.
            mAttributes.push_back({ sNormalLocation, 0, VK_FORMAT_R32G32_SFLOAT, uv });
            mAttributes.push_back({ sTexCoord7Location, 0, VK_FORMAT_R32G32_SFLOAT, uv });
            for (std::size_t unit = 1; unit < sUvLocations.size(); ++unit)
                mAttributes.push_back({ sUvLocations[unit], 0, VK_FORMAT_R32G32_SFLOAT, uv });
        }
        if (key.mDebugVertex || key.mDebugShape)
        {
            mBindings[0].stride = sizeof(DebugVertex);
            // A shape's colour bytes carry its normal.
            const VkFormat colour = key.mDebugShape ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R8G8B8A8_UNORM;
            mAttributes = {
                { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(DebugVertex, mPosition) },
                { 2, 0, colour, offsetof(DebugVertex, mColour) },
            };
        }
        if (key.mDebugShape)
        {
            mBindings[1].stride = sizeof(DebugInstance);
            mAttributes.push_back({ 3, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(DebugInstance, mPlace) });
            mAttributes.push_back({ 4, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(DebugInstance, mScale) });
            mAttributes.push_back({ 5, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(DebugInstance, mColour) });
        }

        if (key.mStatsQuad)
        {
            mBindings[0] = { 0, sizeof(Resource::StatsQuad), VK_VERTEX_INPUT_RATE_INSTANCE };
            mAttributes = {
                { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Resource::StatsQuad, mRect) },
                { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Resource::StatsQuad, mColour) },
                { 2, 0, VK_FORMAT_R32_UINT, offsetof(Resource::StatsQuad, mGlyph) },
            };
        }

        const auto locations = inputLocations(program.mVertex);
        if (locations)
            std::erase_if(mAttributes, [&](const VkVertexInputAttributeDescription& attribute) {
                return std::find(locations->begin(), locations->end(), attribute.location) == locations->end();
            });
        // Narrow meshes have no next record to read.
        if (locations && packedVertex && !key.mPostPass && !Shader::ShaderManager::readsUvSets(program.mDefines)
            && std::any_of(mAttributes.begin(), mAttributes.end(), [](const VkVertexInputAttributeDescription& value) {
                   return value.binding == 0 && value.offset >= sizeof(GpuVertex);
               }))
            throw std::runtime_error("Narrow program " + program.mTemplate + " reads UV sets 1-6");

        mVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        mVertexInput.vertexBindingDescriptionCount
            = std::any_of(mAttributes.begin(), mAttributes.end(),
                  [](const VkVertexInputAttributeDescription& value) { return value.binding == 1; })
            ? static_cast<std::uint32_t>(mBindings.size())
            : 1;
        mVertexInput.pVertexBindingDescriptions = mBindings.data();
        mVertexInput.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(mAttributes.size());
        mVertexInput.pVertexAttributeDescriptions = mAttributes.data();
        // A post pass places its triangle by vertex index.
        if (key.mPostPass || program.mDefines.contains("OPENMW_PULL_VERTEX"))
        {
            mVertexInput.vertexBindingDescriptionCount = 0;
            mVertexInput.vertexAttributeDescriptionCount = 0;
        }

        mAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        mAssembly.topology = static_cast<VkPrimitiveTopology>(key.mTopology);

        mViewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        mViewport.viewportCount = 1;
        mViewport.scissorCount = 1;

        mRaster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        mRaster.polygonMode = key.mPolygonLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        mRaster.cullMode = key.mCullMode;
        mRaster.frontFace = key.mClockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        mRaster.depthClampEnable = key.mDepthClamp && depthClamp ? VK_TRUE : VK_FALSE;
        mRaster.depthBiasEnable = key.mOffset ? VK_TRUE : VK_FALSE;
        mRaster.depthBiasConstantFactor = key.mOffsetUnits;
        mRaster.depthBiasSlopeFactor = key.mOffsetFactor;
        mRaster.lineWidth = 1;

        mMultisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        mMultisample.rasterizationSamples = static_cast<VkSampleCountFlagBits>(key.mSamples);
        mMultisample.alphaToCoverageEnable = key.mAlphaToCoverage ? VK_TRUE : VK_FALSE;

        VkStencilOpState stencil{};
        stencil.failOp = static_cast<VkStencilOp>(key.mStencilFail);
        stencil.passOp = static_cast<VkStencilOp>(key.mStencilPass);
        stencil.depthFailOp = static_cast<VkStencilOp>(key.mStencilDepthFail);
        stencil.compareOp = static_cast<VkCompareOp>(key.mStencilCompare);
        stencil.compareMask = 0xffffffffu;
        stencil.writeMask = key.mStencilMask;
        stencil.reference = key.mStencilReference;

        mDepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        mDepthStencil.depthTestEnable = key.mDepthTest ? VK_TRUE : VK_FALSE;
        mDepthStencil.depthWriteEnable = key.mDepthWrite ? VK_TRUE : VK_FALSE;
        mDepthStencil.depthCompareOp = static_cast<VkCompareOp>(key.mDepthCompare);
        mDepthStencil.stencilTestEnable = key.mStencil ? VK_TRUE : VK_FALSE;
        mDepthStencil.front = stencil;
        mDepthStencil.back = stencil;

        VkPipelineColorBlendAttachmentState& attachment = mAttachments[0];
        attachment.blendEnable = key.mBlend ? VK_TRUE : VK_FALSE;
        attachment.srcColorBlendFactor = static_cast<VkBlendFactor>(key.mSourceFactor);
        attachment.dstColorBlendFactor = static_cast<VkBlendFactor>(key.mDestinationFactor);
        attachment.colorBlendOp = static_cast<VkBlendOp>(key.mBlendOp);
        attachment.srcAlphaBlendFactor = static_cast<VkBlendFactor>(key.mSourceFactor);
        attachment.dstAlphaBlendFactor = static_cast<VkBlendFactor>(key.mDestinationFactor);
        attachment.alphaBlendOp = static_cast<VkBlendOp>(key.mBlendOp);
        attachment.colorWriteMask = key.mColourMask;

        // Classic disables blending on the normals buffer.
        mAttachments[1] = attachment;
        mAttachments[1].blendEnable = VK_FALSE;
        mAttachments[1].colorWriteMask = key.mNormalsWrite ? sAllChannels : 0;
        const bool normals = key.mNormalsFormat != VK_FORMAT_UNDEFINED;
        mBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        mBlend.attachmentCount = (key.mColourFormat != VK_FORMAT_UNDEFINED ? 1 : 0) + (normals ? 1 : 0);
        mBlend.pAttachments = mAttachments.data();
        // Unused first attachments keep the surface at location two.
        // The 1.2 prepass declares location two even when its optional target is
        // absent. An explicit unused reference documents the discarded output;
        // trailing unused references remain compatible with the shorter pass.
        if (key.mSlotSurface || (renderPasses && key.mSlotOutput))
        {
            mAttachments[2] = mAttachments[1];
            mAttachments[2].colorWriteMask = key.mSlotSurface && key.mSlotWrite
                ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT : 0;
            mBlend.attachmentCount = 3;
        }

        mDynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        mDynamic.dynamicStateCount = key.mDynamicTests ? 5 : key.mDynamicFrontFace ? 3 : 2;
        mDynamic.pDynamicStates = sDynamicStates.data();

        mColourFormats = { static_cast<VkFormat>(key.mColourFormat), static_cast<VkFormat>(key.mNormalsFormat),
            key.mSlotSurface ? sSlotSurfaceFormat : VK_FORMAT_UNDEFINED };
        mRendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        mRendering.colorAttachmentCount = mBlend.attachmentCount;
        mRendering.pColorAttachmentFormats = mColourFormats.data();
        mRendering.depthAttachmentFormat = static_cast<VkFormat>(key.mDepthFormat);
        if (key.mDepthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT)
            mRendering.stencilAttachmentFormat = static_cast<VkFormat>(key.mDepthFormat);

        mPipeline.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        mPipeline.pNext = &mRendering;
        mPipeline.stageCount = mStageCount;
        mPipeline.pStages = mStageCount != 0 ? mStages.data() : nullptr;
        mPipeline.pVertexInputState = &mVertexInput;
        mPipeline.pInputAssemblyState = &mAssembly;
        mPipeline.pViewportState = &mViewport;
        mPipeline.pRasterizationState = &mRaster;
        mPipeline.pMultisampleState = &mMultisample;
        mPipeline.pDepthStencilState = &mDepthStencil;
        mPipeline.pColorBlendState = &mBlend;
        mPipeline.pDynamicState = &mDynamic;
        mPipeline.layout = layout;
        if (whole)
            return;

        // A library keeps only its parts' state, and the samples.
        mLibrary.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
        mLibrary.flags = parts;
        // The 1.2 entry's render pass comes from these, read first.
        mRendering.pNext = &mLibrary;
        // Keeps what an optimised link needs.
        mPipeline.flags
            |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
        // Links may read stage code; the library owns its modules.
        for (std::uint32_t index = 0; index < mStageCount; ++index)
        {
            mModules[index].sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            mModules[index].codeSize = mCode[index].size_bytes();
            mModules[index].pCode = mCode[index].data();
            mStages[index].pNext = &mModules[index];
        }
        if ((parts & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) == 0)
        {
            mPipeline.pVertexInputState = nullptr;
            mPipeline.pInputAssemblyState = nullptr;
        }
        if ((parts & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) == 0)
        {
            mPipeline.pViewportState = nullptr;
            mPipeline.pRasterizationState = nullptr;
            if (!fragmentPart || !key.mDynamicTests)
                mPipeline.pDynamicState = nullptr;
        }
        if (!fragmentPart)
            mPipeline.pDepthStencilState = nullptr;
        if (!outputPart)
            mPipeline.pColorBlendState = nullptr;
        // The output part then gives the link its samples.
        if (!outputPart && fragmentPart && !fragmentSamples(key, program, renderPasses))
            mPipeline.pMultisampleState = nullptr;
    }

    namespace
    {
        /// Shader modules that live for one creation.
        class StageModules
        {
        public:
            StageModules(const Vulkan::Device& device, const PipelineInfo& described)
                : mDevice(device)
            {
                const VkGraphicsPipelineCreateInfo& info = described.info();
                for (std::uint32_t index = 0; index < info.stageCount; ++index)
                {
                    const std::span<const std::uint32_t> code = described.code(index);
                    VkShaderModuleCreateInfo moduleInfo{};
                    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                    moduleInfo.codeSize = code.size_bytes();
                    moduleInfo.pCode = code.data();
                    mStages[index] = info.pStages[index];
                    Vulkan::check(vkCreateShaderModule(device.handle(), &moduleInfo, nullptr, &mModules[index]),
                        "vkCreateShaderModule");
                    mStages[index].module = mModules[index];
                }
            }

            ~StageModules()
            {
                for (const VkShaderModule module : mModules)
                    if (module != VK_NULL_HANDLE)
                        vkDestroyShaderModule(mDevice.handle(), module, nullptr);
            }

            StageModules(const StageModules&) = delete;
            StageModules& operator=(const StageModules&) = delete;

            const VkPipelineShaderStageCreateInfo* stages() const { return mStages.data(); }

        private:
            const Vulkan::Device& mDevice;
            std::array<VkShaderModule, 2> mModules{};
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            std::array<VkPipelineShaderStageCreateInfo, 2> mStages{};
        };

        /// @param what The log's name for it.
        VkPipeline createPipeline(const Vulkan::Device& device, const Vulkan::PipelineCache& cache,
            const VkGraphicsPipelineCreateInfo& info, std::string_view what, std::string_view name)
        {
            CompileScope::require("graphics pipeline");
            VkPipeline pipeline = VK_NULL_HANDLE;
            const VkResult result = cache.create(info, pipeline);
            if (result != VK_SUCCESS)
            {
                Log(Debug::Error) << "No " << what << " for bucket state: " << Vulkan::resultName(result);
                return VK_NULL_HANDLE;
            }
            device.setName(Vulkan::objectHandle(pipeline), VK_OBJECT_TYPE_PIPELINE, name);
            return pipeline;
        }

        VkPipeline createPipeline(const Vulkan::Device& device, const Vulkan::PipelineCache& cache,
            const PipelineInfo& described, std::string_view what, std::string_view name)
        {
            CompileScope::require("graphics pipeline");
            const StageModules modules(device, described);
            VkGraphicsPipelineCreateInfo info = described.info();
            info.pStages = info.stageCount != 0 ? modules.stages() : nullptr;
            return createPipeline(device, cache, info, what, name);
        }

    }

    VkPipeline buildPipeline(const Vulkan::Device& device, const Vulkan::Layouts& layouts,
        const Vulkan::PipelineCache& cache, const PipelineKey& key, const Shader::SpirvProgram& program)
    {
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, program.mTemplate, program.mVertexHash,
            key.mDepthOnly ? 0 : program.mFragmentHash);
        const PipelineInfo info(key, program, pipelineLayout(layouts, key), device.caps().mDepthClamp, 0,
            device.caps().mEntry == Vulkan::Entry::Vulkan12);
        return createPipeline(device, cache, info, "pipeline", "bucket pipeline");
    }

    PipelineKey libraryKey(
        LibraryPart part, const PipelineKey& key, const Shader::SpirvProgram& program, bool renderPasses)
    {
        PipelineKey state;
        state.mLayout = key.mLayout;
        state.mDynamicTests = key.mDynamicTests;
        switch (part)
        {
            case LibraryPart::Vertex:
                state.mVertex = program.mVertexHash;
                state.mSkinning = key.mSkinning;
                state.mParticleCorners
                    = (Shader::spirvSpecializations(program.mVertex) & (1u << sParticleCornersConstant)) != 0
                    && key.mParticleCorners;
                state.mTopology = key.mTopology;
                state.mGuiVertex = key.mGuiVertex;
                state.mDebugVertex = key.mDebugVertex;
                state.mDebugShape = key.mDebugShape;
                state.mStatsQuad = key.mStatsQuad;
                state.mPostPass = key.mPostPass;
                state.mPolygonLine = key.mPolygonLine;
                state.mCullMode = key.mCullMode;
                state.mClockwise = key.mClockwise;
                state.mDynamicFrontFace = key.mDynamicFrontFace;
                state.mDepthClamp = key.mDepthClamp;
                state.mOffset = key.mOffset;
                state.mOffsetFactor = key.mOffsetFactor;
                state.mOffsetUnits = key.mOffsetUnits;
                break;
            case LibraryPart::Fragment:
            {
                const std::uint32_t mask = Shader::spirvSpecializations(program.mFragment);
                const bool samples = fragmentSamples(key, program, renderPasses);
                state.mFragment = program.mFragmentHash;
                state.mDepthOnly = key.mDepthOnly;
                // NVIDIA compiles a fragment stage again per these.
                state.mSamples = samples ? key.mSamples : static_cast<std::uint32_t>(VK_SAMPLE_COUNT_1_BIT);
                state.mBlend = (mask & ((1u << sBlendedConstant) | (1u << sSheetConstant))) != 0 && key.mBlend;
                if ((mask & (1u << sClearColourConstant)) != 0 && clearColour(key))
                    state.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                state.mColourFormat = key.mColourFormat;
                state.mAlphaToCoverage = samples && key.mAlphaToCoverage;
                state.mFadeHoles = (mask & (1u << sFadeHolesConstant)) != 0 && key.mFadeHoles;
                state.mLocalSlots = (mask & (1u << sLocalSlotsConstant)) == 0 || key.mLocalSlots;
                state.mLocalWorld = (mask & (1u << sLocalWorldConstant)) == 0 || key.mLocalWorld;
                state.mSlotRead = (mask & (1u << sSlotReadConstant)) != 0 && key.mSlotRead;
                state.mParticleCorners = (mask & (1u << sParticleCornersConstant)) != 0 && key.mParticleCorners;
                // The shared fade fragment writes the surface or not.
                if (key.mDepthOnly || (mask & (1u << sSlotWritesConstant)) != 0)
                    state.mSlotWrite = key.mSlotWrite;
                // Colourless layer stores keep their own stage.
                state.mColourMask = key.mColourMask;
                state.mDepthTest = key.mDepthTest;
                state.mDepthWrite = key.mDepthWrite;
                state.mDepthCompare = key.mDepthCompare;
                state.mStencil = key.mStencil;
                state.mStencilCompare = key.mStencilCompare;
                state.mStencilFail = key.mStencilFail;
                state.mStencilPass = key.mStencilPass;
                state.mStencilDepthFail = key.mStencilDepthFail;
                state.mStencilMask = key.mStencilMask;
                state.mStencilReference = key.mStencilReference;
                break;
            }
            case LibraryPart::Output:
                state.mColourFormat = key.mColourFormat;
                state.mNormalsFormat = key.mNormalsFormat;
                state.mDepthFormat = key.mDepthFormat;
                state.mBlend = key.mBlend;
                state.mSourceFactor = key.mSourceFactor;
                state.mDestinationFactor = key.mDestinationFactor;
                state.mBlendOp = key.mBlendOp;
                state.mColourMask = key.mColourMask;
                state.mNormalsWrite = key.mNormalsWrite;
                state.mSamples = key.mSamples;
                state.mAlphaToCoverage = key.mAlphaToCoverage;
                state.mSlotSurface = key.mSlotSurface;
                state.mSlotWrite = key.mSlotWrite;
                break;
        }
        // Libraries linked together need compatible render passes.
        if (renderPasses)
        {
            state.mColourFormat = key.mColourFormat;
            state.mNormalsFormat = key.mNormalsFormat;
            state.mDepthFormat = key.mDepthFormat;
            state.mSamples = key.mSamples;
            state.mSlotOutput = key.mSlotOutput;
            state.mSlotSurface = key.mSlotSurface;
        }
        return state;
    }

    namespace
    {
        VkPipeline buildLibrary(const Vulkan::Device& device, const Vulkan::Layouts& layouts,
            const Vulkan::PipelineCache& cache, LibraryPart part, const PipelineKey& key,
            const Shader::SpirvProgram& program)
        {
            const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, program.mTemplate,
                part == LibraryPart::Vertex ? program.mVertexHash : 0,
                part == LibraryPart::Fragment ? program.mFragmentHash : 0);
            const PipelineInfo info(key, program, pipelineLayout(layouts, key), device.caps().mDepthClamp,
                libraryParts(part), device.caps().mEntry == Vulkan::Entry::Vulkan12);
            return createPipeline(device, cache, info.info(), "pipeline library", "pipeline library");
        }

        VkPipeline linkLibraries(const Vulkan::Device& device, const Vulkan::PipelineCache& cache,
            const PipelineInfo& output, std::span<const VkPipeline> libraries)
        {
            VkPipelineLibraryCreateInfoKHR linked{};
            linked.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
            linked.libraryCount = static_cast<std::uint32_t>(libraries.size());
            linked.pLibraries = libraries.data();
            // The 1.2 entry translates these to the libraries' render pass.
            VkPipelineRenderingCreateInfo rendering = output.rendering();
            rendering.pNext = &linked;
            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.pNext = &rendering;
            info.pMultisampleState = output.info().pMultisampleState;
            info.layout = output.info().layout;
            // Runs like a whole build; NVIDIA reuses the compiled stages.
            info.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
            const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, "linked");
            return createPipeline(device, cache, info, "linked pipeline", "bucket pipeline");
        }
    }
}
