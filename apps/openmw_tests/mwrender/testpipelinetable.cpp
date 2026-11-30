#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>

#include <components/loadinglistener/loadinglistener.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/vulkan/instance.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/ColorMaski>
#include <osg/CullFace>
#include <osg/Depth>
#include <osg/PolygonOffset>
#include <osg/StateSet>

namespace MWRender::Clockwork
{
    struct PipelineTableTest
    {
        static bool setFragmentReady(
            PipelineTable& table, const PipelineKey& key, const Shader::SpirvProgram& program, bool ready)
        {
            const bool passes = table.mDevice.caps().mEntry == Vulkan::Entry::Vulkan12;
            {
                const std::lock_guard<std::mutex> queued(table.mMutex);
                {
                    const std::lock_guard<std::mutex> libraries(table.mLibraryMutex);
                    auto& entries = table.mLibraryMaps[static_cast<std::size_t>(LibraryPart::Fragment)];
                    const auto found = entries.find(libraryKey(LibraryPart::Fragment, key, program, passes));
                    if (found == entries.end() || found->second.mPipeline == VK_NULL_HANDLE)
                        return false;
                    found->second.mReady = ready;
                }
                table.mWork.notify_all();
            }
            table.mLibraryBuilt.notify_all();
            return true;
        }

        static bool waitPipeline(PipelineTable& table, const PipelineKey& key)
        {
            std::unique_lock<std::mutex> lock(table.mMutex);
            return table.mBuilt.wait_for(lock, std::chrono::seconds(10), [&] {
                for (const auto& built : table.mDone)
                    if (built.mKey == key && built.mPipeline != VK_NULL_HANDLE)
                        return true;
                return false;
            });
        }
    };
}

namespace
{
    using namespace MWRender::Clockwork;

    Shader::SpirvProgram makeProgram()
    {
        Shader::SpirvProgram program;
        program.mVertexHash = 0x1111;
        program.mFragmentHash = 0x2222;
        return program;
    }

    PipelineKey opaqueKey()
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        return pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
    }

    TEST(CompileScope, counts_every_miss)
    {
        const auto before = CompileScope::misses();
        {
            CompileScope allowed(true);
            CompileScope::require("allowed control");
        }
        EXPECT_EQ(CompileScope::misses(), before);
        {
            CompileScope reported(Compiles::Reported);
            for (unsigned i = 0; i < 80; ++i)
                CompileScope::require("reported control");
        }
        EXPECT_EQ(CompileScope::misses(), before + 80);
        {
            CompileScope rejected(false);
            EXPECT_THROW(CompileScope::require("rejected control"), PreparationError);
        }
        EXPECT_EQ(CompileScope::misses(), before + 81);
    }

    TEST(PipelineKey, takes_the_program_and_the_formats)
    {
        const PipelineKey key = opaqueKey();
        EXPECT_EQ(key.mVertex, 0x1111u);
        EXPECT_EQ(key.mFragment, 0x2222u);
        EXPECT_EQ(key.mColourFormat, VK_FORMAT_R16G16B16A16_SFLOAT);
        EXPECT_EQ(key.mDepthFormat, VK_FORMAT_D32_SFLOAT);
    }

    TEST(PipelineKey, culls_back_faces_and_writes_depth_by_default)
    {
        const PipelineKey key = opaqueKey();
        EXPECT_EQ(key.mCullMode, VK_CULL_MODE_BACK_BIT);
        EXPECT_TRUE(key.mDepthTest);
        EXPECT_TRUE(key.mDepthWrite);
        EXPECT_FALSE(key.mBlend);
        EXPECT_FALSE(key.mStencil);
        EXPECT_FALSE(key.mOffset);
        EXPECT_EQ(key.mDepthCompare, VK_COMPARE_OP_GREATER_OR_EQUAL);
    }

    TEST(PipelineKey, reads_the_blend_function_of_the_state)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setAttribute(new osg::BlendFunc(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE_MINUS_SRC_ALPHA));
        const PipelineKey key = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_TRUE(key.mBlend);
        EXPECT_EQ(key.mSourceFactor, VK_BLEND_FACTOR_SRC_ALPHA);
        EXPECT_EQ(key.mDestinationFactor, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
    }

    TEST(PipelineKey, uses_osg_blend_defaults)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        const auto implicit = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        state->setAttribute(new osg::BlendFunc);
        const auto explicitDefault
            = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_EQ(implicit.mSourceFactor, explicitDefault.mSourceFactor);
        EXPECT_EQ(implicit.mDestinationFactor, explicitDefault.mDestinationFactor);
    }

    TEST(PipelineKey, keeps_normals_off_where_the_state_masks_them)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        EXPECT_TRUE(
            pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT).mNormalsWrite);
        // What the shader visitor gives a blended object.
        state->setAttribute(new osg::ColorMaski(1, false, false, false, false));
        const PipelineKey key = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_FALSE(key.mNormalsWrite);
        EXPECT_EQ(key.mColourMask, PipelineKey{}.mColourMask);
    }

    TEST(PipelineKey, reads_the_two_sided_and_depth_state)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        state->setAttribute(new osg::Depth(osg::Depth::LESS, 0, 1, false));
        const PipelineKey key = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_EQ(key.mCullMode, static_cast<std::uint32_t>(VK_CULL_MODE_NONE));
        EXPECT_FALSE(key.mDepthWrite);
        EXPECT_EQ(key.mDepthCompare, VK_COMPARE_OP_GREATER);
    }

    TEST(PipelineKey, maps_all_depth_functions)
    {
        constexpr std::array functions{
            std::pair{ osg::Depth::NEVER, VK_COMPARE_OP_NEVER },
            std::pair{ osg::Depth::LESS, VK_COMPARE_OP_GREATER },
            std::pair{ osg::Depth::EQUAL, VK_COMPARE_OP_EQUAL },
            std::pair{ osg::Depth::LEQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL },
            std::pair{ osg::Depth::GREATER, VK_COMPARE_OP_LESS },
            std::pair{ osg::Depth::NOTEQUAL, VK_COMPARE_OP_NOT_EQUAL },
            std::pair{ osg::Depth::GEQUAL, VK_COMPARE_OP_LESS_OR_EQUAL },
            std::pair{ osg::Depth::ALWAYS, VK_COMPARE_OP_ALWAYS },
        };
        for (const auto& [function, expected] : functions)
        {
            const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
            state->setAttribute(new osg::Depth(function));
            EXPECT_EQ(
                pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT).mDepthCompare,
                expected);
        }
    }

    TEST(PipelineKey, inherits_depth_state)
    {
        const osg::ref_ptr<osg::StateSet> parent = new osg::StateSet;
        parent->setAttribute(new osg::Depth(osg::Depth::LESS));
        const osg::ref_ptr<osg::StateSet> child = new osg::StateSet;
        child->setAttribute(new osg::Depth(osg::Depth::GREATER));
        const osg::ref_ptr<osg::StateSet> inherited = new osg::StateSet;
        inherited->merge(*parent);
        inherited->merge(*child);

        const PipelineKey parentKey
            = pipelineKey(*parent, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        const PipelineKey inheritedKey
            = pipelineKey(*inherited, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_NE(parentKey.mDepthCompare, inheritedKey.mDepthCompare);
        EXPECT_FALSE(parentKey == inheritedKey);
    }

    TEST(PipelineKey, maps_depth_ranges)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        EXPECT_FLOAT_EQ(depthRange(*state).mMin, 0.f);
        EXPECT_FLOAT_EQ(depthRange(*state).mMax, 1.f);

        state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.2, 0.7));
        EXPECT_FLOAT_EQ(depthRange(*state).mMin, 0.3f);
        EXPECT_FLOAT_EQ(depthRange(*state).mMax, 0.8f);

        state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 2.0, -1.0));
        EXPECT_FLOAT_EQ(depthRange(*state).mMin, 1.f);
        EXPECT_FLOAT_EQ(depthRange(*state).mMax, 0.f);
    }

    TEST(PipelineKey, preserves_depth_modes)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
        state->setAttribute(new osg::Depth(osg::Depth::NEVER, 0, 1, false));
        const PipelineKey disabled
            = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_FALSE(disabled.mDepthTest);
        EXPECT_FALSE(disabled.mDepthWrite);
        EXPECT_EQ(disabled.mDepthCompare, VK_COMPARE_OP_NEVER);

        state->setMode(GL_DEPTH_TEST, osg::StateAttribute::ON);
        const PipelineKey colourOnly
            = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED);
        EXPECT_FALSE(colourOnly.mDepthTest);
        EXPECT_FALSE(colourOnly.mDepthWrite);
    }

    TEST(PipelineKey, excludes_depth_range)
    {
        const osg::ref_ptr<osg::StateSet> first = new osg::StateSet;
        first->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.2, 0.7));
        const osg::ref_ptr<osg::StateSet> second = new osg::StateSet;
        second->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.1, 0.9));
        const PipelineKey firstKey
            = pipelineKey(*first, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        const PipelineKey secondKey
            = pipelineKey(*second, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_EQ(firstKey, secondKey);
        EXPECT_EQ(PipelineKeyHash{}(firstKey), PipelineKeyHash{}(secondKey));
    }

    TEST(PipelineKey, separates_states_that_differ)
    {
        const osg::ref_ptr<osg::StateSet> blended = new osg::StateSet;
        blended->setMode(GL_BLEND, osg::StateAttribute::ON);
        const PipelineKey opaque = opaqueKey();
        const PipelineKey transparent
            = pipelineKey(*blended, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_FALSE(opaque == transparent);

        const std::unordered_set<PipelineKey, PipelineKeyHash> keys{ opaque, transparent, opaqueKey() };
        EXPECT_EQ(keys.size(), 2u);
        EXPECT_EQ(PipelineKeyHash{}(opaque), PipelineKeyHash{}(opaqueKey()));

        const osg::ref_ptr<osg::StateSet> lessState = new osg::StateSet;
        lessState->setAttribute(new osg::Depth(osg::Depth::LESS));
        const PipelineKey less
            = pipelineKey(*lessState, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_FALSE(opaque == less);
        EXPECT_NE(PipelineKeyHash{}(opaque), PipelineKeyHash{}(less));
    }

    TEST(PipelineKey, separates_front_faces)
    {
        const PipelineKey counterClockwise;
        PipelineKey clockwise;
        clockwise.mClockwise = true;
        EXPECT_FALSE(counterClockwise == clockwise);
        EXPECT_NE(PipelineKeyHash{}(counterClockwise), PipelineKeyHash{}(clockwise));
    }

    TEST(PipelineKey, separates_the_twins_of_two_programs)
    {
        Shader::SpirvProgram other = makeProgram();
        other.mFragmentHash = 0x3333;
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        const PipelineKey second = pipelineKey(*state, other, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_FALSE(opaqueKey() == second);
        EXPECT_NE(PipelineKeyHash{}(opaqueKey()), PipelineKeyHash{}(second));
    }

    TEST(PipelineKey, reverses_the_polygon_offset_with_the_depth)
    {
        // Decals pull toward the camera in forward depth.
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_POLYGON_OFFSET_FILL, osg::StateAttribute::ON);
        state->setAttribute(new osg::PolygonOffset(-0.65f, -1.f));
        const PipelineKey key = pipelineKey(*state, makeProgram(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT);
        EXPECT_TRUE(key.mOffset);
        EXPECT_FLOAT_EQ(key.mOffsetFactor, 0.65f);
        EXPECT_FLOAT_EQ(key.mOffsetUnits, 1.f);
        const PipelineKey prepass = prepassKey(*state, makeProgram(), VK_FORMAT_D32_SFLOAT);
        EXPECT_FLOAT_EQ(prepass.mOffsetFactor, 0.65f);
        EXPECT_FLOAT_EQ(prepass.mOffsetUnits, 1.f);

        // Casting keeps its own forward offsets.
        ShadowCasting casting;
        casting.mOffsetFactor = 1.1f;
        casting.mOffsetUnits = 4.f;
        casting.mClamp = false;
        const PipelineKey cast = castingKey(*state, makeProgram(), VK_FORMAT_D32_SFLOAT, casting);
        EXPECT_FLOAT_EQ(cast.mOffsetFactor, 1.1f);
        EXPECT_FLOAT_EQ(cast.mOffsetUnits, 4.f);
        // A clamped map's projection carries the constant.
        casting.mClamp = true;
        const PipelineKey clamped = castingKey(*state, makeProgram(), VK_FORMAT_D32_SFLOAT, casting);
        EXPECT_FLOAT_EQ(clamped.mOffsetFactor, 1.1f);
        EXPECT_FLOAT_EQ(clamped.mOffsetUnits, 0.f);
        EXPECT_DOUBLE_EQ(fixedDepthBias(casting), 4.0 / 16777216.0);
    }

    TEST(PipelineKey, leaves_prepass_coverage_to_the_alpha_shader)
    {
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::ON);
        EXPECT_TRUE(prepassKey(*state, makeProgram(), VK_FORMAT_D32_SFLOAT).mAlphaToCoverage);
        // An alpha-tested prepass writes its own sample mask.
        Shader::SpirvProgram alpha = makeProgram();
        alpha.mDefines["depthAlpha"] = "1";
        alpha.mDefines["alphaToCoverage"] = "1";
        EXPECT_FALSE(prepassKey(*state, alpha, VK_FORMAT_D32_SFLOAT).mAlphaToCoverage);
    }

    TEST(LibraryKey, shares_the_fragment_part_across_other_state)
    {
        const Shader::SpirvProgram program = makeProgram();
        const PipelineKey base = opaqueKey();
        PipelineKey other = base;
        other.mCullMode = VK_CULL_MODE_NONE;
        other.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        other.mNormalsFormat = VK_FORMAT_R8G8B8A8_UNORM;
        Shader::SpirvProgram twin = program;
        twin.mVertexHash = 0x4444;
        EXPECT_EQ(libraryKey(LibraryPart::Fragment, base, program), libraryKey(LibraryPart::Fragment, other, twin));
        EXPECT_FALSE(libraryKey(LibraryPart::Vertex, base, program) == libraryKey(LibraryPart::Vertex, other, twin));
        EXPECT_FALSE(libraryKey(LibraryPart::Output, base, program) == libraryKey(LibraryPart::Output, other, twin));
    }

    // NVIDIA compiles a fragment stage again per these.
    TEST(LibraryKey, separates_what_compiles_a_fragment_again)
    {
        const Shader::SpirvProgram program = makeProgram();
        const PipelineKey base = opaqueKey();
        const PipelineKey fragment = libraryKey(LibraryPart::Fragment, base, program);
        PipelineKey samples = base;
        samples.mSamples = VK_SAMPLE_COUNT_4_BIT;
        PipelineKey blended = base;
        blended.mBlend = true;
        PipelineKey sheet = blended;
        sheet.mDepthWrite = false;
        PipelineKey colour = base;
        colour.mColourFormat = VK_FORMAT_B8G8R8A8_UNORM;
        PipelineKey holes = base;
        holes.mFadeHoles = true;
        PipelineKey store = base;
        store.mColourMask = 0;
        for (const PipelineKey& key : { samples, blended, colour, holes, store })
            EXPECT_FALSE(libraryKey(LibraryPart::Fragment, key, program) == fragment);
        EXPECT_FALSE(
            libraryKey(LibraryPart::Fragment, sheet, program) == libraryKey(LibraryPart::Fragment, blended, program));
        Shader::SpirvProgram twin = program;
        twin.mFragmentHash = 0x3333;
        EXPECT_FALSE(libraryKey(LibraryPart::Fragment, base, twin) == fragment);
    }

    /// Appends the words of what a create info points to.
    class StateWords
    {
    public:
        std::vector<std::uint64_t> mWords;

        template <class... T>
        void add(T... values)
        {
            (mWords.push_back(word(values)), ...);
        }

        template <class T, class F>
        void addEach(const T* items, std::uint32_t count, F&& each)
        {
            add(count, items != nullptr);
            for (std::uint32_t index = 0; items != nullptr && index < count; ++index)
                each(items[index]);
        }

    private:
        template <class T>
        static std::uint64_t word(T value)
        {
            if constexpr (std::is_floating_point_v<T>)
                return std::bit_cast<std::uint32_t>(static_cast<float>(value));
            else if constexpr (std::is_pointer_v<T>)
                return Vulkan::objectHandle(value);
            else
                return static_cast<std::uint64_t>(value);
        }
    };

    /// A layout no device made.
    VkPipelineLayout fakeLayout(std::uint64_t value)
    {
        return std::bit_cast<VkPipelineLayout>(value);
    }

    const VkPipelineRenderingCreateInfo* renderingInfo(const void* chain)
    {
        for (auto* item = static_cast<const VkBaseInStructure*>(chain); item != nullptr; item = item->pNext)
            if (item->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
                return reinterpret_cast<const VkPipelineRenderingCreateInfo*>(item);
        return nullptr;
    }

    /// What one library part hands the driver.
    /// @param renderPasses Every part reads the translated render pass.
    std::vector<std::uint64_t> partState(
        LibraryPart part, const PipelineKey& key, const Shader::SpirvProgram& program, bool renderPasses)
    {
        const VkPipelineLayout renderer = fakeLayout(0x40);
        const PipelineInfo described(key, program, key.mLayout != VK_NULL_HANDLE ? key.mLayout : renderer, true,
            libraryParts(part), renderPasses);
        const VkGraphicsPipelineCreateInfo& info = described.info();
        StateWords state;
        state.add(info.layout);
        const VkShaderStageFlagBits stage
            = part == LibraryPart::Fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        for (std::uint32_t index = 0; index < info.stageCount; ++index)
        {
            const VkPipelineShaderStageCreateInfo& entry = info.pStages[index];
            if (part == LibraryPart::Output || entry.stage != stage)
                continue;
            state.add(entry.stage, std::hash<std::string_view>{}(entry.pName));
            for (const std::uint32_t word : described.code(index))
                state.add(word);
            const VkSpecializationInfo* constants = entry.pSpecializationInfo;
            state.add(constants != nullptr);
            if (constants == nullptr)
                continue;
            state.addEach(constants->pMapEntries, constants->mapEntryCount,
                [&](const VkSpecializationMapEntry& item) { state.add(item.constantID, item.offset, item.size); });
            state.addEach(static_cast<const std::uint8_t*>(constants->pData),
                static_cast<std::uint32_t>(constants->dataSize), [&](std::uint8_t byte) { state.add(byte); });
        }

        const auto multisample = [&] {
            const VkPipelineMultisampleStateCreateInfo* value = info.pMultisampleState;
            state.add(value != nullptr);
            if (value != nullptr)
                state.add(value->rasterizationSamples, value->sampleShadingEnable, value->minSampleShading,
                    value->pSampleMask != nullptr, value->alphaToCoverageEnable, value->alphaToOneEnable);
        };
        const VkPipelineRenderingCreateInfo* rendering = renderingInfo(info.pNext);
        state.add(rendering != nullptr);
        if (rendering != nullptr)
            state.add(rendering->viewMask);
        // A render pass holds the formats and the samples.
        if (renderPasses && rendering != nullptr)
        {
            state.addEach(rendering->pColorAttachmentFormats, rendering->colorAttachmentCount,
                [&](VkFormat item) { state.add(item); });
            state.add(rendering->depthAttachmentFormat, rendering->stencilAttachmentFormat);
            const VkPipelineMultisampleStateCreateInfo* samples = info.pMultisampleState;
            state.add(samples != nullptr ? samples->rasterizationSamples : 0);
        }
        switch (part)
        {
            case LibraryPart::Vertex:
            {
                const VkPipelineVertexInputStateCreateInfo* input = info.pVertexInputState;
                state.add(input != nullptr);
                if (input != nullptr)
                {
                    state.addEach(input->pVertexBindingDescriptions, input->vertexBindingDescriptionCount,
                        [&](const VkVertexInputBindingDescription& item) {
                            state.add(item.binding, item.stride, item.inputRate);
                        });
                    state.addEach(input->pVertexAttributeDescriptions, input->vertexAttributeDescriptionCount,
                        [&](const VkVertexInputAttributeDescription& item) {
                            state.add(item.location, item.binding, item.format, item.offset);
                        });
                }
                const VkPipelineInputAssemblyStateCreateInfo* assembly = info.pInputAssemblyState;
                state.add(assembly != nullptr);
                if (assembly != nullptr)
                    state.add(assembly->topology, assembly->primitiveRestartEnable);
                const VkPipelineViewportStateCreateInfo* viewport = info.pViewportState;
                state.add(viewport != nullptr);
                if (viewport != nullptr)
                    state.add(viewport->viewportCount, viewport->scissorCount);
                const VkPipelineRasterizationStateCreateInfo* raster = info.pRasterizationState;
                state.add(raster != nullptr);
                if (raster != nullptr)
                    state.add(raster->depthClampEnable, raster->rasterizerDiscardEnable, raster->polygonMode,
                        raster->cullMode, raster->frontFace, raster->depthBiasEnable, raster->depthBiasConstantFactor,
                        raster->depthBiasClamp, raster->depthBiasSlopeFactor, raster->lineWidth);
                const VkPipelineDynamicStateCreateInfo* dynamic = info.pDynamicState;
                state.add(dynamic != nullptr);
                if (dynamic != nullptr)
                    state.addEach(dynamic->pDynamicStates, dynamic->dynamicStateCount,
                        [&](VkDynamicState item) { state.add(item); });
                break;
            }
            case LibraryPart::Fragment:
            {
                const VkPipelineDepthStencilStateCreateInfo* depth = info.pDepthStencilState;
                state.add(depth != nullptr);
                if (depth != nullptr)
                    for (const VkStencilOpState& face : { depth->front, depth->back })
                        state.add(depth->depthTestEnable, depth->depthWriteEnable, depth->depthCompareOp,
                            depth->depthBoundsTestEnable, depth->stencilTestEnable, face.failOp, face.passOp,
                            face.depthFailOp, face.compareOp, face.compareMask, face.writeMask, face.reference,
                            depth->minDepthBounds, depth->maxDepthBounds);
                multisample();
                break;
            }
            case LibraryPart::Output:
            {
                const VkPipelineColorBlendStateCreateInfo* blend = info.pColorBlendState;
                state.add(blend != nullptr);
                if (blend != nullptr)
                {
                    state.add(blend->logicOpEnable, blend->logicOp);
                    state.addEach(blend->pAttachments, blend->attachmentCount,
                        [&](const VkPipelineColorBlendAttachmentState& item) {
                            state.add(item.blendEnable, item.srcColorBlendFactor, item.dstColorBlendFactor,
                                item.colorBlendOp, item.srcAlphaBlendFactor, item.dstAlphaBlendFactor,
                                item.alphaBlendOp, item.colorWriteMask);
                        });
                }
                multisample();
                if (rendering != nullptr)
                {
                    state.addEach(rendering->pColorAttachmentFormats, rendering->colorAttachmentCount,
                        [&](VkFormat item) { state.add(item); });
                    state.add(rendering->depthAttachmentFormat, rendering->stencilAttachmentFormat);
                }
                break;
            }
        }
        return state.mWords;
    }

    /// The key with one field changed.
    template <std::size_t index>
    PipelineKey changeField(PipelineKey key)
    {
        const auto& view = std::get<index>(key.fields());
        using Field = std::remove_cvref_t<decltype(view)>;
        // The key itself is not const.
        Field& field = const_cast<Field&>(view);
        if constexpr (std::is_same_v<Field, bool>)
            field = !field;
        else if constexpr (std::is_arithmetic_v<Field>)
            field += 1;
        else
            field = field == VK_NULL_HANDLE ? fakeLayout(0x80) : VK_NULL_HANDLE;
        return key;
    }

    template <std::size_t... indices>
    std::vector<PipelineKey> changedKeys(const PipelineKey& key, std::index_sequence<indices...>)
    {
        return { changeField<indices>(key)... };
    }

    // A key missing a read field reuses a wrong part.
    TEST(LibraryKey, separates_every_field_a_part_reads)
    {
        Shader::SpirvProgram program = makeProgram();
        program.mTemplate = "compatibility/objects";
        PipelineKey opaque = opaqueKey();
        opaque.mSamples = VK_SAMPLE_COUNT_4_BIT;
        opaque.mNormalsFormat = VK_FORMAT_R8G8B8A8_UNORM;
        PipelineKey sheet = opaque;
        sheet.mBlend = true;
        sheet.mDepthWrite = false;
        constexpr std::size_t fields = std::tuple_size_v<decltype(PipelineKey{}.fields())>;
        std::array<std::size_t, sLibraryParts> read{};
        for (const bool passes : { false, true })
            for (const PipelineKey& base : { opaque, sheet })
            {
                const std::vector<PipelineKey> changed = changedKeys(base, std::make_index_sequence<fields>());
                for (std::size_t field = 0; field < changed.size(); ++field)
                    for (std::size_t part = 0; part < sLibraryParts; ++part)
                    {
                        const LibraryPart which = static_cast<LibraryPart>(part);
                        if (partState(which, base, program, passes)
                            == partState(which, changed[field], program, passes))
                            continue;
                        ++read[part];
                        EXPECT_FALSE(libraryKey(which, base, program, passes)
                            == libraryKey(which, changed[field], program, passes))
                            << "part " << part << " reads field " << field << " of PipelineKey::fields(), passes "
                            << passes;
                    }
            }
        for (const std::size_t count : read)
            EXPECT_GT(count, 0u);
    }

    TEST(PipelineInfo, describes_optional_slot_output_without_allocating_a_surface)
    {
        const Shader::SpirvProgram program = makeProgram();
        const osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        const auto prepass = prepassKey(*state, program, VK_FORMAT_D32_SFLOAT);
        ASSERT_TRUE(prepass.mSlotOutput);
        auto ordinary = prepass;
        ordinary.mSlotOutput = false;
        EXPECT_FALSE(prepass == ordinary);
        EXPECT_NE(PipelineKeyHash{}(prepass), PipelineKeyHash{}(ordinary));
        for (unsigned int real = 0; real != 3; ++real)
            for (const bool surface : { false, true })
                for (const bool legacy : { false, true })
                {
                    auto key = prepass;
                    key.mColourFormat = real > 0 ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED;
                    key.mNormalsFormat = real > 1 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_UNDEFINED;
                    key.mColourMask = VK_COLOR_COMPONENT_R_BIT;
                    key.mNormalsWrite = false;
                    key.mSlotSurface = surface;
                    key.mSlotWrite = surface;
                    for (const auto part : { LibraryPart::Vertex, LibraryPart::Fragment, LibraryPart::Output })
                    {
                        EXPECT_EQ(libraryKey(part, key, program, legacy).mSlotOutput, legacy);
                    }
                    for (const VkGraphicsPipelineLibraryFlagsEXT parts : { VkGraphicsPipelineLibraryFlagsEXT{ 0 },
                             libraryParts(LibraryPart::Vertex), libraryParts(LibraryPart::Fragment),
                             libraryParts(LibraryPart::Output) })
                    {
                        const PipelineInfo pipeline(key, program, fakeLayout(0x40), true, parts, legacy);
                        const auto& info = pipeline.info();
                        const auto* rendering = renderingInfo(info.pNext);
                        ASSERT_NE(rendering, nullptr);
                        const auto count = surface || legacy ? 3u : real;
                        EXPECT_EQ(rendering->colorAttachmentCount, count);
                        EXPECT_EQ(rendering->depthAttachmentFormat, VK_FORMAT_D32_SFLOAT);
                        if (real > 0)
                        {
                            EXPECT_EQ(rendering->pColorAttachmentFormats[0], key.mColourFormat);
                        }
                        if (real > 1)
                        {
                            EXPECT_EQ(rendering->pColorAttachmentFormats[1], key.mNormalsFormat);
                        }
                        if (count == 3)
                        {
                            EXPECT_EQ(rendering->pColorAttachmentFormats[2],
                                surface ? sSlotSurfaceFormat : VK_FORMAT_UNDEFINED);
                        }
                        if (const auto* blend = info.pColorBlendState)
                        {
                            EXPECT_EQ(blend->attachmentCount, count);
                            if (real > 0)
                            {
                                EXPECT_EQ(blend->pAttachments[0].colorWriteMask, VK_COLOR_COMPONENT_R_BIT);
                            }
                            if (real > 1)
                            {
                                EXPECT_EQ(blend->pAttachments[1].colorWriteMask, 0u);
                            }
                            if (count == 3)
                            {
                                EXPECT_EQ(blend->pAttachments[2].colorWriteMask,
                                    surface ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT : 0u);
                            }
                        }
                    }
                }
        // Unrelated legacy pipeline interfaces are not padded.
        const PipelineInfo unmarked(ordinary, program, fakeLayout(0x40), true, 0, true);
        EXPECT_EQ(renderingInfo(unmarked.info().pNext)->colorAttachmentCount, 0u);
    }

    TEST(PipelineInfo, specializesVertexSkinning)
    {
        Shader::SpirvCompiler compiler;
        const auto compiled = compiler.compile(Shader::SpirvStage::Vertex, Shader::SpirvTarget::Vulkan13,
            "#version 450\nlayout(constant_id=0) const bool skinning=true;\n"
            "void main() { gl_Position=vec4(float(skinning)); }\n",
            "vertex skinning");
        ASSERT_TRUE(compiled);
        Shader::SpirvProgram program = makeProgram();
        program.mVertex = compiled->mCode;
        PipelineKey dynamic = opaqueKey();
        PipelineKey fixed = dynamic;
        fixed.mSkinning = false;
        EXPECT_NE(libraryKey(LibraryPart::Vertex, dynamic, program), libraryKey(LibraryPart::Vertex, fixed, program));
        EXPECT_EQ(
            libraryKey(LibraryPart::Fragment, dynamic, program), libraryKey(LibraryPart::Fragment, fixed, program));
        for (const PipelineKey& key : { dynamic, fixed })
        {
            const PipelineInfo pipeline(key, program, fakeLayout(0x40), true, libraryParts(LibraryPart::Vertex));
            const VkGraphicsPipelineCreateInfo& info = pipeline.info();
            ASSERT_EQ(info.stageCount, 1u);
            ASSERT_EQ(info.pStages[0].stage, VK_SHADER_STAGE_VERTEX_BIT);
            const VkSpecializationInfo* constants = info.pStages[0].pSpecializationInfo;
            ASSERT_NE(constants, nullptr);
            ASSERT_EQ(constants->mapEntryCount, 1u);
            EXPECT_EQ(constants->pMapEntries[0].constantID, 0u);
            ASSERT_EQ(constants->dataSize, sizeof(VkBool32));
            EXPECT_EQ(*static_cast<const VkBool32*>(constants->pData), key.mSkinning ? VK_TRUE : VK_FALSE);
        }
    }

    TEST(PipelineInfo, specializes_vertex_corners)
    {
        Shader::SpirvCompiler compiler;
        const auto both = compiler.compile(Shader::SpirvStage::Vertex, Shader::SpirvTarget::Vulkan13,
            "#version 450\nlayout(constant_id=0) const bool skinning=true;\n"
            "layout(constant_id=5) const bool corners=false;\n"
            "void main() { gl_Position=vec4(float(skinning), float(corners), 0.0, 1.0); }\n",
            "vertex corners");
        const auto plain = compiler.compile(Shader::SpirvStage::Vertex, Shader::SpirvTarget::Vulkan13,
            "#version 450\nlayout(constant_id=0) const bool skinning=true;\n"
            "void main() { gl_Position=vec4(float(skinning)); }\n",
            "vertex plain");
        ASSERT_TRUE(both);
        ASSERT_TRUE(plain);
        Shader::SpirvProgram program = makeProgram();
        program.mVertex = both->mCode;
        Shader::SpirvProgram other = makeProgram();
        other.mVertex = plain->mCode;
        PipelineKey object = opaqueKey();
        PipelineKey effect = object;
        effect.mParticleCorners = true;
        // Only a vertex stage reading the constant splits its part.
        EXPECT_NE(libraryKey(LibraryPart::Vertex, object, program), libraryKey(LibraryPart::Vertex, effect, program));
        EXPECT_EQ(libraryKey(LibraryPart::Vertex, object, other), libraryKey(LibraryPart::Vertex, effect, other));
        for (const PipelineKey& key : { object, effect })
        {
            const PipelineInfo pipeline(key, program, fakeLayout(0x40), true, libraryParts(LibraryPart::Vertex));
            const VkSpecializationInfo* constants = pipeline.info().pStages[0].pSpecializationInfo;
            ASSERT_NE(constants, nullptr);
            ASSERT_EQ(constants->mapEntryCount, 2u);
            EXPECT_EQ(constants->pMapEntries[0].constantID, 0u);
            EXPECT_EQ(constants->pMapEntries[1].constantID, sParticleCornersConstant);
            ASSERT_EQ(constants->dataSize, 2 * sizeof(VkBool32));
            const auto* values = static_cast<const VkBool32*>(constants->pData);
            EXPECT_EQ(
                values[constants->pMapEntries[1].offset / sizeof(VkBool32)], key.mParticleCorners ? VK_TRUE : VK_FALSE);
        }
    }

    // The output part gives a link its samples.
    TEST(LibraryKey, shares_the_fragment_part_across_samples)
    {
        Shader::SpirvCompiler compiler;
        const auto program = [&](std::string_view colour) {
            const auto compiled = compiler.compile(Shader::SpirvStage::Fragment, Shader::SpirvTarget::Vulkan14,
                "#version 450\nlayout(location=0) out vec4 colour;\nvoid main() { colour = vec4(" + std::string(colour)
                    + "); }\n",
                "fragment samples");
            Shader::SpirvProgram result = makeProgram();
            if (compiled)
                result.mFragment = compiled->mCode;
            return result;
        };
        const Shader::SpirvProgram plain = program("1.0");
        const Shader::SpirvProgram sampled = program("float(gl_SampleID)");
        ASSERT_FALSE(plain.mFragment.empty());
        ASSERT_FALSE(sampled.mFragment.empty());
        const PipelineKey single = opaqueKey();
        PipelineKey multiple = single;
        multiple.mSamples = VK_SAMPLE_COUNT_4_BIT;
        multiple.mAlphaToCoverage = true;
        const auto fragment = [](const PipelineKey& key, const Shader::SpirvProgram& code, bool passes) {
            return libraryKey(LibraryPart::Fragment, key, code, passes);
        };
        EXPECT_EQ(fragment(single, plain, false), fragment(multiple, plain, false));
        EXPECT_FALSE(fragment(single, sampled, false) == fragment(multiple, sampled, false));
        EXPECT_FALSE(fragment(single, plain, true) == fragment(multiple, plain, true));
        const auto parts = libraryParts(LibraryPart::Fragment);
        EXPECT_EQ(PipelineInfo(multiple, plain, fakeLayout(0x40), true, parts).info().pMultisampleState, nullptr);
        EXPECT_NE(PipelineInfo(multiple, sampled, fakeLayout(0x40), true, parts).info().pMultisampleState, nullptr);
        EXPECT_NE(PipelineInfo(multiple, plain, fakeLayout(0x40), true, parts, true).info().pMultisampleState, nullptr);
        for (const bool passes : { false, true })
            for (const Shader::SpirvProgram* code : { &plain, &sampled })
                EXPECT_EQ(partState(LibraryPart::Fragment, single, *code, passes)
                        == partState(LibraryPart::Fragment, multiple, *code, passes),
                    fragment(single, *code, passes) == fragment(multiple, *code, passes));
    }

    // A driver may read library stage code at link time.
    TEST(PipelineInfo, passes_library_stage_code_inline)
    {
        Shader::SpirvProgram program = makeProgram();
        program.mVertex = { 0x07230203, 1, 2 };
        program.mFragment = { 0x07230203, 3, 4, 5 };
        const PipelineKey key = opaqueKey();
        for (const LibraryPart part : { LibraryPart::Vertex, LibraryPart::Fragment })
        {
            const PipelineInfo described(key, program, fakeLayout(0x40), true, libraryParts(part));
            ASSERT_EQ(described.info().stageCount, 1u);
            const VkPipelineShaderStageCreateInfo& stage = described.info().pStages[0];
            const std::vector<std::uint32_t>& code = part == LibraryPart::Vertex ? program.mVertex : program.mFragment;
            EXPECT_EQ(stage.module, VK_NULL_HANDLE);
            const auto* chained = static_cast<const VkShaderModuleCreateInfo*>(stage.pNext);
            ASSERT_NE(chained, nullptr) << "part " << static_cast<int>(part);
            EXPECT_EQ(chained->sType, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            EXPECT_EQ(chained->codeSize, code.size() * sizeof(std::uint32_t));
            EXPECT_EQ(chained->pCode, code.data());
        }
        const PipelineInfo whole(key, program, fakeLayout(0x40), true);
        ASSERT_EQ(whole.info().stageCount, 2u);
        for (std::uint32_t index = 0; index < whole.info().stageCount; ++index)
            EXPECT_EQ(whole.info().pStages[index].pNext, nullptr);
    }

    TEST(PipelineInfo, keeps_declared_specialization_values)
    {
        Shader::SpirvCompiler compiler;
        for (const Shader::SpirvTarget target : { Shader::SpirvTarget::Vulkan14, Shader::SpirvTarget::Vulkan12 })
        {
            const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, target, R"(#version 450
layout(constant_id = 0) const bool blended = false;
layout(constant_id = 2) const int samples = 1;
layout(constant_id = 4) const bool slots = true;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(float(blended), float(samples), float(slots), 1.0); }
)",
                "specialization");
            ASSERT_TRUE(fragment);
            Shader::SpirvProgram program = makeProgram();
            program.mFragment = fragment->mCode;
            program.mTarget = target;
            PipelineKey key = opaqueKey();
            key.mBlend = true;
            key.mSamples = VK_SAMPLE_COUNT_4_BIT;
            key.mLocalSlots = false;
            const PipelineInfo info(key, program, fakeLayout(0x40), true);
            const VkSpecializationInfo* constants = info.info().pStages[1].pSpecializationInfo;
            ASSERT_NE(constants, nullptr);
            ASSERT_EQ(constants->mapEntryCount, 3u);
            ASSERT_EQ(constants->dataSize, 3 * sizeof(std::uint32_t));
            const std::array<std::uint32_t, 3> ids{ 0, 2, 4 };
            const std::array<std::uint32_t, 3> values{ VK_TRUE, VK_SAMPLE_COUNT_4_BIT, VK_FALSE };
            for (std::size_t index = 0; index < ids.size(); ++index)
            {
                const VkSpecializationMapEntry& entry = constants->pMapEntries[index];
                EXPECT_EQ(entry.constantID, ids[index]);
                EXPECT_EQ(entry.offset, index * sizeof(std::uint32_t));
                EXPECT_EQ(entry.size, sizeof(std::uint32_t));
                EXPECT_EQ(static_cast<const std::uint32_t*>(constants->pData)[index], values[index]);
            }
            const PipelineKey base = libraryKey(LibraryPart::Fragment, key, program);
            key.mFadeHoles = true;
            EXPECT_EQ(libraryKey(LibraryPart::Fragment, key, program), base);
            key.mLocalSlots = true;
            EXPECT_FALSE(libraryKey(LibraryPart::Fragment, key, program) == base);
        }
    }

    TEST(PipelineInfo, specializes_slot_reads)
    {
        Shader::SpirvCompiler compiler;
        const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, Shader::SpirvTarget::Vulkan14,
            R"(#version 450
layout(constant_id = 4) const bool slots = true;
layout(constant_id = 6) const bool reads = false;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(float(slots), float(reads), 0.0, 1.0); }
)",
            "slot reads");
        ASSERT_TRUE(fragment);
        Shader::SpirvProgram program = makeProgram();
        program.mFragment = fragment->mCode;
        PipelineKey key = opaqueKey();
        key.mSlotRead = true;
        const PipelineInfo info(key, program, fakeLayout(0x40), true);
        const VkSpecializationInfo* constants = info.info().pStages[1].pSpecializationInfo;
        ASSERT_NE(constants, nullptr);
        ASSERT_EQ(constants->mapEntryCount, 2u);
        EXPECT_EQ(constants->pMapEntries[1].constantID, 6u);
        EXPECT_EQ(static_cast<const std::uint32_t*>(constants->pData)[1], VK_TRUE);
        // The read variant compiles apart from in-shader slots.
        const PipelineKey reading = libraryKey(LibraryPart::Fragment, key, program);
        key.mSlotRead = false;
        EXPECT_FALSE(libraryKey(LibraryPart::Fragment, key, program) == reading);
    }

    TEST(PipelineInfo, specializes_world_tests)
    {
        Shader::SpirvCompiler compiler;
        const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, Shader::SpirvTarget::Vulkan14,
            R"(#version 450
layout(constant_id = 4) const bool slots = true;
layout(constant_id = 10) const bool world = true;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(float(slots), float(world), 0.0, 1.0); }
)",
            "world tests");
        ASSERT_TRUE(fragment);
        Shader::SpirvProgram program = makeProgram();
        program.mFragment = fragment->mCode;
        PipelineKey key = opaqueKey();
        key.mBlend = true;
        key.mLocalWorld = false;
        const PipelineInfo info(key, program, fakeLayout(0x40), true);
        const VkSpecializationInfo* constants = info.info().pStages[1].pSpecializationInfo;
        ASSERT_NE(constants, nullptr);
        ASSERT_EQ(constants->mapEntryCount, 2u);
        EXPECT_EQ(constants->pMapEntries[1].constantID, 10u);
        EXPECT_EQ(static_cast<const std::uint32_t*>(constants->pData)[1], VK_FALSE);
        // The world-free variant compiles apart.
        const PipelineKey free = libraryKey(LibraryPart::Fragment, key, program);
        key.mLocalWorld = true;
        EXPECT_FALSE(libraryKey(LibraryPart::Fragment, key, program) == free);
        EXPECT_EQ(libraryKey(LibraryPart::Vertex, key, program).mLocalWorld, true);
    }

    TEST(LibraryKey, shares_the_fragment_part_across_blend_factors)
    {
        Shader::SpirvCompiler compiler;
        const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, Shader::SpirvTarget::Vulkan12,
            R"(#version 450
layout(constant_id = 0) const bool blended = false;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(float(blended)); }
)",
            "blend factors");
        ASSERT_TRUE(fragment);
        Shader::SpirvProgram program = makeProgram();
        program.mFragment = fragment->mCode;
        PipelineKey key = opaqueKey();
        key.mBlend = true;
        key.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        const PipelineKey alpha = libraryKey(LibraryPart::Fragment, key, program);
        // Additive and multiplied draws compile the same stage.
        key.mDestinationFactor = VK_BLEND_FACTOR_ONE;
        EXPECT_EQ(libraryKey(LibraryPart::Fragment, key, program), alpha);
        key.mSourceFactor = VK_BLEND_FACTOR_DST_COLOR;
        key.mDestinationFactor = VK_BLEND_FACTOR_ZERO;
        EXPECT_EQ(libraryKey(LibraryPart::Fragment, key, program), alpha);
        key.mBlend = false;
        EXPECT_FALSE(libraryKey(LibraryPart::Fragment, key, program) == alpha);
    }

    TEST(PipelineInfo, guards_clear_colour)
    {
        Shader::SpirvCompiler compiler;
        for (const Shader::SpirvTarget target : { Shader::SpirvTarget::Vulkan14, Shader::SpirvTarget::Vulkan12 })
        {
            const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, target, R"(#version 450
layout(constant_id = 8) const bool dormant = false;
layout(constant_id = 9) const bool clearColour = false;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(float(dormant), float(clearColour), 0.0, 1.0); }
)",
                "clear colour");
            ASSERT_TRUE(fragment);
            Shader::SpirvProgram program = makeProgram();
            program.mFragment = fragment->mCode;
            program.mTarget = target;
            std::vector<std::pair<PipelineKey, bool>> cases;
            for (const auto& [blend, source, destination, op, clear] :
                { std::tuple{
                      true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, true },
                    std::tuple{ true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, true },
                    std::tuple{
                        true, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, false },
                    std::tuple{ true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_OP_ADD, false },
                    std::tuple{ false, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, false },
                    std::tuple{ true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MIN, false } })
            {
                PipelineKey key = opaqueKey();
                key.mBlend = blend;
                key.mSourceFactor = source;
                key.mDestinationFactor = destination;
                key.mBlendOp = op;
                const PipelineInfo info(key, program, fakeLayout(0x40), true);
                const VkSpecializationInfo* constants = info.info().pStages[1].pSpecializationInfo;
                ASSERT_NE(constants, nullptr);
                ASSERT_EQ(constants->mapEntryCount, 1u);
                EXPECT_EQ(constants->pMapEntries[0].constantID, 9u);
                EXPECT_EQ(static_cast<const std::uint32_t*>(constants->pData)[0], clear ? VK_TRUE : VK_FALSE);
                cases.emplace_back(key, clear);
            }
            for (const auto& [left, leftClear] : cases)
                for (const auto& [right, rightClear] : cases)
                    for (const bool passes : { false, true })
                    {
                        EXPECT_EQ(libraryKey(LibraryPart::Fragment, left, program, passes)
                                == libraryKey(LibraryPart::Fragment, right, program, passes),
                            leftClear == rightClear);
                        EXPECT_EQ(partState(LibraryPart::Fragment, left, program, passes)
                                == partState(LibraryPart::Fragment, right, program, passes),
                            leftClear == rightClear);
                    }
        }
    }

    TEST(PipelineInfo, omits_unused_specialization_values)
    {
        Shader::SpirvCompiler compiler;
        const auto fragment = compiler.compile(Shader::SpirvStage::Fragment, Shader::SpirvTarget::Vulkan14,
            R"(#version 450
layout(constant_id = 0) const bool blended = false;
layout(location = 0) out vec4 colour;
void main() { colour = vec4(1.0); }
)",
            "unspecialized");
        ASSERT_TRUE(fragment);
        Shader::SpirvProgram program = makeProgram();
        program.mFragment = fragment->mCode;
        PipelineKey key = opaqueKey();
        const PipelineInfo info(key, program, fakeLayout(0x40), true);
        EXPECT_EQ(info.info().pStages[1].pSpecializationInfo, nullptr);
        const PipelineKey base = libraryKey(LibraryPart::Fragment, key, program);
        key.mBlend = true;
        key.mFadeHoles = true;
        key.mLocalSlots = false;
        EXPECT_EQ(libraryKey(LibraryPart::Fragment, key, program), base);
    }

    TEST(PipelineWorkers, leave_the_game_its_threads)
    {
        constexpr std::uint64_t gibibyte = std::uint64_t{ 1 } << 30;
        EXPECT_EQ(compileWorkers(16, 6, 64 * gibibyte), 10u);
        EXPECT_EQ(compileWorkers(4, 6, 8 * gibibyte), 1u);
        EXPECT_EQ(compileWorkers(128, 3, 0), 16u);
    }

    TEST(PipelineWorkers, keep_compiles_within_memory)
    {
        constexpr std::uint64_t gibibyte = std::uint64_t{ 1 } << 30;
        EXPECT_EQ(compileWorkers(64, 6, 4 * gibibyte), 4u);
        EXPECT_EQ(compileWorkers(64, 6, gibibyte / 2), 1u);
    }

    CompileProgress progress(std::size_t queued, std::size_t built)
    {
        CompileProgress result;
        result.mQueued = queued;
        result.mBuilt = built;
        return result;
    }

    /// A round whose view lacks every pending build.
    DiscoveryRounds::Verdict next(DiscoveryRounds& rounds, std::size_t queued, std::size_t built)
    {
        return rounds.next(progress(queued, built), queued - built);
    }

    TEST(DiscoveryRounds, keep_the_scene_hidden_until_two_rounds_find_nothing)
    {
        DiscoveryRounds rounds(progress(0, 0));
        for (const std::size_t queued : { 58u, 66u, 67u, 67u })
        {
            const DiscoveryRounds::Verdict verdict = next(rounds, queued, queued);
            EXPECT_FALSE(verdict.mWait);
            EXPECT_FALSE(verdict.mLast);
        }
        const DiscoveryRounds::Verdict last = next(rounds, 67, 67);
        EXPECT_EQ(last.mQueued, 0u);
        EXPECT_FALSE(last.mWait);
        EXPECT_TRUE(last.mLast);
        EXPECT_EQ(rounds.rounds(), 5);
    }

    TEST(DiscoveryRounds, wait_only_when_a_round_finds_nothing_new)
    {
        DiscoveryRounds rounds(progress(0, 0));
        EXPECT_FALSE(next(rounds, 58, 5).mWait);
        EXPECT_FALSE(next(rounds, 66, 12).mWait);
        EXPECT_EQ(next(rounds, 67, 20).mQueued, 1u);
        const DiscoveryRounds::Verdict wait = next(rounds, 67, 30);
        EXPECT_TRUE(wait.mWait);
        EXPECT_FALSE(wait.mLast);
        // A wait restarts the count of empty rounds.
        EXPECT_FALSE(next(rounds, 67, 67).mLast);
        const DiscoveryRounds::Verdict last = next(rounds, 67, 67);
        EXPECT_FALSE(last.mWait);
        EXPECT_TRUE(last.mLast);
        EXPECT_EQ(rounds.start().mQueued, 0u);
    }

    TEST(DiscoveryRounds, wait_for_the_builds_of_the_last_round)
    {
        DiscoveryRounds rounds(progress(10, 10));
        for (std::size_t round = 1; round < 8; ++round)
        {
            const DiscoveryRounds::Verdict verdict = next(rounds, 10 + round, 10);
            EXPECT_FALSE(verdict.mWait);
            EXPECT_FALSE(verdict.mLast);
        }
        const DiscoveryRounds::Verdict last = next(rounds, 18, 10);
        EXPECT_TRUE(last.mWait);
        EXPECT_TRUE(last.mLast);
    }

    TEST(DiscoveryRounds, wait_for_the_view_not_for_builds_elsewhere)
    {
        DiscoveryRounds rounds(progress(0, 0));
        EXPECT_FALSE(rounds.next(progress(60, 10), 0).mWait);
        EXPECT_TRUE(rounds.next(progress(60, 10), 3).mWait);
    }

    TEST(CompileBar, holds_its_share_when_more_builds_join)
    {
        const CompileProgress since = progress(0, 0);
        CompileBar bar;
        EXPECT_EQ(bar.step(progress(10, 0), since), 0u);
        const std::size_t half = bar.step(progress(10, 5), since);
        EXPECT_EQ(half, CompileBar::sRange / 2);
        // A later round queues ten more; the bar holds.
        EXPECT_EQ(bar.step(progress(20, 6), since), half);
        EXPECT_GT(bar.step(progress(20, 15), since), half);
        EXPECT_EQ(bar.step(progress(20, 20), since), CompileBar::sRange);
    }

    TEST(DiscoveryBar, fills_only_when_every_unit_is_built)
    {
        DiscoveryBar bar(progress(0, 0));
        bar.take(2, 4);
        EXPECT_EQ(bar.step(progress(10, 0)), 0u);
        EXPECT_EQ(bar.step(progress(10, 5)), CompileBar::sRange / 4);
        EXPECT_EQ(bar.step(progress(10, 10)), CompileBar::sRange / 2);
        bar.settle(progress(10, 10));
        // The next round's builds fill the other half.
        bar.take(4, 4);
        EXPECT_EQ(bar.step(progress(30, 10)), CompileBar::sRange / 2);
        EXPECT_EQ(bar.step(progress(30, 20)), CompileBar::sRange * 3 / 4);
        EXPECT_EQ(bar.step(progress(30, 30)), CompileBar::sRange);
    }

    TEST(DiscoveryBar, counts_two_halves_per_material)
    {
        // Two materials: first twins of both, then one material's pipelines.
        DiscoveryBar bar(progress(0, 0));
        bar.take(2, 4);
        EXPECT_EQ(bar.step(progress(8, 4)), CompileBar::sRange / 4);
        EXPECT_EQ(bar.step(progress(8, 8)), CompileBar::sRange / 2);
        bar.settle(progress(8, 8));
        bar.take(3, 4);
        EXPECT_EQ(bar.step(progress(12, 10)), CompileBar::sRange * 5 / 8);
        bar.settle(progress(12, 12));
        // The last half's builds belong to the exact phase.
        bar.take(4, 4);
        EXPECT_EQ(bar.step(progress(14, 12)), CompileBar::sRange * 3 / 4);
    }

    TEST(CompileSteps, advance_while_builds_run)
    {
        const CompileProgress since = progress(4, 4);
        CompileProgress now = progress(7, 4);
        now.mRunning = { 0, 0 };
        const std::size_t started = compileSteps(now, since);
        // No build ends for seconds on a cold NVIDIA cache.
        now.mRunning = { 1'000'000, 3'000'000 };
        const std::size_t later = compileSteps(now, since);
        EXPECT_GT(later, started);
        now.mRunning = { 2'000'000, 4'000'000 };
        EXPECT_GT(compileSteps(now, since), later);
    }

    TEST(CompileSteps, fill_a_build_only_when_it_ends)
    {
        const CompileProgress since = progress(0, 0);
        CompileProgress now = progress(2, 0);
        now.mRunning = { 600'000'000, 600'000'000 };
        const std::size_t running = compileSteps(now, since);
        EXPECT_LT(running, 2 * sBuildSteps);
        now = progress(2, 1);
        now.mRunning = { 600'000'000 };
        EXPECT_GE(compileSteps(now, since), running);
        EXPECT_LT(compileSteps(now, since), 2 * sBuildSteps);
        EXPECT_EQ(compileSteps(progress(2, 2), since), 2 * sBuildSteps);
        // More running than pending adds nothing.
        now = progress(2, 0);
        now.mRunning = { 600'000'000, 600'000'000, 600'000'000 };
        EXPECT_LT(compileSteps(now, since), 2 * sBuildSteps);
    }

    TEST(CompileSteps, count_builds_owed_before_and_after_the_screen)
    {
        // Five builds run on from before the screen.
        const CompileProgress since = progress(10, 5);
        EXPECT_EQ(compileCount(progress(12, 11), since), (CompileCount{ 6, 7 }));
        // One queued while the screen shows.
        const CompileCount later = compileCount(progress(13, 12), since);
        EXPECT_EQ(later, (CompileCount{ 7, 8 }));
        EXPECT_LT(compileSteps(progress(13, 12), since), later.mTotal * sBuildSteps);
        EXPECT_EQ(compileCount(progress(13, 13), since), (CompileCount{ 8, 8 }));
        EXPECT_EQ(compileSteps(progress(13, 13), since), 8 * sBuildSteps);
    }

    std::shared_ptr<const Shader::SpirvProgram> guiProgram(Shader::ShaderManager& shaders, Shader::SpirvTarget target)
    {
        auto program = std::make_shared<Shader::SpirvProgram>();
        const Shader::ShaderManager::DefineMap defines{ { "diffuseMapUnit", "0" } };
        const auto stage = [&](const char* name, osg::Shader::Type type, Shader::SpirvStage spirv,
                               std::vector<std::uint32_t>& code) {
            const std::optional<std::string> source = shaders.getUnifiedSource(name, defines, type);
            if (!source.has_value())
                return false;
            const std::optional<std::vector<std::uint32_t>> compiled
                = shaders.compileSpirv(spirv, target, *source, name);
            if (!compiled.has_value())
                return false;
            code = *compiled;
            return true;
        };
        if (!stage("compatibility/gui.vert", osg::Shader::VERTEX, Shader::SpirvStage::Vertex, program->mVertex)
            || !stage(
                "compatibility/gui.frag", osg::Shader::FRAGMENT, Shader::SpirvStage::Fragment, program->mFragment))
            return nullptr;
        program->mTemplate = "gui";
        return program;
    }

    /// Distinct GUI states, one pipeline each.
    std::vector<PipelineKey> guiKeys(std::size_t count)
    {
        constexpr std::array formats{ VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_A2B10G10R10_UNORM_PACK32 };
        constexpr std::array factors{ VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ZERO };
        constexpr std::array culls{ VK_CULL_MODE_NONE, VK_CULL_MODE_BACK_BIT, VK_CULL_MODE_FRONT_BIT };
        std::vector<PipelineKey> keys;
        for (std::size_t index = 0; index < count; ++index)
        {
            PipelineKey key;
            key.mGuiVertex = true;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            key.mBlend = true;
            std::size_t rest = index;
            key.mColourFormat = formats[rest % formats.size()];
            rest /= formats.size();
            key.mSourceFactor = factors[rest % factors.size()];
            rest /= factors.size();
            key.mDestinationFactor = factors[rest % factors.size()];
            rest /= factors.size();
            key.mCullMode = culls[rest % culls.size()];
            keys.push_back(key);
        }
        return keys;
    }

    struct PipelineTableDevice : testing::Test
    {
        MWRender::GpuSceneVkTest::Device& mDevice = MWRender::GpuSceneVkTest::shared();
        std::shared_ptr<const Shader::SpirvProgram> mProgram;

        void SetUp() override
        {
            if (mDevice.mDevice == nullptr)
                GTEST_SKIP() << mDevice.mError;
            mProgram
                = guiProgram(MWRender::GpuSceneVkTest::guiShaders(), MWRender::GpuSceneVkTest::deviceTarget(mDevice));
            ASSERT_NE(mProgram, nullptr);
        }

        void waitDone(const PipelineTable& table) const
        {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (!table.waitDone(std::chrono::milliseconds(100)) && std::chrono::steady_clock::now() < until)
            {
            }
        }
    };

    TEST_F(PipelineTableDevice, rejects_unprepared_game_pipelines)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        const std::vector<PipelineKey> keys = guiKeys(3);
        const VkPipeline ready = table.get(keys[0], mProgram);
        ASSERT_NE(ready, VK_NULL_HANDLE);
        struct Release
        {
            std::promise<void> mSignal;
            bool mDone = false;
            void release()
            {
                if (!std::exchange(mDone, true))
                    mSignal.set_value();
            }
            ~Release() { release(); }
        } release;
        const std::shared_future<void> released = release.mSignal.get_future().share();
        table.post([released] { released.wait(); });
        EXPECT_EQ(table.request(keys[1], mProgram), VK_NULL_HANDLE);
        const CompileProgress before = table.progress();
        const std::size_t blocks = table.blocks();
        const auto builds = mDevice.mCache->stats().mCreated;
        {
            CompileScope gameplay(false);
            EXPECT_EQ(table.get(keys[0], mProgram), ready);
            EXPECT_EQ(table.request(keys[0], mProgram), ready);
            EXPECT_THROW(table.get(keys[1], mProgram), PreparationError);
            EXPECT_THROW(table.request(keys[1], mProgram), PreparationError);
            EXPECT_THROW(table.get(keys[2], mProgram), PreparationError);
            EXPECT_THROW(table.request(keys[2], mProgram), PreparationError);
            EXPECT_THROW(table.post([] {}), PreparationError);
            EXPECT_THROW(buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, keys[2], *mProgram),
                PreparationError);
            EXPECT_EQ(table.progress().mQueued, before.mQueued);
            EXPECT_EQ(table.blocks(), blocks);
            EXPECT_EQ(mDevice.mCache->stats().mCreated, builds);
            release.release();
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(30)));
            EXPECT_NE(table.get(keys[1], mProgram), VK_NULL_HANDLE);
            EXPECT_EQ(table.blocks(), blocks);
        }
        EXPECT_TRUE(CompileScope::allowed());
        EXPECT_NE(table.get(keys[2], mProgram), VK_NULL_HANDLE);
    }

    TEST_F(PipelineTableDevice, workers_build_each_requested_pipeline_once)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4);
        const std::vector<PipelineKey> keys = guiKeys(64);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        do
        {
            for (const PipelineKey& key : keys)
                table.request(key, mProgram);
            std::this_thread::yield();
        } while (table.progress().pending() != 0 && std::chrono::steady_clock::now() < until);
        EXPECT_EQ(table.progress().mQueued, keys.size());
        waitDone(table);
        EXPECT_EQ(table.progress().mBuilt, keys.size());
        const auto saved = table.keys();
        EXPECT_EQ(saved.size(), keys.size());
        for (const PipelineKey& key : keys)
            EXPECT_NE(std::find(saved.begin(), saved.end(), key), saved.end());

        std::unordered_set<VkPipeline> handles;
        for (const PipelineKey& key : keys)
        {
            const VkPipeline pipeline = table.request(key, mProgram);
            EXPECT_NE(pipeline, VK_NULL_HANDLE);
            EXPECT_EQ(table.get(key, mProgram), pipeline);
            handles.insert(pipeline);
        }
        EXPECT_EQ(handles.size(), keys.size());
        EXPECT_EQ(table.size(), keys.size());
        EXPECT_EQ(table.records().size(), keys.size());
        EXPECT_EQ(table.progress().mQueued, keys.size());
    }

    TEST_F(PipelineTableDevice, normalizes_inactive_pipeline_state)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, false);
        PipelineKey base = guiKeys(1).front();
        base.mBlend = false;
        base.mNormalsFormat = VK_FORMAT_UNDEFINED;
        base.mNormalsWrite = true;
        PipelineKey ignored = base;
        ignored.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ignored.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ignored.mBlendOp = VK_BLEND_OP_SUBTRACT;
        ignored.mNormalsWrite = false;

        PipelineKey blended = base;
        blended.mBlend = true;
        PipelineKey otherBlend = blended;
        otherBlend.mSourceFactor = ignored.mSourceFactor;
        PipelineKey normals = base;
        normals.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        PipelineKey otherNormals = normals;
        otherNormals.mNormalsWrite = false;
        const std::array active{ std::pair{ blended, otherBlend }, std::pair{ normals, otherNormals } };

        table.request(base, mProgram);
        table.request(ignored, mProgram);
        for (const auto& [first, second] : active)
        {
            table.request(first, mProgram);
            table.request(second, mProgram);
        }
        waitDone(table);
        EXPECT_EQ(table.progress().mQueued, 5u);
        EXPECT_EQ(table.size(), 5u);
        EXPECT_EQ(table.get(base, mProgram), table.get(ignored, mProgram));
        for (const auto& [first, second] : active)
            EXPECT_NE(table.get(first, mProgram), table.get(second, mProgram));
    }

    TEST_F(PipelineTableDevice, first_use_waits_for_a_queued_build)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        const std::vector<PipelineKey> keys = guiKeys(8);
        for (const PipelineKey& key : keys)
            table.request(key, mProgram);
        // Some are queued, some in hand, some built.
        for (const PipelineKey& key : keys)
            EXPECT_NE(table.get(key, mProgram), VK_NULL_HANDLE);
        waitDone(table);
        EXPECT_EQ(table.progress().mBuilt, keys.size());
        EXPECT_EQ(table.records().size(), keys.size());
    }

    TEST_F(PipelineTableDevice, first_use_jumps_queue)
    {
        std::promise<void> started;
        std::promise<void> release;
        const std::shared_future<void> released = release.get_future().share();
        std::atomic<bool> freed = false;
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        // The only worker stays busy until the first use returns.
        table.post([&started, &freed, released] {
            started.set_value();
            released.wait_for(std::chrono::seconds(5));
            freed = true;
        });
        started.get_future().wait();
        const std::vector<PipelineKey> keys = guiKeys(3);
        for (const PipelineKey& key : keys)
            table.request(key, mProgram);
        const VkPipeline pipeline = table.get(keys.back(), mProgram);
        EXPECT_FALSE(freed) << "the first use waited for the busy worker";
        EXPECT_NE(pipeline, VK_NULL_HANDLE);
        release.set_value();
        waitDone(table);
        EXPECT_EQ(table.progress().pending(), 0u);
        EXPECT_EQ(table.progress().mBuilt, keys.size());
        for (const PipelineKey& key : keys)
            EXPECT_NE(table.get(key, mProgram), VK_NULL_HANDLE);
        EXPECT_EQ(table.get(keys.back(), mProgram), pipeline);
        EXPECT_EQ(table.records().size(), keys.size());
    }

    /// The GUI program with the stage hashes libraries need.
    std::shared_ptr<const Shader::SpirvProgram> hashedProgram(const Shader::SpirvProgram& gui)
    {
        auto program = std::make_shared<Shader::SpirvProgram>(gui);
        program->mVertexHash = 0x5151;
        program->mFragmentHash = 0x5252;
        return program;
    }

    TEST_F(PipelineTableDevice, coalesces_disabled_stencil)
    {
        const auto program = hashedProgram(*mProgram);
        for (const bool libraries : { false, true })
        {
            SCOPED_TRACE(libraries);
            PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, libraries);
            PipelineKey base = guiKeys(1).front();
            base.mDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
            PipelineKey ignored = base;
            ignored.mStencilCompare = VK_COMPARE_OP_EQUAL;
            ignored.mStencilFail = VK_STENCIL_OP_REPLACE;
            ignored.mStencilPass = VK_STENCIL_OP_INCREMENT_AND_CLAMP;
            ignored.mStencilDepthFail = VK_STENCIL_OP_DECREMENT_AND_CLAMP;
            ignored.mStencilMask = 0xffu;
            ignored.mStencilReference = 1;
            constexpr std::array fields{ &PipelineKey::mStencilCompare, &PipelineKey::mStencilFail,
                &PipelineKey::mStencilPass, &PipelineKey::mStencilDepthFail, &PipelineKey::mStencilMask,
                &PipelineKey::mStencilReference };
            std::array<PipelineKey, fields.size() + 1> active;
            active[0] = base;
            active[0].mStencil = true;
            for (std::size_t i = 0; i < fields.size(); ++i)
            {
                active[i + 1] = active[0];
                active[i + 1].*fields[i] = ignored.*fields[i];
            }
            table.request(base, program);
            table.request(ignored, program);
            for (const PipelineKey& key : active)
                table.request(key, program);
            waitDone(table);
            EXPECT_EQ(table.progress().mQueued, active.size() + 1);
            EXPECT_EQ(table.size(), active.size() + 1);
            const auto blocks = table.blocks();
            const CompileScope strict(false);
            EXPECT_EQ(table.get(base, program), table.get(ignored, program));
            std::unordered_set<VkPipeline> handles{ table.get(base, program) };
            for (const PipelineKey& key : active)
                EXPECT_TRUE(handles.insert(table.get(key, program)).second);
            EXPECT_EQ(table.blocks(), blocks);
        }
    }

    TEST_F(PipelineTableDevice, coalesces_unused_constants)
    {
        Shader::SpirvCompiler compiler;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(mDevice.mDevice->physical(), &properties);
        const std::array cases{ std::pair{ "1.0", std::array{ 0, 0, 0, 0 } },
            std::pair{ "float(fade)", std::array{ 0, 1, 0, 1 } }, std::pair{ "float(slots)", std::array{ 0, 0, 1, 1 } },
            std::pair{ "float(fade) + float(slots)", std::array{ 0, 1, 2, 3 } } };
        for (const auto& [expression, groups] : cases)
        {
            SCOPED_TRACE(expression);
            const std::string source = std::string(
                                           "#version 450\nlayout(constant_id=3) const bool fade = false;\n"
                                           "layout(constant_id=4) const bool slots = true;\n"
                                           "layout(location=0) out vec4 colour;\nvoid main() { colour = vec4(")
                + expression + "); }\n";
            const auto compiled = compiler.compile(Shader::SpirvStage::Fragment,
                MWRender::GpuSceneVkTest::deviceTarget(mDevice), source, "pipeline constants");
            ASSERT_TRUE(compiled);
            auto program = std::make_shared<Shader::SpirvProgram>(*hashedProgram(*mProgram));
            program->mFragment = compiled->mCode;
            program->mFragmentConstants = Shader::spirvSpecializations(program->mFragment);
            for (const bool libraries : { false, true })
            {
                SCOPED_TRACE(libraries);
                PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, libraries);
                std::vector<std::array<PipelineKey, 4>> batches;
                for (const auto samples :
                    { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT })
                {
                    if ((properties.limits.framebufferColorSampleCounts & samples) == 0)
                        continue;
                    auto& keys = batches.emplace_back();
                    for (std::size_t i = 0; i < keys.size(); ++i)
                    {
                        keys[i] = guiKeys(1).front();
                        keys[i].mSamples = samples;
                        keys[i].mFadeHoles = (i & 1) != 0;
                        keys[i].mLocalSlots = (i & 2) != 0;
                        table.request(keys[i], program);
                    }
                }
                waitDone(table);
                const std::size_t expected = batches.size() * (groups.back() + 1);
                EXPECT_EQ(table.progress().mQueued, expected);
                EXPECT_EQ(table.size(), expected);
                const auto blocks = table.blocks();
                const CompileScope strict(false);
                std::unordered_set<VkPipeline> handles;
                for (const auto& keys : batches)
                    for (std::size_t i = 0; i < keys.size(); ++i)
                    {
                        const VkPipeline pipeline = table.get(keys[i], program);
                        handles.insert(pipeline);
                        for (std::size_t j = 0; j < i; ++j)
                            EXPECT_EQ(pipeline == table.get(keys[j], program), groups[i] == groups[j]);
                    }
                EXPECT_EQ(handles.size(), expected);
                EXPECT_EQ(table.blocks(), blocks);
            }
        }
    }

    TEST_F(PipelineTableDevice, specializes_blend_slots)
    {
        Shader::SpirvCompiler compiler;
        const auto compiled = compiler.compile(Shader::SpirvStage::Fragment,
            MWRender::GpuSceneVkTest::deviceTarget(mDevice), R"(#version 450
layout(constant_id=3) const bool fade = false;
layout(constant_id=4) const bool slots = true;
layout(location=0) out vec4 colour;
void main() { colour = vec4(float(fade), float(slots), 0.0, 1.0); }
)",
            "blended slots");
        ASSERT_TRUE(compiled);
        for (const std::string exclusion : { "", "opaque", "depth", "no constant", "other template", "gpuInstanced",
                 "waterSide", "orderIndependent", "layerFront", "layerDepth", "particle", "depthAlpha", "fadeBlend",
                 "fadeCover", "ditherFade", "layerDemote" })
        {
            SCOPED_TRACE(exclusion);
            const bool shared = exclusion == "opaque" || exclusion == "depth" || exclusion == "no constant";
            auto program = std::make_shared<Shader::SpirvProgram>(*hashedProgram(*mProgram));
            program->mFragment = compiled->mCode;
            program->mFragmentConstants = Shader::spirvSpecializations(program->mFragment);
            program->mTemplate = "compatibility/objects";
            program->mDefines = { { "gpuInstanced", "1" }, { "waterSide", "1" } };
            if (exclusion == "other template")
                program->mTemplate = "compatibility/terrain";
            else if (exclusion == "no constant")
                program->mFragmentConstants &= ~(1u << 4);
            else if (exclusion == "gpuInstanced" || exclusion == "waterSide")
                program->mDefines[exclusion] = "0";
            else if (!exclusion.empty() && exclusion != "opaque" && exclusion != "depth")
                program->mDefines[exclusion] = exclusion == "orderIndependent" ? "4" : "1";
            PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, false);
            std::array<PipelineKey, 4> keys;
            for (std::size_t i = 0; i < keys.size(); ++i)
            {
                keys[i] = guiKeys(1).front();
                keys[i].mBlend = exclusion != "opaque";
                keys[i].mDepthOnly = exclusion == "depth";
                keys[i].mFadeHoles = (i & 1) != 0;
                keys[i].mLocalSlots = (i & 2) != 0;
                table.request(keys[i], program);
            }
            waitDone(table);
            for (std::size_t i = 0; i < 2; ++i)
            {
                ASSERT_NE(table.find(keys[i], program.get()), VK_NULL_HANDLE);
                EXPECT_EQ(table.find(keys[i], program.get()) == table.find(keys[i + 2], program.get()), shared);
            }
            EXPECT_NE(table.find(keys[0], program.get()), table.find(keys[1], program.get()));
        }
    }

    TEST_F(PipelineTableDevice, specializes_layered_world_tests)
    {
        Shader::SpirvCompiler compiler;
        const auto compiled = compiler.compile(Shader::SpirvStage::Fragment,
            MWRender::GpuSceneVkTest::deviceTarget(mDevice), R"(#version 450
layout(constant_id=4) const bool slots = true;
layout(constant_id=10) const bool world = true;
layout(location=0) out vec4 colour;
void main() { colour = vec4(float(slots), float(world), 0.0, 1.0); }
)",
            "layered world tests");
        ASSERT_TRUE(compiled);
        for (const std::string exclusion : { "", "opaque", "depth", "no constant" })
        {
            SCOPED_TRACE(exclusion);
            const bool shared = !exclusion.empty();
            auto program = std::make_shared<Shader::SpirvProgram>(*hashedProgram(*mProgram));
            program->mFragment = compiled->mCode;
            program->mFragmentConstants = Shader::spirvSpecializations(program->mFragment);
            if (exclusion == "no constant")
                program->mFragmentConstants &= ~(1u << 10);
            PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, false);
            std::array<PipelineKey, 4> keys;
            for (std::size_t i = 0; i < keys.size(); ++i)
            {
                keys[i] = guiKeys(1).front();
                keys[i].mBlend = exclusion != "opaque";
                keys[i].mDepthOnly = exclusion == "depth";
                keys[i].mLocalSlots = (i & 1) != 0;
                keys[i].mLocalWorld = (i & 2) != 0;
                table.request(keys[i], program);
            }
            waitDone(table);
            for (std::size_t i = 0; i < 2; ++i)
            {
                ASSERT_NE(table.find(keys[i], program.get()), VK_NULL_HANDLE);
                // Slotted keys keep the test.
                EXPECT_EQ(table.find(keys[i], program.get()) == table.find(keys[i + 2], program.get()),
                    shared || keys[i].mLocalSlots);
            }
        }
    }

    TEST_F(PipelineTableDevice, links_one_fragment_library_per_unit)
    {
        if (!mDevice.mDevice->caps().mPipelineLibrary)
            GTEST_SKIP() << "The device has no pipeline libraries";
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4);
        ASSERT_TRUE(table.libraries());
        const std::shared_ptr<const Shader::SpirvProgram> program = hashedProgram(*mProgram);
        // Four colour formats times nine blend factor pairs.
        const std::vector<PipelineKey> keys = guiKeys(36);
        for (const PipelineKey& key : keys)
            table.request(key, program);
        waitDone(table);
        for (const PipelineKey& key : keys)
            EXPECT_NE(table.get(key, program), VK_NULL_HANDLE);
        const std::array<std::size_t, sLibraryParts> counts = table.libraryCounts();
        EXPECT_EQ(counts[static_cast<std::size_t>(LibraryPart::Fragment)], 4u);
        // A render pass per colour format keys the vertex part.
        const bool passes = mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12;
        EXPECT_EQ(counts[static_cast<std::size_t>(LibraryPart::Vertex)], passes ? 4u : 1u);
        EXPECT_EQ(counts[static_cast<std::size_t>(LibraryPart::Output)], keys.size());
    }

    // One compile unit builds its fragment parts in turn.
    TEST_F(PipelineTableDevice, builds_every_part_of_one_compile_unit)
    {
        if (!mDevice.mDevice->caps().mPipelineLibrary)
            GTEST_SKIP() << "The device has no pipeline libraries";
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4);
        const std::shared_ptr<const Shader::SpirvProgram> program = hashedProgram(*mProgram);
        std::vector<PipelineKey> keys;
        for (const VkCompareOp compare :
            { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
                VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS })
        {
            keys.push_back(guiKeys(1).front());
            keys.back().mDepthCompare = compare;
            table.request(keys.back(), program);
        }
        waitDone(table);
        const CompileScope strict(false);
        for (const PipelineKey& key : keys)
            EXPECT_NE(table.get(key, program), VK_NULL_HANDLE);
        EXPECT_EQ(table.libraryCounts()[static_cast<std::size_t>(LibraryPart::Fragment)], keys.size());
    }

    TEST_F(PipelineTableDevice, builds_independent_queued_pipeline)
    {
        if (!mDevice.mDevice->caps().mPipelineLibrary)
            GTEST_SKIP() << "The device has no pipeline libraries";
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        const std::shared_ptr<const Shader::SpirvProgram> program = hashedProgram(*mProgram);
        PipelineKey first = guiKeys(1).front();
        first.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        first.mDepthTest = true;
        first.mDepthWrite = true;
        first.mSourceFactor = VK_BLEND_FACTOR_ONE;
        PipelineKey dependent = first;
        dependent.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        PipelineKey independent = first;
        independent.mDepthWrite = false;
        const bool passes = mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12;
        for (const PipelineKey& key : { dependent, independent })
            ASSERT_EQ(libraryKey(LibraryPart::Vertex, first, *program, passes),
                libraryKey(LibraryPart::Vertex, key, *program, passes));
        ASSERT_EQ(libraryKey(LibraryPart::Fragment, first, *program, passes),
            libraryKey(LibraryPart::Fragment, dependent, *program, passes));
        ASSERT_NE(libraryKey(LibraryPart::Fragment, first, *program, passes),
            libraryKey(LibraryPart::Fragment, independent, *program, passes));
        ASSERT_NE(libraryKey(LibraryPart::Output, first, *program, passes),
            libraryKey(LibraryPart::Output, dependent, *program, passes));
        ASSERT_EQ(libraryKey(LibraryPart::Output, first, *program, passes),
            libraryKey(LibraryPart::Output, independent, *program, passes));
        const VkPipeline original = table.get(first, program);
        ASSERT_NE(original, VK_NULL_HANDLE);
        ASSERT_EQ(table.libraryCounts(), (std::array<std::size_t, sLibraryParts>{ 1, 1, 1 }));
        {
            struct Release
            {
                PipelineTable& mTable;
                const PipelineKey& mKey;
                const Shader::SpirvProgram& mProgram;
                ~Release() { PipelineTableTest::setFragmentReady(mTable, mKey, mProgram, true); }
            } release{ table, first, *program };
            ASSERT_TRUE(PipelineTableTest::setFragmentReady(table, first, *program, false));
            ASSERT_EQ(table.request(dependent, program), VK_NULL_HANDLE);
            ASSERT_EQ(table.request(independent, program), VK_NULL_HANDLE);
            EXPECT_TRUE(PipelineTableTest::waitPipeline(table, independent));
            EXPECT_EQ(table.progress().pending(), 1u);
            EXPECT_EQ(table.size(), 2u);
            EXPECT_EQ(table.libraryCounts(), (std::array<std::size_t, sLibraryParts>{ 1, 2, 1 }));
        }
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(10)));
        EXPECT_NO_THROW(table.checkPreparation());
        const VkPipeline resumed = table.get(dependent, program);
        const VkPipeline completed = table.get(independent, program);
        EXPECT_NE(resumed, VK_NULL_HANDLE);
        EXPECT_NE(completed, VK_NULL_HANDLE);
        EXPECT_NE(resumed, completed);
        EXPECT_NE(resumed, original);
        EXPECT_NE(completed, original);
        EXPECT_EQ(table.get(first, program), original);
        EXPECT_EQ(table.get(dependent, program), resumed);
        EXPECT_EQ(table.get(independent, program), completed);
        EXPECT_EQ(table.size(), 3u);
        EXPECT_EQ(table.records().size(), 3u);
        EXPECT_EQ(table.libraryCounts(), (std::array<std::size_t, sLibraryParts>{ 1, 2, 2 }));
        EXPECT_EQ(table.progress().mQueued, 2u);
        EXPECT_EQ(table.progress().mBuilt, 2u);
    }

    TEST_F(PipelineTableDevice, builds_whole_pipelines_without_libraries)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 4, false);
        EXPECT_FALSE(table.libraries());
        const std::shared_ptr<const Shader::SpirvProgram> program = hashedProgram(*mProgram);
        const std::vector<PipelineKey> keys = guiKeys(12);
        for (const PipelineKey& key : keys)
            table.request(key, program);
        waitDone(table);
        for (const PipelineKey& key : keys)
            EXPECT_NE(table.get(key, program), VK_NULL_HANDLE);
        EXPECT_EQ(table.libraryCounts(), (std::array<std::size_t, sLibraryParts>{}));
    }

    struct CompileListener : Loading::Listener
    {
        std::vector<std::string> mLabels;
        std::size_t mRange = 0;
        std::size_t mProgress = 0;
        int mLoads = 0;
        int mDraws = 0;

        void setLabel(const std::string& label, bool) override { mLabels.push_back(label); }
        void loadingOn() override { ++mLoads; }
        void setProgressRange(std::size_t range) override { mRange = range; }
        void setProgress(std::size_t value) override { mProgress = value; }
        void increaseProgress(std::size_t) override { ++mDraws; }
    };

    TEST_F(PipelineTableDevice, loading_screen_counts_the_builds)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        const CompileProgress since = table.progress();
        // One worker takes a while over these.
        const std::vector<PipelineKey> keys = guiKeys(40);
        for (const PipelineKey& key : keys)
            table.request(key, mProgram);
        CompileListener listener;
        CompileBar bar;
        showCompiles(table, listener, since, bar,
            [](std::size_t done, std::size_t total) { return std::to_string(done) + "/" + std::to_string(total); });
        EXPECT_EQ(table.progress().pending(), 0u);
        EXPECT_TRUE(table.progress().mRunning.empty());
        EXPECT_EQ(listener.mRange, CompileBar::sRange);
        EXPECT_EQ(listener.mProgress, CompileBar::sRange);
        ASSERT_FALSE(listener.mLabels.empty());
        EXPECT_EQ(listener.mLabels.back(), "40/40");
        EXPECT_EQ(listener.mLoads, 1);
    }

    TEST_F(PipelineTableDevice, drains_throwing_posted_tasks)
    {
        for (const bool counted : { false, true })
        {
            SCOPED_TRACE(counted);
            std::promise<void> ran;
            auto finished = ran.get_future();
            PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
            const CompileProgress since = table.progress();
            table.post(
                [counted] {
                    if (counted)
                        throw std::runtime_error("Deliberate worker failure");
                    throw 7;
                },
                counted);
            table.post([&ran] { ran.set_value(); }, true);
            ASSERT_EQ(finished.wait_for(std::chrono::seconds(10)), std::future_status::ready);
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(10)));
            const CompileProgress done = table.progress();
            EXPECT_EQ(done.pending(), 0u);
            EXPECT_EQ(done.mTasks, counted ? 2u : 1u);
            EXPECT_EQ(done.mBuilt, done.mQueued);
            EXPECT_TRUE(done.mRunning.empty());
            EXPECT_THROW(table.checkPreparation(), PreparationError);
            EXPECT_THROW(table.checkPreparation(), PreparationError);
            CompileListener listener;
            CompileBar bar;
            const auto label = [](std::size_t, std::size_t) { return std::string("Compiling Shaders"); };
            EXPECT_THROW(showCompiles(table, listener, since, bar, label), PreparationError);
            EXPECT_EQ(listener.mLoads, 0);
        }
    }

    TEST_F(PipelineTableDevice, reports_failed_pipeline_jobs)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        const PipelineKey key = guiKeys(1).front();
        const CompileProgress since = table.progress();
        EXPECT_EQ(table.request(key, nullptr), VK_NULL_HANDLE);
        ASSERT_TRUE(table.waitDone(std::chrono::seconds(10)));
        EXPECT_EQ(table.progress().pending(), 0u);
        EXPECT_EQ(table.progress().mBuilt, 1u);
        EXPECT_TRUE(table.progress().mRunning.empty());
        EXPECT_THROW(table.checkPreparation(), PreparationError);
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            EXPECT_THROW(table.request(key, mProgram), PreparationError);
            EXPECT_THROW(table.get(key, mProgram), PreparationError);
        }
        EXPECT_EQ(table.progress().mQueued, 1u);
        EXPECT_EQ(table.blocks(), 0u);
        CompileListener listener;
        CompileBar bar;
        const auto label = [](std::size_t, std::size_t) { return std::string("Compiling Shaders"); };
        EXPECT_THROW(showCompiles(table, listener, since, bar, label), PreparationError);
        EXPECT_EQ(listener.mLoads, 0);
    }

    TEST_F(PipelineTableDevice, reports_failed_inline_builds)
    {
        for (const bool queued : { false, true })
        {
            SCOPED_TRACE(queued);
            PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
            const PipelineKey key = guiKeys(1).front();
            {
                struct Release
                {
                    std::promise<void> mSignal;
                    ~Release() { mSignal.set_value(); }
                } release;
                const std::shared_future<void> released = release.mSignal.get_future().share();
                table.post([released] { released.wait(); });
                if (queued)
                {
                    EXPECT_EQ(table.request(key, nullptr), VK_NULL_HANDLE);
                }
                EXPECT_THROW(table.get(key, nullptr), PreparationError);
                EXPECT_EQ(table.progress().pending(), 0u);
                EXPECT_EQ(table.progress().mBuilt, queued ? 1u : 0u);
                EXPECT_EQ(table.blocks(), 1u);
                EXPECT_THROW(table.checkPreparation(), PreparationError);
            }
            ASSERT_TRUE(table.waitDone(std::chrono::seconds(10)));
            EXPECT_THROW(table.get(key, mProgram), PreparationError);
            EXPECT_EQ(table.blocks(), 1u);
        }
    }

    TEST_F(PipelineTableDevice, counts_posted_units_with_the_builds)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 2);
        const CompileProgress since = table.progress();
        std::promise<void> release;
        const std::shared_future<void> released = release.get_future().share();
        for (int unit = 0; unit < 3; ++unit)
            table.post([released] { released.wait(); }, true);
        EXPECT_EQ(table.progress().pending(), 3u);
        EXPECT_EQ(table.progress().mTasks, 3u);
        // The first loading screen draw lets the units finish.
        struct Releasing : CompileListener
        {
            std::promise<void>* mRelease = nullptr;
            ~Releasing() override
            {
                if (mRelease != nullptr)
                    mRelease->set_value();
            }
            void increaseProgress(std::size_t value) override
            {
                CompileListener::increaseProgress(value);
                if (mRelease != nullptr)
                    std::exchange(mRelease, nullptr)->set_value();
            }
        } listener;
        listener.mRelease = &release;
        CompileBar bar;
        showCompiles(
            table, listener, since, bar, [](std::size_t done, std::size_t) { return std::to_string(done) + " built"; });
        EXPECT_EQ(table.progress().pending(), 0u);
        EXPECT_TRUE(table.progress().mRunning.empty());
        ASSERT_FALSE(listener.mLabels.empty());
        EXPECT_EQ(listener.mLabels.front(), "0 built");
        EXPECT_EQ(listener.mLabels.back(), "3 built");
        EXPECT_EQ(listener.mRange, CompileBar::sRange);
        EXPECT_EQ(listener.mProgress, CompileBar::sRange);
    }

    TEST_F(PipelineTableDevice, runs_posted_work_outside_the_count)
    {
        PipelineTable table(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, 1);
        std::promise<std::thread::id> ran;
        std::future<std::thread::id> done = ran.get_future();
        table.post([&ran] { ran.set_value(std::this_thread::get_id()); });
        ASSERT_EQ(done.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_NE(done.get(), std::this_thread::get_id());
        EXPECT_EQ(table.progress().mQueued, 0u);
    }
}
