#include <components/shader/spirvcompiler.hpp>

#if __has_include(<SPIRV/Logger.h>)
#include <SPIRV/Logger.h>
#include <SPIRV/spirv.hpp11>
#else
#include <glslang/SPIRV/Logger.h>
#include <glslang/SPIRV/spirv.hpp11>
#endif

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Shader;

    constexpr std::uint32_t sMagic = 0x07230203;
    constexpr std::uint32_t sSpirv15 = 0x00010500;
    constexpr std::uint32_t sSpirv16 = 0x00010600;

    constexpr std::string_view sVertex = R"GLSL(#version 450
layout(location = 0) in vec4 position;
layout(location = 0) out vec2 uv;
void main()
{
    uv = position.xy;
    gl_Position = position;
}
)GLSL";

    constexpr std::string_view sFragment = R"GLSL(#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main()
{
    color = vec4(uv, 0.0, 1.0);
}
)GLSL";

    constexpr std::string_view sLooseUniform = R"GLSL(#version 450
uniform float alpha;
layout(location = 0) out vec4 color;
void main()
{
    color = vec4(alpha);
}
)GLSL";

    constexpr std::string_view sDiscard = R"GLSL(#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main()
{
    if (uv.x < 0.5)
        discard;
    color = vec4(dFdx(uv.x));
}
)GLSL";

    constexpr std::string_view sTargetFragment = R"GLSL(#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main()
{
#ifdef OPENMW_VULKAN12
    if (uv.x < 0.5)
        discard;
#endif
    color = vec4(uv, 0.0, 1.0);
}
)GLSL";

    constexpr std::string_view sTargetVertex = R"GLSL(#version 450
#ifndef OPENMW_VULKAN12
#error Vulkan 1.2 macro missing
#endif
layout(location = 0) in vec4 position;
layout(location = 0) out vec2 uv;
void main()
{
    uv = position.xy;
    gl_Position = position;
}
)GLSL";

    constexpr std::string_view sLinkedFragment = R"GLSL(#version 450
#ifndef OPENMW_VULKAN12
#error Vulkan 1.2 macro missing
#endif
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main()
{
    color = vec4(uv, 0.0, 1.0);
}
)GLSL";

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

    struct SpirvCompilerTarget : ::testing::TestWithParam<SpirvTarget>
    {
    };

    TEST_P(SpirvCompilerTarget, compiles_a_vertex_and_fragment_pair)
    {
        const SpirvCompiler compiler;

        const std::optional<SpirvResult> vertex
            = compiler.compile(SpirvStage::Vertex, GetParam(), sVertex, "probe.vert");
        ASSERT_TRUE(vertex.has_value());
        EXPECT_EQ(vertex->mLog, "");
        ASSERT_GT(vertex->mCode.size(), 1);
        EXPECT_EQ(vertex->mCode.front(), sMagic);
        const std::uint32_t version = GetParam() == SpirvTarget::Vulkan12 ? sSpirv15 : sSpirv16;
        EXPECT_EQ(vertex->mCode[1], version);

        const std::optional<SpirvResult> fragment
            = compiler.compile(SpirvStage::Fragment, GetParam(), sFragment, "probe.frag");
        ASSERT_TRUE(fragment.has_value());
        EXPECT_EQ(fragment->mLog, "");
        ASSERT_GT(fragment->mCode.size(), 1);
        EXPECT_EQ(fragment->mCode.front(), sMagic);
        EXPECT_EQ(fragment->mCode[1], version);
    }

    INSTANTIATE_TEST_SUITE_P(Targets, SpirvCompilerTarget,
        ::testing::Values(SpirvTarget::Vulkan14, SpirvTarget::Vulkan13, SpirvTarget::Vulkan12));

    TEST(SpirvCompiler, maps_discard_by_target)
    {
        const SpirvCompiler compiler;
        for (const SpirvTarget target : { SpirvTarget::Vulkan14, SpirvTarget::Vulkan13, SpirvTarget::Vulkan12 })
        {
            const std::optional<SpirvResult> result
                = compiler.compile(SpirvStage::Fragment, target, sDiscard, "discard.frag");
            ASSERT_TRUE(result.has_value());
            const bool usesKill = target == SpirvTarget::Vulkan12;
            EXPECT_EQ(containsOpcode(result->mCode, spv::Op::OpKill), usesKill);
            EXPECT_EQ(containsOpcode(result->mCode, spv::Op::OpDemoteToHelperInvocation), !usesKill);
        }
    }

    TEST(SpirvCompiler, defines_target_macro)
    {
        const SpirvCompiler compiler;
        for (const SpirvTarget target : { SpirvTarget::Vulkan14, SpirvTarget::Vulkan13, SpirvTarget::Vulkan12 })
        {
            const std::optional<SpirvResult> result
                = compiler.compile(SpirvStage::Fragment, target, sTargetFragment, "target.frag");
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(containsOpcode(result->mCode, spv::Op::OpKill), target == SpirvTarget::Vulkan12);
            EXPECT_FALSE(containsOpcode(result->mCode, spv::Op::OpDemoteToHelperInvocation));
        }
    }

    TEST(SpirvCompiler, preprocesses_skipped_text_away)
    {
        const SpirvCompiler compiler;
        const auto read
            = [&](std::string_view condition) {
                  const std::string source = "#version 450\n#if " + std::string(condition)
                + "\nfloat unused;\n#endif\nlayout(location = 0) out vec4 color;\nvoid main() { color = vec4(1.0); }\n";
                  return compiler.preprocess(SpirvStage::Fragment, SpirvTarget::Vulkan14, source);
              };
        ASSERT_TRUE(read("1 && 0").has_value());
        EXPECT_EQ(read("1 && 0"), read("!1 || 0"));
        EXPECT_NE(read("1 && 0"), read("1"));
        EXPECT_EQ(read("1 && 0")->find("#line"), std::string::npos);
    }

    TEST(SpirvCompiler, links_target_version)
    {
        const SpirvCompiler compiler;
        const SpirvLinked linked
            = compiler.compileLinked(SpirvTarget::Vulkan12, sTargetVertex, sLinkedFragment, "probe");
        ASSERT_EQ(linked.mError, "");
        ASSERT_GT(linked.mVertex.size(), 1);
        ASSERT_GT(linked.mFragment.size(), 1);
        EXPECT_EQ(linked.mVertex[1], sSpirv15);
        EXPECT_EQ(linked.mFragment[1], sSpirv15);
        EXPECT_FALSE(containsOpcode(linked.mFragment, spv::Op::OpKill));
        EXPECT_FALSE(containsOpcode(linked.mFragment, spv::Op::OpDemoteToHelperInvocation));
    }

    /// Location decorations by variable name.
    std::map<std::string, std::uint32_t> locations(const std::vector<std::uint32_t>& code)
    {
        constexpr std::uint32_t opName = 5;
        constexpr std::uint32_t opDecorate = 71;
        constexpr std::uint32_t decorationLocation = 30;
        std::map<std::uint32_t, std::string> names;
        std::map<std::uint32_t, std::uint32_t> byId;
        for (std::size_t at = 5; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            const std::uint32_t opcode = code[at] & 0xffff;
            if (count == 0)
                break;
            if (opcode == opName)
                names[code[at + 1]] = reinterpret_cast<const char*>(&code[at + 2]);
            else if (opcode == opDecorate && code[at + 2] == decorationLocation)
                byId[code[at + 1]] = code[at + 3];
            at += count;
        }
        std::map<std::string, std::uint32_t> result;
        for (const auto& [id, location] : byId)
            result[names[id]] = location;
        return result;
    }

    TEST(SpirvCompiler, links_varyings_by_name)
    {
        constexpr std::string_view vertex = R"GLSL(#version 450
out vec2 uv;
out mat3 rotation;
out vec4 offsets[3];
void main()
{
    uv = vec2(0.0);
    rotation = mat3(1.0);
    offsets[0] = offsets[1] = offsets[2] = vec4(1.0);
    gl_Position = vec4(0.0);
}
)GLSL";
        constexpr std::string_view fragment = R"GLSL(#version 450
in vec4 offsets[3];
in vec2 uv;
in mat3 rotation;
layout(location = 0) out vec4 color;
void main()
{
    color = offsets[2] + vec4(uv, rotation[2].xy);
}
)GLSL";
        const SpirvCompiler compiler;
        const SpirvLinked linked = compiler.compileLinked(SpirvTarget::Vulkan14, vertex, fragment, "varyings");
        ASSERT_EQ(linked.mError, "");
        const std::map<std::string, std::uint32_t> outputs = locations(linked.mVertex);
        const std::map<std::string, std::uint32_t> inputs = locations(linked.mFragment);
        for (const char* name : { "uv", "rotation", "offsets" })
        {
            ASSERT_TRUE(outputs.contains(name)) << name;
            ASSERT_TRUE(inputs.contains(name)) << name;
            EXPECT_EQ(outputs.at(name), inputs.at(name)) << name;
        }
    }

    TEST(SpirvCompiler, reports_a_linked_error)
    {
        const SpirvCompiler compiler;
        const SpirvLinked linked = compiler.compileLinked(
            SpirvTarget::Vulkan14, sVertex, "#version 450\nvoid main() { undeclared = 1; }\n", "broken");
        EXPECT_NE(linked.mError.find("undeclared"), std::string::npos) << linked.mError;
        EXPECT_TRUE(linked.mFragment.empty());
    }

    TEST(SpirvCompiler, counts_validator_errors_as_failure)
    {
        // spirv-val findings reach glslang's logger as errors.
        spv::SpvBuildLogger logger;
        logger.warning("an unused variable");
        EXPECT_FALSE(reportsSpirvError(logger.getAllMessages()));
        logger.error("SPIRV-Tools Validation Errors");
        EXPECT_TRUE(reportsSpirvError(logger.getAllMessages()));
    }

    TEST(SpirvCompiler, rejects_a_uniform_outside_a_block)
    {
        const SpirvCompiler compiler;
        testing::internal::CaptureStdout();
        const std::optional<SpirvResult> result
            = compiler.compile(SpirvStage::Fragment, SpirvTarget::Vulkan14, sLooseUniform, "loose.frag");
        const std::string log = testing::internal::GetCapturedStdout();
        EXPECT_FALSE(result.has_value());
        EXPECT_NE(log.find("loose.frag"), std::string::npos);
        EXPECT_NE(log.find("non-opaque uniforms outside a block"), std::string::npos);
    }
}
