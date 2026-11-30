#include "shadertemplates.hpp"

#include <components/diagnostics/identity.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/shader/materialmode.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/testing/util.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <osg/GraphicsContext>
#include <osg/Program>
#include <osg/Shader>
#include <osgViewer/GraphicsWindow>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#ifdef OSG_LIBRARY_STATIC
USE_GRAPHICSWINDOW()
#endif

namespace
{
    using namespace testing;
    using namespace Shader;

    constexpr std::string_view sBindlessRequire = "#extension GL_ARB_bindless_texture : require";
    constexpr std::string_view sVersion120 = "#version 120";
    constexpr ProgramCapability sMaterialCapabilities = ProgramCapability::Instanced | ProgramCapability::ArrayMaterial;
    constexpr ProgramCapability sObjectCapabilities = sMaterialCapabilities | ProgramCapability::UberMaterial;

    constexpr std::string_view sVertexTemplate
        = "#version 120\n"
          "#define INSTANCED @gpuInstanced\n"
          "#define LEGACY_BINDINGS @gpuLegacyBindings\n"
          "#define ARRAY_BINDINGS @gpuArrayBindings\n"
          "#define BINDLESS_BINDINGS @gpuBindlessBindings\n"
          "#define UBER @gpuUber\n"
          "#define PPL @forcePPL\n"
          "void main() { gl_Position = ftransform(); }\n";

    constexpr std::string_view sFragmentTemplate
        = "#version 120\n"
          "void main() { gl_FragColor = vec4(1.0); }\n";

    std::string shaderSource(const osg::Program& program, unsigned int index)
    {
        return program.getShader(index)->getShaderSource();
    }

    std::string programSource(const osg::Program& program)
    {
        std::string result;
        for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            result += shaderSource(program, i);
        return result;
    }

    std::string mainStageSource(const osg::Program& program, osg::Shader::Type type)
    {
        // The first shader of each type is its main; linked modules may follow
        // it before the other stage in the preserved host.
        for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            if (program.getShader(i)->getType() == type)
                return shaderSource(program, i);
        return {};
    }

    auto programStages(const osg::Program& program)
    {
        std::multiset<std::pair<osg::Shader::Type, std::string>> result;
        for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            result.emplace(program.getShader(i)->getType(), shaderSource(program, i));
        return result;
    }

    struct InstancedProgramTest : Test
    {
        ShaderManager mManager;

        InstancedProgramTest() { mManager.setShaderPath(TestingOpenMW::outputDir()); }

        static std::string writeTemplate(std::string_view suffix, std::string_view content)
        {
            const std::string name
                = "lib/" + std::string(UnitTest::GetInstance()->current_test_info()->name()) + std::string(suffix);
            const std::filesystem::path path = TestingOpenMW::outputFilePathWithSubDir(std::filesystem::path(name));
            std::ofstream stream(path);
            stream << content;
            stream.close();
            return name;
        }

        // Registers both shaders so twins resolve.
        osg::ref_ptr<osg::Program> buildProgram(std::string_view vertexSuffix, std::string_view fragmentSuffix,
            const ShaderManager::DefineMap& extra = {}, ProgramCapability capabilities = sMaterialCapabilities,
            const ShaderManager::SamplerBindingMap& samplers = {})
        {
            const std::string vertexName = writeTemplate(vertexSuffix, sVertexTemplate);
            const std::string fragmentName = writeTemplate(fragmentSuffix, sFragmentTemplate);
            ShaderManager::DefineMap defines = getDefaultDefines();
            for (const auto& [key, value] : extra)
                defines[key] = value;
            const osg::ref_ptr<osg::Shader> vertex = mManager.getShader(vertexName, defines);
            const osg::ref_ptr<osg::Shader> fragment = mManager.getShader(fragmentName, defines);
            if (vertex == nullptr || fragment == nullptr)
                return nullptr;
            return mManager.getProgram(vertex, fragment, nullptr, samplers, capabilities);
        }
    };

    TEST_F(InstancedProgramTest, modes_get_distinct_programs)
    {
        const osg::ref_ptr<osg::Program> program = buildProgram("_objects.vert", "_terrain.frag");
        ASSERT_TRUE(program);

        const osg::ref_ptr<osg::Program> legacy = mManager.getInstancedProgram(*program, MaterialMode::Legacy);
        const osg::ref_ptr<osg::Program> bindless = mManager.getInstancedProgram(*program, MaterialMode::Bindless);
        ASSERT_TRUE(legacy);
        ASSERT_TRUE(bindless);

        EXPECT_NE(legacy.get(), program.get());
        EXPECT_NE(legacy.get(), bindless.get());

        EXPECT_EQ(legacy.get(), mManager.getInstancedProgram(*program, MaterialMode::Legacy).get());
        EXPECT_EQ(bindless.get(), mManager.getInstancedProgram(*program, MaterialMode::Bindless).get());
    }

    TEST_F(InstancedProgramTest, twins_keep_version_120)
    {
        const osg::ref_ptr<osg::Program> program = buildProgram("_objects.vert", "_terrain.frag");
        ASSERT_TRUE(program);

        for (const MaterialMode mode : { MaterialMode::Legacy, MaterialMode::Bindless })
        {
            const osg::ref_ptr<osg::Program> twin = mManager.getInstancedProgram(*program, mode);
            ASSERT_TRUE(twin);
            EXPECT_THAT(shaderSource(*twin, 0), StartsWith(sVersion120));
            EXPECT_THAT(shaderSource(*twin, 1), StartsWith(sVersion120));
            EXPECT_THAT(programSource(*twin), Not(HasSubstr(sBindlessRequire)));
            EXPECT_THAT(programSource(*twin), Not(HasSubstr("GPU_MATERIAL_ARRAY")));
        }
    }

    TEST_F(InstancedProgramTest, modes_select_bindings)
    {
        const osg::ref_ptr<osg::Program> program = buildProgram("_objects.vert", "_terrain.frag");
        ASSERT_TRUE(program);

        EXPECT_THAT(shaderSource(*program, 0), HasSubstr("#define INSTANCED 0"));
        EXPECT_THAT(shaderSource(*program, 0), HasSubstr("#define LEGACY_BINDINGS 1"));

        const osg::ref_ptr<osg::Program> legacy = mManager.getInstancedProgram(*program, MaterialMode::Legacy);
        const osg::ref_ptr<osg::Program> bindless = mManager.getInstancedProgram(*program, MaterialMode::Bindless);
        ASSERT_TRUE(legacy);
        ASSERT_TRUE(bindless);

        for (const osg::Program* twin : { legacy.get(), bindless.get() })
        {
            EXPECT_THAT(shaderSource(*twin, 0), HasSubstr("#define INSTANCED 1"));
        }
        EXPECT_THAT(shaderSource(*legacy, 0), HasSubstr("#define LEGACY_BINDINGS 1"));
        EXPECT_THAT(shaderSource(*legacy, 0), HasSubstr("#define ARRAY_BINDINGS 0"));
        EXPECT_THAT(shaderSource(*legacy, 0), HasSubstr("#define BINDLESS_BINDINGS 0"));
        EXPECT_THAT(shaderSource(*bindless, 0), HasSubstr("#define LEGACY_BINDINGS 0"));
        EXPECT_THAT(shaderSource(*bindless, 0), HasSubstr("#define ARRAY_BINDINGS 0"));
        EXPECT_THAT(shaderSource(*bindless, 0), HasSubstr("#define BINDLESS_BINDINGS 1"));
    }

    TEST_F(InstancedProgramTest, no_capability_gets_no_twin)
    {
        const osg::ref_ptr<osg::Program> program
            = buildProgram("_particle.vert", "_terrain.frag", {}, ProgramCapability::None);
        ASSERT_TRUE(program);

        EXPECT_FALSE(mManager.getInstancedProgram(*program, MaterialMode::Legacy));
        EXPECT_FALSE(mManager.getInstancedProgram(*program, MaterialMode::Bindless));
    }

    TEST_F(InstancedProgramTest, uber_merges_map_sets)
    {
        const ShaderManager::DefineMap darkDefines = { { "diffuseMap", "1" }, { "darkMap", "1" }, { "parallax", "1" } };
        const ShaderManager::DefineMap detailDefines
            = { { "diffuseMap", "1" }, { "detailMap", "1" }, { "parallax", "1" } };
        const osg::ref_ptr<osg::Program> dark = buildProgram("_objects.vert", "_objects.frag", darkDefines,
            sObjectCapabilities, { { "diffuseMap", 0 }, { "darkMap", 1 }, { "shadowMap0", 7 } });
        const osg::ref_ptr<osg::Program> detail = buildProgram("_objects.vert", "_objects.frag", detailDefines,
            sObjectCapabilities, { { "diffuseMap", 0 }, { "detailMap", 1 }, { "shadowMap0", 7 } });
        ASSERT_TRUE(dark);
        ASSERT_TRUE(detail);
        EXPECT_NE(dark.get(), detail.get());

        const osg::ref_ptr<osg::Program> uber = mManager.getInstancedProgram(*dark, MaterialMode::Bindless);
        ASSERT_TRUE(uber);
        EXPECT_EQ(uber.get(), mManager.getInstancedProgram(*detail, MaterialMode::Bindless).get());
        EXPECT_THAT(shaderSource(*uber, 0), HasSubstr("#define UBER 1"));
        EXPECT_FALSE(mManager.getSamplerUnit(*uber, "diffuseMap"));
        EXPECT_FALSE(mManager.getSamplerUnit(*uber, "darkMap"));
        EXPECT_FALSE(mManager.getSamplerUnit(*uber, "detailMap"));
        EXPECT_EQ(mManager.getSamplerUnit(*uber, "shadowMap0"), 7);

        const osg::ref_ptr<osg::Program> legacy = mManager.getInstancedProgram(*dark, MaterialMode::Legacy);
        ASSERT_TRUE(legacy);
        EXPECT_NE(legacy.get(), mManager.getInstancedProgram(*detail, MaterialMode::Legacy).get());
        EXPECT_THAT(shaderSource(*legacy, 0), HasSubstr("#define UBER 0"));
        EXPECT_EQ(mManager.getSamplerUnit(*legacy, "darkMap"), 1);
    }

    TEST_F(InstancedProgramTest, bindless_keeps_shadow_bindings)
    {
        const osg::ref_ptr<osg::Program> first = buildProgram(
            "_objects.vert", "_objects.frag", {}, sObjectCapabilities, { { "diffuseMap", 0 }, { "shadowMap0", 6 } });
        const osg::ref_ptr<osg::Program> second = buildProgram(
            "_objects.vert", "_objects.frag", {}, sObjectCapabilities, { { "diffuseMap", 0 }, { "shadowMap0", 7 } });
        ASSERT_TRUE(first);
        ASSERT_TRUE(second);
        const osg::ref_ptr<osg::Program> firstTwin = mManager.getInstancedProgram(*first, MaterialMode::Bindless);
        const osg::ref_ptr<osg::Program> secondTwin = mManager.getInstancedProgram(*second, MaterialMode::Bindless);
        ASSERT_TRUE(firstTwin);
        ASSERT_TRUE(secondTwin);
        EXPECT_NE(firstTwin, secondTwin);
        EXPECT_EQ(mManager.getSamplerUnit(*firstTwin, "shadowMap0"), 6);
        EXPECT_EQ(mManager.getSamplerUnit(*secondTwin, "shadowMap0"), 7);
    }

    TEST_F(InstancedProgramTest, cache_keeps_capabilities)
    {
        const osg::ref_ptr<osg::Program> classic
            = buildProgram("_objects.vert", "_objects.frag", {}, ProgramCapability::None);
        const osg::ref_ptr<osg::Program> instanced = buildProgram("_objects.vert", "_objects.frag");
        ASSERT_TRUE(classic);
        ASSERT_TRUE(instanced);
        EXPECT_NE(classic, instanced);
        EXPECT_NE(classic->compare(*instanced), 0);
        EXPECT_FALSE(mManager.getInstancedProgram(*classic, MaterialMode::Bindless));
        EXPECT_TRUE(mManager.getInstancedProgram(*instanced, MaterialMode::Bindless));
    }

    TEST_F(InstancedProgramTest, own_uv_sets_skip_uber)
    {
        const ShaderManager::DefineMap secondSet = { { "diffuseMap", "1" }, { "darkMap", "1" }, { "darkMapUV", "1" } };
        const ShaderManager::DefineMap firstSet = { { "diffuseMap", "1" }, { "darkMap", "1" }, { "darkMapUV", "0" } };
        const osg::ref_ptr<osg::Program> second = buildProgram("_objects.vert", "_objects.frag", secondSet,
            sObjectCapabilities, { { "diffuseMap", 0 }, { "darkMap", 1 } });
        const osg::ref_ptr<osg::Program> first = buildProgram(
            "_objects.vert", "_objects.frag", firstSet, sObjectCapabilities, { { "diffuseMap", 0 }, { "darkMap", 1 } });
        ASSERT_TRUE(second);
        ASSERT_TRUE(first);
        const osg::ref_ptr<osg::Program> uber = mManager.getInstancedProgram(*second, MaterialMode::Bindless);
        const osg::ref_ptr<osg::Program> own
            = mManager.getInstancedProgram(*second, MaterialMode::Bindless, false, false);
        ASSERT_TRUE(uber);
        ASSERT_TRUE(own);
        EXPECT_NE(uber.get(), own.get());
        EXPECT_THAT(shaderSource(*own, 0), HasSubstr("#define UBER 0"));
        EXPECT_EQ(own.get(), mManager.getInstancedProgram(*second, MaterialMode::Bindless, false, false).get());
        // Materials on the first UV set keep the shared program.
        EXPECT_EQ(uber.get(), mManager.getInstancedProgram(*first, MaterialMode::Bindless, false, false).get());
    }

    TEST_F(InstancedProgramTest, uber_keeps_lighting_split)
    {
        // The visitor resolves forcePPL before twinning.
        const ShaderManager::DefineMap litDefines
            = { { "diffuseMap", "1" }, { "normalMap", "1" }, { "forcePPL", "1" } };
        const ShaderManager::DefineMap darkDefines = { { "diffuseMap", "1" }, { "darkMap", "1" } };
        const osg::ref_ptr<osg::Program> lit
            = buildProgram("_objects.vert", "_objects.frag", litDefines, sObjectCapabilities);
        const osg::ref_ptr<osg::Program> dark
            = buildProgram("_objects.vert", "_objects.frag", darkDefines, sObjectCapabilities);
        ASSERT_TRUE(lit);
        ASSERT_TRUE(dark);

        const osg::ref_ptr<osg::Program> litUber = mManager.getInstancedProgram(*lit, MaterialMode::Bindless);
        const osg::ref_ptr<osg::Program> darkUber = mManager.getInstancedProgram(*dark, MaterialMode::Bindless);
        ASSERT_TRUE(litUber);
        ASSERT_TRUE(darkUber);
        EXPECT_NE(litUber.get(), darkUber.get());
        EXPECT_THAT(shaderSource(*litUber, 0), HasSubstr("#define PPL 1"));
        EXPECT_THAT(shaderSource(*darkUber, 0), HasSubstr("#define PPL 0"));
    }

    // OPENMW_TEST_SHADER_DIR selects shipped templates.
    struct ShaderTemplateTest : Test
    {
        std::filesystem::path mDir;
        std::filesystem::path mDumpDir;
        ShaderManager mManager;

        void SetUp() override
        {
            const char* dir = std::getenv("OPENMW_TEST_SHADER_DIR");
            if (dir == nullptr)
                GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";
            mDir = dir;
            if (const char* dump = std::getenv("OPENMW_TEST_SHADER_DUMP_DIR"))
            {
                mDumpDir = dump;
                std::filesystem::create_directories(mDumpDir);
            }
            mManager.setShaderPath(mDir);
            ShaderManager::DefineMap globals = TestingOpenMW::collectShaderDefaults(mDir);
            mManager.setGlobalDefines(globals);
        }

        void dump(const std::string& label, const osg::Program& program) const
        {
            if (mDumpDir.empty())
                return;
            for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            {
                const osg::Shader* shader = program.getShader(i);
                const std::string stage = shader->getType() == osg::Shader::VERTEX ? "vert" : "frag";
                std::string name = label;
                name += '_';
                name += std::to_string(i);
                name += '.';
                name += stage;
                std::ofstream stream(mDumpDir / name);
                stream << shader->getShaderSource();
            }
        }

        static void expectVersion120(const std::string& source, const std::string& label)
        {
            EXPECT_THAT(source, StartsWith(sVersion120)) << label;
            const std::regex forbidden(
                "\\b(uint|uvec[234]|flat|sampler2DArray)\\b|layout\\s*\\(\\s*std430|sampler2D\\s*\\(");
            std::istringstream stream(source);
            std::string line;
            int vulkanDepth = 0;
            while (std::getline(stream, line))
            {
                if (line.starts_with("#if __VERSION__ >= 450"))
                    ++vulkanDepth;
                else if (vulkanDepth > 0)
                {
                    if (line.starts_with("#if"))
                        ++vulkanDepth;
                    else if (line.starts_with("#endif"))
                        --vulkanDepth;
                    else if (line.starts_with("#else") && vulkanDepth == 1)
                        vulkanDepth = 0;
                    continue;
                }
                // Macro bodies hold the other dialect.
                if (line.starts_with("#define"))
                    continue;
                EXPECT_FALSE(std::regex_search(line, forbidden)) << label << ": " << line;
            }
        }

        osg::ref_ptr<osg::Program> buildProgram(const std::string& vertexName, const std::string& fragmentName,
            const ShaderManager::DefineMap& defines, ProgramCapability capabilities)
        {
            const osg::ref_ptr<osg::Shader> vertex = mManager.getShader(vertexName, defines);
            const osg::ref_ptr<osg::Shader> fragment = mManager.getShader(fragmentName, defines);
            if (vertex == nullptr || fragment == nullptr)
                return nullptr;
            return mManager.getProgram(vertex, fragment, nullptr, {}, capabilities);
        }
    };

    TEST_F(ShaderTemplateTest, refreshes_caster_shader_families)
    {
        const std::string previous = Diagnostics::runtime().mRendererEntry;
        osg::ref_ptr<SceneUtil::MWShadowTechnique> technique = new SceneUtil::MWShadowTechnique;
        std::vector<std::multiset<std::pair<osg::Shader::Type, std::string>>> original;
        for (const char* entry : { "opengl", "vulkan 1.2", "opengl", "vulkan 1.4", "opengl" })
        {
            SCOPED_TRACE(entry);
            Diagnostics::runtime().mRendererEntry = entry;
            const bool vulkan = std::string_view(entry) != "opengl";
            auto defines
                = vulkan ? TestingOpenMW::collectVulkanDefaults(mDir) : TestingOpenMW::collectShaderDefaults(mDir);
            mManager.setGlobalDefines(defines);
            technique->setupCastingShader(mManager);
            const SceneUtil::CasterPrograms programs = technique->getCasterPrograms();
            const auto& plain = programs.mCasting;
            if (!vulkan)
            {
                for (std::size_t i = 0; i < plain.size(); ++i)
                {
                    EXPECT_NE(plain[i], nullptr) << i;
                    if (plain[i] == nullptr)
                        continue;
                    const auto source = programStages(*plain[i]);
                    if (original.size() < plain.size())
                        original.push_back(source);
                    else
                        EXPECT_EQ(source, original[i]) << i;
                }
                continue;
            }
            for (const auto* family :
                { &plain, &programs.mGrass, &programs.mBlocker, &programs.mColour, &programs.mGrassColour })
                for (std::size_t i = 0; i < family->size(); ++i)
                {
                    const auto& program = (*family)[i];
                    EXPECT_NE(program, nullptr) << i;
                    if (program == nullptr)
                        continue;
                    for (const auto mode : { MaterialMode::Legacy, MaterialMode::Bindless })
                        EXPECT_NE(mManager.getInstancedProgram(*program, mode), nullptr) << i;
                }
        }
        Diagnostics::runtime().mRendererEntry = previous;
    }

    TEST_F(ShaderTemplateTest, classic_alpha_compiles)
    {
        const osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
        traits->readDISPLAY();
        traits->setUndefinedScreenDetailsToDefaultScreen();
        traits->width = 8;
        traits->height = 8;
        traits->pbuffer = true;
        traits->doubleBuffer = false;
        const osg::ref_ptr<osg::GraphicsContext> context = osg::GraphicsContext::createGraphicsContext(traits);
        if (context == nullptr || !context->realize() || !context->makeCurrent())
            GTEST_SKIP() << "Offscreen GL context unavailable";
        osg::State& state = *context->getState();
        if (!osg::isGLExtensionSupported(state.getContextID(), "GL_EXT_gpu_shader4"))
            GTEST_SKIP() << "GL_EXT_gpu_shader4 unavailable";
        for (const char* gpuShader4 : { "0", "1" })
            for (const char* coverage : { "0", "1" })
                for (const char* name : { "objects", "terrain", "groundcover", "shadowcasting" })
                {
                    SCOPED_TRACE(std::string(name) + " gpuShader4=" + gpuShader4 + " coverage=" + coverage);
                    const ShaderManager::DefineMap defines = { { "diffuseMap", "1" }, { "diffuseMapUV", "0" },
                        { "useGPUShader4", gpuShader4 }, { "adjustCoverage", coverage }, { "alphaFunc", "516" } };
                    const osg::ref_ptr<osg::Program> program = buildProgram(
                        std::string(name) + ".vert", std::string(name) + ".frag", defines, sMaterialCapabilities);
                    ASSERT_TRUE(program);
                    dump(std::string(name) + "_classic_" + gpuShader4 + coverage, *program);
                    program->compileGLObjects(state);
                    const osg::Program::PerContextProgram* pcp = program->getPCP(state);
                    std::string log;
                    pcp->getInfoLog(log);
                    EXPECT_TRUE(pcp->isLinked()) << log;
                }
        mManager.releaseGLObjects(&state);
        context->releaseContext();
        context->close();
    }

    TEST_F(ShaderTemplateTest, sampler_units_reach_the_declaration)
    {
        const osg::ref_ptr<osg::Shader> shader = mManager.getShader(
            "compatibility/globalmap.frag", { { "diffuseMapUnit", "3" }, { "alphaMapUnit", "5" } });
        ASSERT_TRUE(shader);
        const std::string source = shader->getShaderSource();
        EXPECT_THAT(source, HasSubstr("#define osg_Sampler2D(name, unit) uniform sampler2D name;"));
        EXPECT_THAT(source, HasSubstr("osg_Sampler2D(diffuseMap, 3)"));
        EXPECT_THAT(source, HasSubstr("osg_Sampler2D(alphaMap, 5)"));
    }

    TEST_F(ShaderTemplateTest, parameters_go_through_the_block_macros)
    {
        const osg::ref_ptr<osg::Shader> shader = mManager.getShader("compatibility/outline.frag", {});
        ASSERT_TRUE(shader);
        const std::string source = shader->getShaderSource();
        EXPECT_THAT(source, HasSubstr("#define osg_Param(type, name) uniform type name;"));
        EXPECT_THAT(source, HasSubstr("osg_ParamsBegin(OutlineParams, 2, 24)"));
        EXPECT_THAT(source, HasSubstr("osg_Param(vec4, color)"));
        EXPECT_THAT(source, Not(HasSubstr("uniform vec4 color;")));
    }

    TEST_F(ShaderTemplateTest, scene_uniforms_come_from_one_block)
    {
        const osg::ref_ptr<osg::Shader> shader = mManager.getShader("compatibility/groundcover.vert", {});
        ASSERT_TRUE(shader);
        const std::string source = shader->getShaderSource();
        EXPECT_THAT(source, HasSubstr("osg_ParamsBegin(Scene, 0, 1)"));
        EXPECT_THAT(source, HasSubstr("osg_Param(mat4, osg_ViewMatrixInverse)"));
        EXPECT_THAT(source, Not(HasSubstr("uniform mat4 osg_ViewMatrixInverse;")));
    }

    TEST_F(ShaderTemplateTest, twins_link_bodies_and_keep_120_objects)
    {
        const std::vector<TestingOpenMW::ShaderTemplate>& templates = TestingOpenMW::shaderTemplates();
        for (std::size_t index = 0; index < templates.size(); ++index)
        {
            const TestingOpenMW::ShaderTemplate& entry = templates[index];
            // Templates without a capability have no twins.
            if (entry.mCapabilities == ProgramCapability::None)
                continue;
            const std::string stem = TestingOpenMW::shaderTemplateLabel(entry);
            const std::string label = stem + "_" + std::to_string(index);
            const osg::ref_ptr<osg::Program> classic
                = buildProgram(entry.mVertex, entry.mFragment, entry.mDefines, entry.mCapabilities);
            ASSERT_TRUE(classic) << label;
            dump(label + "_classic", *classic);
            expectVersion120(mainStageSource(*classic, osg::Shader::VERTEX), label + " classic vertex");
            expectVersion120(mainStageSource(*classic, osg::Shader::FRAGMENT), label + " classic fragment");
            EXPECT_THAT(programSource(*classic), Not(HasSubstr("#version 430"))) << label;

            for (const auto& [mode, modeName] :
                { std::make_pair(MaterialMode::Legacy, "legacy"), std::make_pair(MaterialMode::Bindless, "bindless") })
            {
                const osg::ref_ptr<osg::Program> twin = mManager.getInstancedProgram(*classic, mode);
                ASSERT_TRUE(twin) << label << ' ' << modeName;
                dump(label + "_" + modeName, *twin);
                expectVersion120(mainStageSource(*twin, osg::Shader::VERTEX), label + ' ' + modeName + " vertex");
                expectVersion120(mainStageSource(*twin, osg::Shader::FRAGMENT), label + ' ' + modeName + " fragment");
                EXPECT_THAT(programSource(*twin), HasSubstr("#version 430 compatibility")) << label << ' ' << modeName;
                EXPECT_THAT(programSource(*twin), HasSubstr("layout(std430, binding = 8)")) << label << ' ' << modeName;
                // Only fragment material bodies need the extension.
                const bool bindlessBody = mode == MaterialMode::Bindless;
                EXPECT_EQ(bindlessBody, programSource(*twin).find(sBindlessRequire) != std::string::npos)
                    << label << ' ' << modeName;
                EXPECT_EQ(bindlessBody,
                    programSource(*twin).find("#extension GL_NV_gpu_shader5 : require") != std::string::npos)
                    << label << ' ' << modeName;
                if (bindlessBody)
                {
                    EXPECT_THAT(programSource(*twin), HasSubstr("#extension GL_EXT_nonuniform_qualifier : require"));
                    EXPECT_THAT(programSource(*twin), HasSubstr("nonuniformEXT(sampler2D(handle))"));
                    EXPECT_THAT(programSource(*twin), HasSubstr("texture(GPU_SAMPLER(mapHandle(map)), uv)"));
                    EXPECT_THAT(programSource(*twin), HasSubstr("textureSize(GPU_SAMPLER(mapHandle(map)), 0)"));
                }
            }
        }
    }
}
