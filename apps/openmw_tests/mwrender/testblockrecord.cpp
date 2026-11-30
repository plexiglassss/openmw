#include <apps/openmw/mwrender/clockwork/frame/blockrecord.hpp>

#include <components/debug/debuglog.hpp>
#include <components/shader/spirvcompiler.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <osg/StateSet>
#include <osg/Uniform>

namespace
{
    using namespace MWRender::Clockwork;

    constexpr std::string_view sVertex = R"GLSL(#version 450
layout(set = 2, binding = 23) uniform SkyVertexParams { int pass; };
layout(location = 0) in vec4 position;
void main()
{
    gl_Position = position * float(pass);
}
)GLSL";

    constexpr std::string_view sFragment = R"GLSL(#version 450
layout(set = 2, binding = 24) uniform SkyParams
{
    int pass;
    float opacity;
    vec4 moonBlend;
};
layout(set = 2, binding = 25) uniform SoftParams { float particleSize; };
layout(location = 0) out vec4 color;
void main()
{
    color = moonBlend * opacity * float(pass) * particleSize;
}
)GLSL";

    std::vector<std::uint32_t> compile(Shader::SpirvStage stage, std::string_view source)
    {
        const Shader::SpirvCompiler compiler;
        const std::optional<Shader::SpirvResult> result
            = compiler.compile(stage, Shader::SpirvTarget::Vulkan14, source, "block");
        if (!result.has_value())
            return {};
        return result->mCode;
    }

    const BlockMember* find(const BlockLayout& layout, std::string_view name)
    {
        const auto found = std::find_if(
            layout.begin(), layout.end(), [&](const BlockMember& member) { return member.mName == name; });
        return found == layout.end() ? nullptr : &*found;
    }

    TEST(BlockRecord, reads_a_member_per_declared_block)
    {
        const BlockLayout layout = blockLayout(
            compile(Shader::SpirvStage::Vertex, sVertex), compile(Shader::SpirvStage::Fragment, sFragment));
        ASSERT_EQ(layout.size(), 5u);
        const BlockMember* const vertexPass = find(layout, "pass");
        ASSERT_NE(vertexPass, nullptr);
        EXPECT_EQ(vertexPass->mOffset, 0u);
        EXPECT_EQ(vertexPass->mBytes, 4u);
        const BlockMember* const opacity = find(layout, "opacity");
        ASSERT_NE(opacity, nullptr);
        EXPECT_EQ(opacity->mOffset, sBlockStride + 4u);
        const BlockMember* const moonBlend = find(layout, "moonBlend");
        ASSERT_NE(moonBlend, nullptr);
        EXPECT_EQ(moonBlend->mOffset, sBlockStride + 16u);
        EXPECT_EQ(moonBlend->mBytes, 16u);
        const BlockMember* const particleSize = find(layout, "particleSize");
        ASSERT_NE(particleSize, nullptr);
        EXPECT_EQ(particleSize->mOffset, sBlockStride * 2u);
    }

    TEST(BlockRecord, writes_the_bucket_value_into_the_record)
    {
        const BlockLayout layout = blockLayout(
            compile(Shader::SpirvStage::Vertex, sVertex), compile(Shader::SpirvStage::Fragment, sFragment));
        ASSERT_FALSE(layout.empty());
        const osg::ref_ptr<osg::StateSet> bucket = new osg::StateSet;
        bucket->addUniform(new osg::Uniform("pass", 3));
        const osg::ref_ptr<osg::StateSet> root = new osg::StateSet;
        root->addUniform(new osg::Uniform("opacity", 0.5f));

        std::array<std::byte, sRecordBytes> record{};
        writeBlocks(layout, *bucket, root, record);

        int vertexPass = 0;
        std::memcpy(&vertexPass, record.data(), sizeof(vertexPass));
        EXPECT_EQ(vertexPass, 3);
        int fragmentPass = 0;
        std::memcpy(&fragmentPass, record.data() + sBlockStride, sizeof(fragmentPass));
        EXPECT_EQ(fragmentPass, 3);
        float opacity = 0;
        std::memcpy(&opacity, record.data() + sBlockStride + 4, sizeof(opacity));
        EXPECT_FLOAT_EQ(opacity, 0.5f);
    }

    TEST(BlockRecord, preserves_colour_values)
    {
        const BlockLayout layout = blockLayout(
            compile(Shader::SpirvStage::Vertex, sVertex), compile(Shader::SpirvStage::Fragment, sFragment));
        ASSERT_FALSE(layout.empty());
        const osg::ref_ptr<osg::StateSet> bucket = new osg::StateSet;
        bucket->addUniform(new osg::Uniform("moonBlend", osg::Vec4f(0.25f, 0.5f, 0.75f, 0.625f)));

        std::array<std::byte, sRecordBytes> record{};
        writeBlocks(layout, *bucket, nullptr, record);

        std::array<float, 4> moon{};
        std::memcpy(moon.data(), record.data() + sBlockStride + 16, sizeof(moon));
        EXPECT_FLOAT_EQ(moon[0], 0.25f);
        EXPECT_FLOAT_EQ(moon[1], 0.5f);
        EXPECT_FLOAT_EQ(moon[2], 0.75f);
        EXPECT_FLOAT_EQ(moon[3], 0.625f);
    }

    TEST(BlockRecord, names_the_members_it_skips)
    {
        constexpr std::string_view fragment = R"GLSL(#version 450
layout(set = 2, binding = 24) uniform SkyParams
{
    mat3 turn;
    vec3 points[2];
    float opacity;
};
layout(location = 0) out vec4 color;
void main()
{
    color = vec4(turn * points[1] * opacity, 1.0);
}
)GLSL";
        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Warning;
        testing::internal::CaptureStdout();
        const BlockLayout layout = blockLayout(
            compile(Shader::SpirvStage::Vertex, sVertex), compile(Shader::SpirvStage::Fragment, fragment));
        const std::string logged = testing::internal::GetCapturedStdout();
        Log::sMinDebugLevel = level;

        EXPECT_NE(find(layout, "opacity"), nullptr);
        EXPECT_EQ(find(layout, "turn"), nullptr);
        EXPECT_NE(logged.find("turn"), std::string::npos) << logged;
        EXPECT_NE(logged.find("points"), std::string::npos) << logged;
    }

    TEST(BlockRecord, leaves_an_unset_member_at_zero)
    {
        const BlockLayout layout = blockLayout(
            compile(Shader::SpirvStage::Vertex, sVertex), compile(Shader::SpirvStage::Fragment, sFragment));
        ASSERT_FALSE(layout.empty());
        const osg::ref_ptr<osg::StateSet> bucket = new osg::StateSet;
        std::array<std::byte, sRecordBytes> record{};
        writeBlocks(layout, *bucket, nullptr, record);
        EXPECT_TRUE(std::all_of(record.begin(), record.end(), [](std::byte byte) { return byte == std::byte{ 0 }; }));
    }

    TEST(BlockRecord, tells_a_sampled_input_from_a_declared_one)
    {
        constexpr std::string_view fragment = R"GLSL(#version 450
layout(set = 2, binding = 2) uniform sampler2D opaqueColorTex;
layout(set = 2, binding = 4) uniform sampler2D reflectionMap;
layout(location = 0) out vec4 color;
void main()
{
    color = texture(opaqueColorTex, vec2(0.5));
}
)GLSL";
        const std::vector<std::uint32_t> module = compile(Shader::SpirvStage::Fragment, fragment);
        ASSERT_FALSE(module.empty());
        EXPECT_TRUE(readsBinding(module, 2, 2));
        EXPECT_FALSE(readsBinding(module, 2, 4));
        EXPECT_FALSE(readsBinding(module, 1, 2));
    }
}
