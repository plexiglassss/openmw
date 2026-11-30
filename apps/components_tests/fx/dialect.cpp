#include <gtest/gtest.h>

#include <components/fx/dialect.hpp>
#include <components/fx/technique.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/testing/util.hpp>

#ifdef OPENMW_USE_VULKAN
#include <components/shader/spirvcompiler.hpp>

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace
{
    using namespace Fx;

    constexpr VFS::Path::NormalizedView sMixedPath("shaders/mixed.omwfx");

    TestingOpenMW::VFSTestFile sMixed(R"(
    uniform_float uA { default = 1.5; static = false; }
    uniform_vec3 uB { default = vec3(1, 2, 3); static = false; }
    uniform_float uC { default = 4.0; static = false; }
    uniform_vec2 uD { default = vec2(5, 6); static = false; }
    uniform_float uStatic { default = 9.0; }
    uniform_vec4 uE { default = vec4(7, 8, 9, 10); static = false; }
    uniform_float uF { default = 0.0; size = 3; }
    uniform_int uG { default = 11; static = false; }
    uniform_bool uH { default = true; static = false; }
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            omw_FragColor = vec4(uA + uB.x + uC + uD.y + uStatic + uE.w + uF[2] + float(uG) + float(uH));
        }
    }
    technique { passes = main; }
)");

    constexpr VFS::Path::NormalizedView sLegacyPath("shaders/legacy.omwfx");

    TestingOpenMW::VFSTestFile sLegacy(R"(
    uniform_float uScale { default = 0.5; static = false; }
    render_target RT_Half { width_ratio = 0.5; height_ratio = 0.5; }
    vertex copy {
        varying vec2 uv;
        void main()
        {
            gl_Position = vec4(gl_Vertex.xy, 0.0, 1.0);
            uv = gl_Position.xy * 0.5 + 0.5;
        }
    }
    fragment copy(target=RT_Half) {
        varying vec2 uv;
        void main()
        {
            vec3 sample = texture2D(omw_SamplerLastShader, uv).rgb;
            gl_FragColor = vec4(sample * uScale, 1.0);
        }
    }
    fragment main(rt1=RT_Half) {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            omw_FragColor = omw_Texture2D(RT_Half, omw_TexCoord) + gl_FragCoord.y;
        }
    }
    technique { passes = copy, main; glsl_version = 120; }
)");

    constexpr VFS::Path::NormalizedView sBoolMixPath("shaders/boolmix.omwfx");

    TestingOpenMW::VFSTestFile sBoolMixSource(R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            vec3 scene = omw_GetLastShader(omw_TexCoord).rgb;
            omw_FragColor = vec4(mix(scene, vec3(1.0), omw.isInterior), 1.0);
        }
    }
    technique { passes = main; }
)");

    struct FxDialect : ::testing::Test
    {
        std::unique_ptr<VFS::Manager> mVFS = TestingOpenMW::createTestVFS({
            { sMixedPath, &sMixed },
            { sLegacyPath, &sLegacy },
            { sBoolMixPath, &sBoolMixSource },
        });
        Resource::ImageManager mImages{ mVFS.get(), 0 };

        std::unique_ptr<Technique> compile(std::string_view name)
        {
            auto technique = std::make_unique<Technique>(
                *mVFS, mImages, Technique::makeFileName(name), std::string(name), 64, 64, true, true);
            EXPECT_TRUE(technique->compile()) << name;
            return technique;
        }
    };

    TEST(FxDialectCompatibility, removes_only_matching_sampler_declarations)
    {
        const std::vector<PassSampler> samplers{ { 9, "albedo", Types::Texture_2D, true, 0 } };
        const std::string source = R"(// uniform sampler2D albedo;
#define DECL uniform sampler2D albedo;
uniform /* keep provenance */ highp sampler2D albedo;
uniform sampler3D albedo;
layout(binding = 0) uniform sampler2D albedo;
uniform sampler2D albedo[2];
uniform sampler2D albedo, other;
void f() { /* uniform sampler2D albedo; */ }
)";
        const std::string converted = withoutSamplerRedeclarations(source, samplers);
        EXPECT_NE(converted.find("/* keep provenance */"), std::string::npos);
        EXPECT_EQ(converted.find("highp"), std::string::npos);
        EXPECT_EQ(converted.size(), source.size());
        EXPECT_EQ(std::count(converted.begin(), converted.end(), '\n'),
            std::count(source.begin(), source.end(), '\n'));
        for (const std::string_view kept : { "// uniform sampler2D albedo;", "#define DECL uniform sampler2D albedo;",
                 "uniform sampler3D albedo;", "layout(binding = 0) uniform sampler2D albedo;",
                 "uniform sampler2D albedo[2];", "uniform sampler2D albedo, other;" })
            EXPECT_NE(converted.find(kept), std::string::npos) << kept;
    }

    TEST_F(FxDialect, lays_out_loose_uniforms_as_std140)
    {
        const std::unique_ptr<Technique> technique = compile("mixed");
        const UniformLayout layout = uniformLayout(technique->getUniformMap());

        std::map<std::string, std::uint32_t> offsets;
        for (const UniformSlot& slot : layout.mSlots)
            offsets[technique->getUniformMap()[slot.mUniform]->mName] = slot.mOffset;
        const std::map<std::string, std::uint32_t> expected = {
            { "uA", 0 },
            { "uB", 16 },
            { "uC", 28 },
            { "uD", 32 },
            { "uE", 48 },
            { "uF", 64 },
            { "uG", 112 },
            { "uH", 116 },
        };
        EXPECT_EQ(offsets, expected);
        EXPECT_EQ(layout.mBytes, 120u);
    }

    TEST_F(FxDialect, writes_the_values_the_opengl_path_sets)
    {
        const std::unique_ptr<Technique> technique = compile("mixed");
        const UniformLayout layout = uniformLayout(technique->getUniformMap());
        technique->getUniformMap()[1]->setValue(osg::Vec3f(4, 5, 6));
        std::vector<std::byte> block(layout.mBytes);
        writeUniforms(technique->getUniformMap(), layout, block);

        const auto read = [&](std::uint32_t offset) {
            float value = 0;
            std::memcpy(&value, block.data() + offset, sizeof(value));
            return value;
        };
        EXPECT_EQ(read(0), 1.5f);
        EXPECT_EQ(read(16), 4.f);
        EXPECT_EQ(read(24), 6.f);
        EXPECT_EQ(read(28), 4.f);
        EXPECT_EQ(read(60), 10.f);
        std::int32_t integer = 0;
        std::memcpy(&integer, block.data() + 112, sizeof(integer));
        EXPECT_EQ(integer, 11);
        std::memcpy(&integer, block.data() + 116, sizeof(integer));
        EXPECT_EQ(integer, 1);
    }

    TEST_F(FxDialect, writes_bool_array_words)
    {
        // The parser rejects bool arrays, so build one directly.
        auto uniform = std::make_shared<Types::UniformBase>();
        uniform->mName = "uFlags";
        Types::Uniform<bool> data;
        data.mArray = std::vector<bool>{ true, false, true };
        uniform->mData = data;
        const Technique::UniformMap uniforms{ uniform };
        const UniformLayout layout = uniformLayout(uniforms);
        ASSERT_EQ(layout.mSlots.size(), 1u);
        ASSERT_EQ(layout.mSlots[0].mStride, 16u);

        std::vector<std::byte> block(layout.mBytes, std::byte{ 0xff });
        writeUniforms(uniforms, layout, block);
        std::vector<std::int32_t> words;
        for (std::size_t element = 0; element < 3; ++element)
        {
            std::int32_t word = 0;
            std::memcpy(&word, block.data() + element * layout.mSlots[0].mStride, sizeof(word));
            words.push_back(word);
        }
        EXPECT_EQ(words, (std::vector<std::int32_t>{ 1, 0, 1 }));
    }

    TEST_F(FxDialect, numbers_technique_samplers_before_pass_targets)
    {
        const std::unique_ptr<Technique> technique = compile("legacy");
        const std::vector<PassSampler> copy = passSamplers(*technique, *technique->getPasses()[0]);
        EXPECT_TRUE(copy.empty());
        const Pass& pass = *technique->getPasses()[1];
        const std::vector<PassSampler> main = passSamplers(*technique, pass);
        ASSERT_EQ(main.size(), 1u);
        EXPECT_EQ(main[0].mBinding, VulkanBinding::sFirstSampler);
        EXPECT_EQ(main[0].mName, "RT_Half");
        EXPECT_FALSE(main[0].mTexture);

#ifdef OPENMW_USE_VULKAN
        const std::string source = pass.getVulkanSource(*technique, osg::Shader::FRAGMENT);
        constexpr std::array bindings = {
            "layout(set = 0, binding = 0) uniform _data",
            "layout(set = 0, binding = 3) uniform sampler2D omw_SamplerLastShader;",
            "layout(set = 0, binding = 4) uniform sampler2D omw_SamplerLastPass;",
            "layout(set = 0, binding = 5) uniform sampler2D omw_SamplerDepth;",
            "layout(set = 0, binding = 6) uniform sampler2D omw_SamplerNormals;",
            "layout(set = 0, binding = 7) uniform sampler2D omw_SamplerDistortion;",
            "layout(set = 0, binding = 8) uniform sampler2D omw_EyeAdaptation;",
            "layout(set = 0, binding = 9) uniform sampler2D RT_Half;",
        };
        for (const std::string_view declaration : bindings)
            EXPECT_NE(source.find(declaration), std::string::npos) << declaration;
#endif
    }

#ifdef OPENMW_USE_VULKAN
    Shader::SpirvLinked compileVulkan(Technique& technique, const Pass& pass)
    {
        const Shader::SpirvCompiler compiler;
        return compiler.compileLinked(Shader::SpirvTarget::Vulkan14,
            pass.getVulkanSource(technique, osg::Shader::VERTEX),
            pass.getVulkanSource(technique, osg::Shader::FRAGMENT), technique.getName());
    }

    TEST_F(FxDialect, compiles_the_legacy_spelling)
    {
        const std::unique_ptr<Technique> technique = compile("legacy");
        for (const auto& pass : technique->getPasses())
        {
            const Shader::SpirvLinked linked = compileVulkan(*technique, *pass);
            EXPECT_EQ(linked.mError, "") << pass->getName();
            EXPECT_FALSE(linked.mVertex.empty());
            EXPECT_FALSE(linked.mFragment.empty());
        }
    }

    TEST_F(FxDialect, compiles_a_bool_selected_vector_mix_on_request)
    {
        const std::unique_ptr<Technique> technique = compile("boolmix");
        const Pass& pass = *technique->getPasses()[0];
        EXPECT_NE(compileVulkan(*technique, pass).mError, "");

        const Shader::SpirvCompiler compiler;
        const Shader::SpirvLinked linked = compiler.compileLinked(Shader::SpirvTarget::Vulkan14,
            withBoolMix(pass.getVulkanSource(*technique, osg::Shader::VERTEX)),
            withBoolMix(pass.getVulkanSource(*technique, osg::Shader::FRAGMENT)), technique->getName());
        EXPECT_EQ(linked.mError, "");
        EXPECT_FALSE(linked.mFragment.empty());
    }

    TEST(FxDialectCompatibility, compiles_duplicate_pass_sampler_and_keeps_gl_source)
    {
        TestingOpenMW::VFSTestFile file(R"(
            render_target tex { width_ratio = 1.0; height_ratio = 1.0; }
            fragment main(rt1=tex) {
                omw_In vec2 omw_TexCoord;
                uniform sampler2D tex;
                void main() { omw_FragColor = omw_Texture2D(tex, omw_TexCoord); }
            }
            technique { passes = main; }
        )");
        auto vfs = TestingOpenMW::createTestVFS({ { VFS::Path::Normalized("shaders/duplicate.omwfx"), &file } });
        Resource::ImageManager images(vfs.get(), 0);
        Technique technique(*vfs, images, Technique::makeFileName("duplicate"), "duplicate", 64, 64, true, true);
        ASSERT_TRUE(technique.compile());
        const Pass& pass = *technique.getPasses().front();
        const auto linked = compileVulkan(technique, pass);
        EXPECT_EQ(linked.mError, "");
        EXPECT_FALSE(linked.mFragment.empty());
        // Existing OpenGL header/source behavior is covered by FxPassHeader's pinned hashes.
    }

    TEST(FxDialectCompatibility, compiles_scalar_conditions_without_accepting_vectors)
    {
        const Shader::SpirvCompiler compiler;
        const std::string vertex = "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n";
        const std::string fragment = R"(#version 450
#define MACRO_CONDITION 1
// if (broken syntax) must stay opaque
layout(location=0) out vec4 colour;
void main() {
    int i = 2;
    float n = 1.0;
    uint u = 0u;
    if (n) { colour = vec4(1.0); }
    if (i++, n) { colour += vec4(0.1); }
    while (i) { --i; }
    while (bool again = i++ < 1) { n += 1.0; }
    for (i = 0; bool again = i < 1; ++i) { n += 1.0; }
    do { u++; } while (0);
    for (i = 2; i; --i) { n += 1.0; }
    for (;;) { break; }
    if (MACRO_CONDITION) { colour += vec4(n); }
    if (u != 0u) { colour.a = 1.0; }
}
)";
        EXPECT_NE(compiler.compileLinked(Shader::SpirvTarget::Vulkan14, vertex, fragment, "numeric").mError, "");
        const auto converted = withScalarConditions(fragment);
        EXPECT_NE(converted.find("// if (broken syntax) must stay opaque"), std::string::npos);
        const auto compiled = compiler.compileLinked(Shader::SpirvTarget::Vulkan14, vertex, converted, "numeric");
        EXPECT_EQ(compiled.mError, "");
        EXPECT_FALSE(compiled.mFragment.empty());
        const auto invalid = withScalarConditions("#version 450\nvoid main() { if (vec2(1.0)) {} }\n");
        EXPECT_NE(compiler.compileLinked(Shader::SpirvTarget::Vulkan14, vertex, invalid, "vector").mError, "");
    }

    TEST_F(FxDialect, reflected_block_offsets_match_the_layout)
    {
        const std::unique_ptr<Technique> technique = compile("mixed");
        const UniformLayout layout = uniformLayout(technique->getUniformMap());
        const std::string source = technique->getPasses()[0]->getVulkanSource(*technique, osg::Shader::FRAGMENT);

        // Keeps glslang initialised.
        const Shader::SpirvCompiler compiler;
        glslang::TShader shader(EShLangFragment);
        const char* text = source.c_str();
        shader.setStrings(&text, 1);
        shader.setEnvInput(glslang::EShSourceGlsl, EShLangFragment, glslang::EShClientVulkan, 100);
        shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
        shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
        shader.setAutoMapLocations(true);
        const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        ASSERT_TRUE(shader.parse(GetDefaultResources(), 450, false, messages)) << shader.getInfoLog();
        glslang::TProgram program;
        program.addShader(&shader);
        ASSERT_TRUE(program.link(messages)) << program.getInfoLog();
        ASSERT_TRUE(program.buildReflection(EShReflectionAllBlockVariables));

        std::map<std::string, std::uint32_t> reflected;
        for (int index = 0; index < program.getNumUniformVariables(); ++index)
        {
            const glslang::TObjectReflection& uniform = program.getUniform(index);
            if (uniform.index >= 0 && program.getUniformBlock(uniform.index).name == "_omw_uniforms")
                reflected[uniform.name] = static_cast<std::uint32_t>(uniform.offset);
        }
        std::map<std::string, std::uint32_t> reported;
        for (const UniformSlot& slot : layout.mSlots)
            reported[technique->getUniformMap()[slot.mUniform]->mName] = slot.mOffset;
        EXPECT_EQ(reflected, reported);
    }
#endif
}
