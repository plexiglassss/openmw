#include <components/diagnostics/identity.hpp>
#include <components/files/conversion.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/testing/util.hpp>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include <osgViewer/Viewer>

namespace
{
    using namespace testing;
    using namespace Shader;

    std::size_t countOf(const std::string& source, std::string_view text)
    {
        std::size_t count = 0;
        for (std::size_t pos = source.find(text); pos != std::string::npos; pos = source.find(text, pos + 1))
            ++count;
        return count;
    }

    struct ShaderManagerTest : Test
    {
        ShaderManager mManager;
        ShaderManager::DefineMap mDefines;

        ShaderManagerTest() { mManager.setShaderPath(TestingOpenMW::outputDir()); }

        template <class F>
        void withShaderFile(const std::string& content, F&& f)
        {
            withShaderFile("", content, std::forward<F>(f));
        }

        template <class F>
        void withShaderFile(const std::string& suffix, const std::string& content, F&& f)
        {
            auto subdir = std::filesystem::path("lib")
                / std::filesystem::path(
                    std::string(UnitTest::GetInstance()->current_test_info()->name()) + suffix + ".vert");
            auto path = TestingOpenMW::outputFilePathWithSubDir(subdir);
            {
                std::ofstream stream(path);
                stream << content;
                stream.close();
            }

            f(subdir);
        }

        // OPENMW_TEST_SHADER_DIR selects shipped templates.
        bool copyProfileFiles()
        {
            const char* dir = std::getenv("OPENMW_TEST_SHADER_DIR");
            if (dir == nullptr)
                return false;
            for (const char* name :
                { "profile.glsl", "profile_vertex.glsl", "profile_fragment.glsl", "profile_varyings.glsl" })
            {
                const std::filesystem::path subdir = std::filesystem::path("lib") / "core" / name;
                std::filesystem::copy_file(std::filesystem::path(dir) / subdir,
                    TestingOpenMW::outputFilePathWithSubDir(subdir), std::filesystem::copy_options::overwrite_existing);
            }
            return true;
        }

        std::string writeShaderFile(const std::string& suffix, const std::string& content)
        {
            std::string name;
            withShaderFile(
                suffix, content, [&](const std::filesystem::path& path) { name = Files::pathToUnicodeString(path); });
            return name;
        }
    };

    TEST_F(ShaderManagerTest, global_defines_invalidate_existing_compile_readiness)
    {
        ShaderManager::DefineMap defines{ { "value", "1" } };
        mManager.setGlobalDefines(defines);
        withShaderFile("const int value = @value;\n", [&](const std::filesystem::path& path) {
            auto shader = mManager.getShader(Files::pathToUnicodeString(path));
            ASSERT_TRUE(shader);
            auto revision = mManager.compileRevision();
            auto program = mManager.getProgram(shader, nullptr);
            EXPECT_EQ(mManager.compileRevision(), revision);
            defines["value"] = "2";
            mManager.setGlobalDefines(defines);
            EXPECT_GT(mManager.compileRevision(), revision);
            EXPECT_EQ(shader->getShaderSource(), "const int value = 2;\n");
            EXPECT_EQ(mManager.getProgram(shader, nullptr), program);
        });
    }

    TEST_F(ShaderManagerTest, graphics_release_and_template_changes_invalidate_compile_readiness)
    {
        auto revision = mManager.compileRevision();
        mManager.releaseGLObjects(nullptr);
        EXPECT_GT(mManager.compileRevision(), revision);
        revision = mManager.compileRevision();
        osg::ref_ptr<osg::Program> program = new osg::Program;
        mManager.setProgramTemplate(program);
        EXPECT_GT(mManager.compileRevision(), revision);
        revision = mManager.compileRevision();
        mManager.setShaderPath(TestingOpenMW::outputDir() / "different");
        EXPECT_GT(mManager.compileRevision(), revision);
    }

    TEST_F(ShaderManagerTest, hot_reload_invalidates_existing_compile_readiness)
    {
        withShaderFile("void original() {}\n", [&](const std::filesystem::path& path) {
            auto shader = mManager.getShader(Files::pathToUnicodeString(path));
            ASSERT_TRUE(shader);
            const auto revision = mManager.compileRevision();
            const auto absolute = TestingOpenMW::outputDir() / path;
            {
                std::ofstream stream(absolute);
                stream << "void changed() {}\n";
            }
            // Ensure a new timestamp even on filesystems with coarse resolution.
            std::filesystem::last_write_time(absolute,
                std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));
            osgViewer::Viewer viewer;
            viewer.setThreadingModel(osgViewer::Viewer::SingleThreaded);
            mManager.triggerShaderReload();
            mManager.update(viewer);
            EXPECT_GT(mManager.compileRevision(), revision);
            EXPECT_EQ(shader->getShaderSource(), "void changed() {}\n");
            const auto after = mManager.compileRevision();
            mManager.update(viewer);
            EXPECT_EQ(mManager.compileRevision(), after);
        });
    }

    TEST_F(ShaderManagerTest, get_program_with_null_vertex_shader_does_not_dereference)
    {
        osg::ref_ptr<osg::Shader> fragment = new osg::Shader(osg::Shader::FRAGMENT);
        fragment->setShaderSource("#version 120\nvoid main() {}\n");

        EXPECT_NO_THROW({
            const osg::ref_ptr<osg::Program> program = mManager.getProgram(nullptr, fragment, nullptr, {});
            EXPECT_TRUE(program);
        });
    }

    TEST(ShaderDefines, ignores_falloff_under_vulkan)
    {
        const std::string entry = Diagnostics::runtime().mRendererEntry;
        const bool falloff = Settings::shaders().mClassicFalloff;
        Settings::shaders().mClassicFalloff.set(true);
        Diagnostics::runtime().mRendererEntry = "vulkan 1.4";
        EXPECT_EQ(classicFalloffDefine(), "0");
        Diagnostics::runtime().mRendererEntry = "opengl";
        EXPECT_EQ(classicFalloffDefine(), "1");
        Diagnostics::runtime().mRendererEntry = entry;
        Settings::shaders().mClassicFalloff.set(falloff);
    }

    TEST_F(ShaderManagerTest, reloads_without_baking_defines)
    {
        const std::string name = writeShaderFile("", "#version 120\nconst float value = @value;\n");
        const auto shader = mManager.getShader(name, { { "value", "0.25" } });
        ASSERT_TRUE(shader);
        const std::filesystem::path path = TestingOpenMW::outputDir() / name;
        std::ofstream(path) << "#version 120\nconst float value = 2.0 * @value;\n";
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));
        osgViewer::Viewer viewer;
        mManager.triggerShaderReload();
        mManager.update(viewer);
        EXPECT_EQ(mManager.getShader(name, { { "value", "0.25" } }), shader);
        EXPECT_NE(shader->getShaderSource().find("2.0 * 0.25"), std::string::npos);
        const auto other = mManager.getShader(name, { { "value", "0.75" } });
        ASSERT_TRUE(other);
        EXPECT_NE(other->getShaderSource().find("2.0 * 0.75"), std::string::npos);
    }

    TEST_F(ShaderManagerTest, accepts_single_shader)
    {
        const osg::ref_ptr<osg::Shader> shader
            = new osg::Shader(osg::Shader::COMPUTE, "#version 430\nvoid main() {}\n");
        const osg::ref_ptr<osg::Program> program = mManager.getProgram(nullptr, shader);
        ASSERT_TRUE(program);
        ASSERT_EQ(program->getNumShaders(), 1u);
        EXPECT_EQ(program->getShader(0), shader);
        EXPECT_EQ(mManager.getProgram(nullptr, shader), program);
    }

    TEST_F(ShaderManagerTest, get_shader_with_empty_content_should_succeed)
    {
        const std::string content;

        withShaderFile(content, [this](const std::filesystem::path& templateName) {
            EXPECT_TRUE(mManager.getShader(Files::pathToUnicodeString(templateName)));
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_not_change_source_without_template_parameters)
    {
        const std::string content
            = "#version 120\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            EXPECT_EQ(shader->getShaderSource(), content);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_includes_with_content)
    {
        const std::string content0 = "void foo() {}\n";

        withShaderFile("_0", content0, [&](const std::filesystem::path& templateName0) {
            const std::string content1 =
                "#include \"" + Files::pathToUnicodeString(templateName0) + "\"\n"
                "void bar() { foo() }\n";

            withShaderFile("_1", content1, [&](const std::filesystem::path& templateName1) {
                const std::string content2 =
                    "#version 120\n"
                    "#include \"" + Files::pathToUnicodeString(templateName1) + "\"\n"
                    "void main() { bar() }\n";

                withShaderFile(content2, [&](const std::filesystem::path& templateName2) {
                    const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName2), mDefines);
                    ASSERT_TRUE(shader);
                    const std::string expected
                        = "#version 120\n"
                          "#line 0 1\n"
                          "#line 0 2\n"
                          "void foo() {}\n"
                          "\n"
                          "#line 0 0\n"
                          "\n"
                          "void bar() { foo() }\n"
                          "\n"
                          "#line 1 0\n"
                          "\n"
                          "void main() { bar() }\n";
                    EXPECT_EQ(shader->getShaderSource(), expected);
                });
            });
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_defines)
    {
        const std::string content
            = "#version 120\n"
              "#define FLAG @flag\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["flag"] = "1";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "#define FLAG 1\n"
                  "void main() {}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_expand_loop)
    {
        const std::string content
            = "#version 120\n"
              "@foreach index @list\n"
              "    varying vec4 foo@index;\n"
              "@endforeach\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["list"] = "1,2,3";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "    varying vec4 foo1;\n"
                  "    varying vec4 foo2;\n"
                  "    varying vec4 foo3;\n"
                  "\n"
                  "#line 5\n"
                  "void main() {}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_loops_with_conditions)
    {
        const std::string content
            = "#version 120\n"
              "@foreach index @list\n"
              "    varying vec4 foo@index;\n"
              "@endforeach\n"
              "void main()\n"
              "{\n"
              "#ifdef BAR\n"
              "@foreach index @list\n"
              "    foo@index = vec4(1.0);\n"
              "@endforeach\n"
              "#elif BAZ\n"
              "@foreach index @list\n"
              "    foo@index = vec4(2.0);\n"
              "@endforeach\n"
              "#else\n"
              "@foreach index @list\n"
              "    foo@index = vec4(3.0);\n"
              "@endforeach\n"
              "#endif\n"
              "}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["list"] = "1,2,3";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "    varying vec4 foo1;\n"
                  "    varying vec4 foo2;\n"
                  "    varying vec4 foo3;\n"
                  "\n"
                  "#line 5\n"
                  "void main()\n"
                  "{\n"
                  "#ifdef BAR\n"
                  "    foo1 = vec4(1.0);\n"
                  "    foo2 = vec4(1.0);\n"
                  "    foo3 = vec4(1.0);\n"
                  "\n"
                  "#line 11\n"
                  "#elif BAZ\n"
                  "#line 12\n"
                  "    foo1 = vec4(2.0);\n"
                  "    foo2 = vec4(2.0);\n"
                  "    foo3 = vec4(2.0);\n"
                  "\n"
                  "#line 15\n"
                  "#else\n"
                  "#line 16\n"
                  "    foo1 = vec4(3.0);\n"
                  "    foo2 = vec4(3.0);\n"
                  "    foo3 = vec4(3.0);\n"
                  "\n"
                  "#line 19\n"
                  "#endif\n"
                  "#line 20\n"
                  "}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_fail_on_absent_template_parameters_in_single_line_comments)
    {
        const std::string content
            = "#version 120\n"
              "// #define FLAG @flag\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            EXPECT_FALSE(mManager.getShader(Files::pathToUnicodeString(templateName), mDefines));
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_fail_on_absent_template_parameter_in_multi_line_comments)
    {
        const std::string content
            = "#version 120\n"
              "/* #define FLAG @flag */\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            EXPECT_FALSE(mManager.getShader(Files::pathToUnicodeString(templateName), mDefines));
        });
    }

    TEST_F(ShaderManagerTest, profile_include_defines_vertex_builtins)
    {
        if (!copyProfileFiles())
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        const std::string content
            = "#version 120\n"
              "#include \"lib/core/profile_vertex.glsl\"\n"
              "void main() { gl_Position = osg_Vertex; }\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string source = shader->getShaderSource();
            EXPECT_EQ(countOf(source, "// clockwork profile begin"), 3u);
            EXPECT_EQ(countOf(source, "// clockwork profile end"), 3u);
            EXPECT_NE(source.find("#if __VERSION__ < 450"), std::string::npos);
            EXPECT_NE(source.find("#define osg_Vertex gl_Vertex"), std::string::npos);
            EXPECT_NE(source.find("#define osg_MultiTexCoord7 gl_MultiTexCoord7"), std::string::npos);
            EXPECT_NE(source.find("#define osg_ClipVertex(v) gl_ClipVertex = (v)"), std::string::npos);
            EXPECT_NE(source.find("#define osg_NormalMatrix gl_NormalMatrix"), std::string::npos);
        });
    }

    TEST_F(ShaderManagerTest, profile_include_guard_wraps_every_copy)
    {
        if (!copyProfileFiles())
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        const std::string content
            = "#version 120\n"
              "#include \"lib/core/profile_vertex.glsl\"\n"
              "#include \"lib/core/profile_vertex.glsl\"\n"
              "void main() { gl_Position = osg_Vertex; }\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string source = shader->getShaderSource();
            const std::size_t bodies = countOf(source, "#define osg_Vertex gl_Vertex");
            EXPECT_EQ(bodies, 2u);
            EXPECT_EQ(countOf(source, "#ifndef OPENMW_PROFILE_VERTEX_GLSL"), bodies);
            EXPECT_EQ(countOf(source, "#define OPENMW_PROFILE_VERTEX_GLSL"), bodies);
            EXPECT_EQ(countOf(source, "#ifndef OPENMW_PROFILE_GLSL"), bodies);
        });
    }

    TEST_F(ShaderManagerTest, unified_source_numbers_module_files_apart)
    {
        const std::string include = writeShaderFile("_inc", "void inc() {}\n");
        const std::string module
            = writeShaderFile("_mod", "#version 120\n#include \"" + include + "\"\nvoid mod() { inc(); }\n");
        const std::string vertexTemplate
            = writeShaderFile("_vert", "#version 120\n@link \"" + module + "\"\nvoid main() { mod(); }\n");

        const std::optional<std::string> vertex
            = mManager.getUnifiedSource(vertexTemplate, mDefines, osg::Shader::VERTEX);
        ASSERT_TRUE(vertex);
        // The module's include and its return stay in its range.
        EXPECT_NE(vertex->find("#line 0 1001\n"), std::string::npos) << *vertex;
        EXPECT_EQ(countOf(*vertex, " 1000\n"), 2u) << *vertex;
        EXPECT_EQ(countOf(*vertex, "#line 0 1\n"), 0u) << *vertex;
    }

    TEST_F(ShaderManagerTest, unified_source_appends_the_linked_modules)
    {
        const std::string vertexModule = writeShaderFile("_vmod", "#version 120\nvoid vmod() {}\n");
        const std::string fragmentModule = writeShaderFile("_fmod", "#version 120\nvoid fmod() {}\n");
        const std::string vertexTemplate
            = writeShaderFile("_vert", "#version 120\n@link \"" + vertexModule + "\"\nvoid main() { vmod(); }\n");
        const std::string fragmentTemplate
            = writeShaderFile("_frag", "#version 120\n@link \"" + fragmentModule + "\"\nvoid main() { fmod(); }\n");

        const std::optional<std::string> vertex
            = mManager.getUnifiedSource(vertexTemplate, mDefines, osg::Shader::VERTEX);
        ASSERT_TRUE(vertex);
        EXPECT_EQ(countOf(*vertex, "#version"), 1u);
        EXPECT_EQ(countOf(*vertex, "#line 1 1000"), 1u);
        EXPECT_LT(vertex->find("void main() { vmod(); }"), vertex->find("#line 1 1000"));
        EXPECT_LT(vertex->find("#line 1 1000"), vertex->find("void vmod() {}"));

        const std::optional<std::string> fragment
            = mManager.getUnifiedSource(fragmentTemplate, mDefines, osg::Shader::FRAGMENT);
        ASSERT_TRUE(fragment);
        EXPECT_EQ(countOf(*fragment, "#version"), 1u);
        EXPECT_NE(fragment->find("void fmod() {}"), std::string::npos);

        const osg::ref_ptr<osg::Shader> vertexShader
            = mManager.getShader(vertexTemplate, mDefines, osg::Shader::VERTEX);
        const osg::ref_ptr<osg::Shader> fragmentShader
            = mManager.getShader(fragmentTemplate, mDefines, osg::Shader::FRAGMENT);
        ASSERT_TRUE(vertexShader);
        ASSERT_TRUE(fragmentShader);
        const osg::ref_ptr<osg::Program> program = mManager.getProgram(vertexShader, fragmentShader);
        ASSERT_TRUE(program);
        ASSERT_EQ(program->getNumShaders(), 4u);
        // The preserved host attaches each main stage followed by its modules.
        EXPECT_EQ(program->getShader(0), vertexShader);
        EXPECT_EQ(program->getShader(1)->getShaderSource(), "#version 120\nvoid vmod() {}\n");
        EXPECT_EQ(program->getShader(2), fragmentShader);
        EXPECT_EQ(program->getShader(3)->getShaderSource(), "#version 120\nvoid fmod() {}\n");
    }

    TEST_F(ShaderManagerTest, unified_source_appends_a_shared_module_once)
    {
        const std::string module = writeShaderFile("_mod", "#version 120\nvoid mod() {}\n");
        const std::string header = writeShaderFile("_head", "@link \"" + module + "\"\n");
        const std::string templateName = writeShaderFile("_vert",
            "#version 120\n#include \"" + header + "\"\n#include \"" + header + "\"\nvoid main() { mod(); }\n");

        const std::optional<std::string> source
            = mManager.getUnifiedSource(templateName, mDefines, osg::Shader::VERTEX);
        ASSERT_TRUE(source);
        EXPECT_EQ(countOf(*source, "void mod() {}"), 1u);
    }
}
