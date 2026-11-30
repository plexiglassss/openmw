#include "shadertemplates.hpp"

#include <components/shader/materialmode.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcache.hpp>
#include <components/shader/spirvcompiler.hpp>

#include <components/testing/util.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <osg/GL>
#include <osg/Program>
#include <osg/Shader>
#include <osgViewer/Viewer>

#include <gtest/gtest.h>

namespace Shader
{
    struct ShaderManagerFixture
    {
        static std::unique_lock<std::mutex> lockSources(ShaderManager& manager)
        {
            return std::unique_lock<std::mutex>(manager.mMutex);
        }

        static std::unique_lock<std::mutex> lockTwins(ShaderManager& manager)
        {
            return std::unique_lock<std::mutex>(manager.mSpirvMutex);
        }

        static auto counts(ShaderManager& manager)
        {
            return std::tuple{ manager.mShaderTemplates.size(), manager.mShaders.size(), manager.mPrograms.size(),
                manager.mSpirvPrograms.size(), manager.mSpirvAliases.size() };
        }

        static void holdStage(ShaderManager& manager, std::uint64_t hash)
        {
            const std::lock_guard<std::mutex> lock(manager.mSpirvMutex);
            manager.mSpirvStages.insert(hash);
        }

        static void releaseStage(ShaderManager& manager, std::uint64_t hash)
        {
            const std::lock_guard<std::mutex> lock(manager.mSpirvMutex);
            manager.mSpirvStages.erase(hash);
            manager.mSpirvBuilt.notify_all();
        }

        static bool stagesEmpty(ShaderManager& manager)
        {
            const std::lock_guard<std::mutex> lock(manager.mSpirvMutex);
            return manager.mSpirvStages.empty();
        }

        static bool pending(ShaderManager& manager, const ShaderManager::SpirvRequest& request)
        {
            const std::lock_guard<std::mutex> lock(manager.mSpirvMutex);
            return manager.mSpirvBuilding.contains(request);
        }
    };
} // namespace Shader

namespace
{
    using namespace Shader;

    struct Fixture
    {
        ShaderManager mManager;

        Fixture(const std::filesystem::path& shaderDir, const std::filesystem::path& cacheDir)
        {
            mManager.setShaderPath(shaderDir);
            ShaderManager::DefineMap globals = TestingOpenMW::collectVulkanDefaults(shaderDir);
            mManager.setGlobalDefines(globals);
            mManager.setSpirvCache(cacheDir);
        }
    };

    std::string templateName(const TestingOpenMW::ShaderTemplate& entry)
    {
        std::string name = entry.mVertex;
        name.erase(name.rfind('.'));
        return name;
    }

    const char* shaderDir()
    {
        return std::getenv("OPENMW_TEST_SHADER_DIR");
    }

    std::shared_ptr<const SpirvProgram> templateTwin(ShaderManager& manager, const std::string& name,
        const ShaderManager::DefineMap& defines, ProgramCapability capabilities, SpirvTarget target, bool uber = true)
    {
        return manager.getSpirvProgram(
            ShaderManager::SpirvRequest{ name, defines, capabilities, MaterialMode::Bindless, target, false, uber });
    }

    TEST(SpirvProgram, compiles_both_stages_of_every_instanced_template)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        EXPECT_EQ(fixture.mManager.getGlobalDefines().at("reverseZ"), "0");
        for (const SpirvTarget target : { SpirvTarget::Vulkan14, SpirvTarget::Vulkan13 })
        {
            for (const TestingOpenMW::ShaderTemplate& entry : TestingOpenMW::shaderTemplates())
            {
                if (!hasCapability(entry.mCapabilities, ProgramCapability::Instanced))
                    continue;
                const std::string name = templateName(entry);
                const std::shared_ptr<const SpirvProgram> program
                    = templateTwin(fixture.mManager, name, entry.mDefines, entry.mCapabilities, target);
                ASSERT_NE(program, nullptr) << name;
                EXPECT_FALSE(program->mVertex.empty()) << name;
                EXPECT_FALSE(program->mFragment.empty()) << name;
                EXPECT_NE(program->mVertexHash, program->mFragmentHash) << name;
                EXPECT_EQ(program->mDefines.at("gpuInstanced"), "1") << name;
                EXPECT_EQ(program->mDefines.at("gpuBindlessBindings"), "1") << name;
                EXPECT_EQ(program->mDefines.at("legacyLightList"), "0") << name;
                EXPECT_EQ(program->mDefines.at("reverseZ"), "1") << name;
            }
        }
        EXPECT_EQ(fixture.mManager.getGlobalDefines().at("reverseZ"), "0");
    }

    TEST(SpirvProgram, keeps_one_program_per_key)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        const std::shared_ptr<const SpirvProgram> first = templateTwin(
            fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(first,
            templateTwin(
                fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14));
        EXPECT_NE(first,
            templateTwin(
                fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan13));
    }

    TEST(SpirvProgram, compiles_location_profiles_with_original_fallback_uvs)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        constexpr ProgramCapability capabilities = ProgramCapability::Instanced
            | ProgramCapability::ArrayMaterial | ProgramCapability::UberMaterial;
        for (const std::string name : { "objects", "bs/default" })
            for (const std::string force : { "0", "1" })
                for (const std::string uv : { "0", "2" })
                {
                    SCOPED_TRACE(name + " forcePPL=" + force + " fallbackUV=" + uv);
                    ShaderManager::DefineMap defines{
                        { "diffuseMap", "1" }, { "normalMap", "1" }, { "specularMap", "1" },
                        { "autoNormalMap", "1" }, { "autoSpecularMap", "1" },
                        { "fallbackNormalMap", "1" }, { "fallbackSpecularMap", "1" },
                        { "fallbackNormalMapUV", uv }, { "fallbackSpecularMapUV", uv },
                        { "fallbackNormalMapUnit", "6" }, { "fallbackSpecularMapUnit", "7" },
                        { "fallbackParallax", "1" }, { "fallbackReconstructNormalZ", "1" },
                        { "fallbackTangent", uv == "0" ? "0" : "1" },
                        { "locationProfileAvailable", "1" }, { "forcePPL", force },
                    };
                    const auto program = templateTwin(
                        fixture.mManager, name, defines, capabilities, SpirvTarget::Vulkan13);
                    ASSERT_NE(program, nullptr);
                    EXPECT_FALSE(program->mVertex.empty());
                    EXPECT_FALSE(program->mFragment.empty());
                    // The automatic maps may share an uber program. Their authored
                    // fallbacks keep the UV set from the NIF, not the spare sampler unit.
                    EXPECT_EQ(program->mDefines.at("fallbackNormalMapUV"), uv);
                    EXPECT_EQ(program->mDefines.at("fallbackSpecularMapUV"), uv);
                    EXPECT_EQ(program->mDefines.at("autoNormalMap"), "1");
                    EXPECT_EQ(program->mDefines.at("autoSpecularMap"), "1");
                    EXPECT_EQ(ShaderManager::readsUvSets(program->mDefines), uv != "0");
                }
    }

    TEST(SpirvProgram, shares_object_coordinates)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        auto entry = TestingOpenMW::shaderTemplates().front();
        entry.mDefines["darkMap"] = "1";
        entry.mDefines["darkMapUV"] = "1";
        const std::string name = templateName(entry);
        const auto first
            = templateTwin(fixture.mManager, name, entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14, false);
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(first->mDefines.at("gpuUber"), "1");
        EXPECT_EQ(first->mDefines.at("gpuUvSets"), "1");
        entry.mDefines["darkMapUV"] = "6";
        const auto second
            = templateTwin(fixture.mManager, name, entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14, false);
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(first->mVertexHash, second->mVertexHash);
        EXPECT_EQ(first->mFragmentHash, second->mFragmentHash);
        EXPECT_EQ(first->mFragment, second->mFragment);
        entry.mDefines["darkMapUV"] = "0";
        const auto single
            = templateTwin(fixture.mManager, name, entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14, false);
        ASSERT_NE(single, nullptr);
        EXPECT_EQ(single->mDefines.at("gpuUvSets"), "0");
        EXPECT_NE(first->mVertex, single->mVertex);
        // One UV set lets fragments reuse the diffuse coordinates.
        EXPECT_NE(first->mFragment, single->mFragment);
        entry.mDefines["darkMapUV"] = "7";
        EXPECT_FALSE(ShaderManager::objectUvMask(name, entry.mDefines));
    }

    TEST(SpirvProgram, replays_successful_requests)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib" / "request.vert") << "#version 450\nvoid main() { gl_Position = vec4(@tint); }\n";
        std::ofstream(root / "lib" / "request.frag") << "#version 450\nlayout(location=0) out vec4 colour;\n"
                                                        "layout(constant_id=4) const float value = 0.5;\n"
                                                        "void main() { colour = vec4(@tint + value); }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        const ShaderManager::SpirvRequest request{ "lib/request", { { "tint", "0.25" } }, ProgramCapability::Instanced,
            MaterialMode::Bindless, SpirvTarget::Vulkan13, false, false };
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        EXPECT_TRUE(manager.spirvPrograms().empty());
        const auto built = manager.getSpirvProgram(request);
        ASSERT_NE(built, nullptr);
        EXPECT_EQ(built->mFragmentConstants, 1u << 4);
        EXPECT_EQ(manager.findSpirvProgram(request), built);
        ShaderManager::SpirvRequest rejected = request;
        std::get<2>(rejected) = ProgramCapability::None;
        EXPECT_EQ(manager.getSpirvProgram(rejected), nullptr);
        EXPECT_EQ(manager.findSpirvProgram(rejected), nullptr);
        const auto requests = manager.spirvPrograms();
        ASSERT_EQ(requests.size(), 1u);
        EXPECT_EQ(requests.begin()->first, request);
        EXPECT_EQ(requests.begin()->second, built);

        ShaderManager replay;
        replay.setShaderPath(root);
        replay.setSpirvCache(root / "cache");
        const auto restored = replay.getSpirvProgram(requests.begin()->first);
        ASSERT_NE(restored, nullptr);
        EXPECT_TRUE(restored->mCacheHit);
        EXPECT_EQ(restored->mFragmentConstants, 1u << 4);
        EXPECT_EQ(restored->mVertexHash, built->mVertexHash);
        EXPECT_EQ(restored->mFragmentHash, built->mFragmentHash);
        EXPECT_EQ(restored->mVertex, built->mVertex);
        EXPECT_EQ(restored->mFragment, built->mFragment);
        EXPECT_EQ(replay.spirvPrograms().begin()->first, request);
    }

    TEST(SpirvProgram, finds_without_compile_waits)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib" / "pending.vert") << "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n";
        std::ofstream(root / "lib" / "pending.frag")
            << "#version 450\nlayout(location=0) out vec4 colour;\nvoid main() { "
               "colour = vec4(1.0); }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        ShaderManager::SpirvRequest request{ "lib/pending", { { "envMapUV", "1" } }, ProgramCapability::Instanced,
            MaterialMode::Bindless, SpirvTarget::Vulkan13, false, false };
        ASSERT_NE(manager.getSpirvProgram(request), nullptr);
        std::get<1>(request)["envMapUV"] = "2";
        std::future<std::shared_ptr<const SpirvProgram>> compile;
        std::future<std::shared_ptr<const SpirvProgram>> lookup;
        auto sources = ShaderManagerFixture::lockSources(manager);
        compile = std::async(std::launch::async, [&] { return manager.getSpirvProgram(request); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool pending = false;
        while (
            !(pending = ShaderManagerFixture::pending(manager, request)) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        lookup = std::async(std::launch::async, [&] { return manager.findSpirvProgram(request); });
        const bool immediate = lookup.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
        sources.unlock();
        EXPECT_TRUE(pending);
        EXPECT_TRUE(immediate);
        EXPECT_EQ(lookup.get(), nullptr);
        const auto built = compile.get();
        ASSERT_NE(built, nullptr);
        EXPECT_EQ(manager.findSpirvProgram(request), built);

        auto twins = ShaderManagerFixture::lockTwins(manager);
        lookup = std::async(std::launch::async, [&] { return manager.findSpirvProgram(request); });
        const bool waiting = lookup.wait_for(std::chrono::seconds(1)) == std::future_status::timeout;
        twins.unlock();
        EXPECT_TRUE(waiting);
        EXPECT_EQ(lookup.get(), built);
        EXPECT_EQ(manager.findSpirvProgram(request), built);
    }

    void writeEnvironmentShaders(const std::filesystem::path& root, const char* vertexValue = "0.0",
        const char* fragmentValue = "value()", const char* module = "lib/environment-module.frag")
    {
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib/environment.vert")
            << "#version 450\nvoid main() { gl_Position = vec4(" << vertexValue << "); }\n";
        std::ofstream(root / "lib/environment.frag")
            << "#version 450\nlayout(location=0) out vec4 colour;\nfloat value();\n"
            << "void main() { colour = vec4(" << fragmentValue << "); }\n@link \"" << module << "\"\n";
        std::ofstream(root / "lib/environment-module.frag") << "#version 450\nfloat value() { return 0.5; }\n";
    }

    ShaderManager::SpirvRequest environmentRequest()
    {
        return { "lib/environment",
            { { "envMap", "1" }, { "envMapUV", "1" }, { "normalMap", "1" }, { "normalMapUV", "1" } },
            ProgramCapability::Instanced | ProgramCapability::UberMaterial, MaterialMode::Bindless,
            SpirvTarget::Vulkan13, false, false };
    }

    TEST(SpirvProgram, aliases_unused_environment_units)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root);
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        auto request = environmentRequest();
        const auto built = manager.getSpirvProgram(request);
        ASSERT_NE(built, nullptr);
        EXPECT_EQ(built->mDefines.at("gpuUber"), "0");
        const auto counts = ShaderManagerFixture::counts(manager);
        const auto requests = manager.spirvPrograms();
        std::filesystem::remove_all(root / "lib");
        std::get<1>(request)["envMapUV"] = "9";
        EXPECT_EQ(manager.findSpirvProgram(request), built);
        EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
        EXPECT_EQ(manager.spirvPrograms(), requests);

        std::get<1>(request)["normalMapUV"] = "2";
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        std::get<1>(request)["normalMapUV"] = "1";
        std::get<1>(request)["particle"] = "1";
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
        std::get<1>(request).erase("particle");
        auto globals = manager.getGlobalDefines();
        globals["reverseZ"] = "1";
        manager.setGlobalDefines(globals);
        // Its sources read no global define.
        EXPECT_EQ(manager.findSpirvProgram(request), built);
    }

    TEST(SpirvProgram, keeps_twins_of_unread_global_defines)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root, "@lift");
        ShaderManager manager;
        manager.setShaderPath(root);
        ShaderManager::DefineMap globals{ { "lift", "0.0" }, { "other", "0" } };
        manager.setGlobalDefines(globals);
        manager.setSpirvCache(root / "cache");
        const auto request = environmentRequest();
        const auto program = manager.getSpirvProgram(request);
        ASSERT_NE(program, nullptr);
        const auto generation = manager.getDefineGeneration();
        globals["other"] = "1";
        manager.setGlobalDefines(globals);
        EXPECT_GT(manager.getDefineGeneration(), generation);
        EXPECT_FALSE(manager.twinChanged(*program, generation));
        EXPECT_EQ(manager.findSpirvProgram(request), program);
        globals["lift"] = "1.0";
        manager.setGlobalDefines(globals);
        EXPECT_TRUE(manager.twinChanged(*program, generation));
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        const auto rebuilt = manager.getSpirvProgram(request);
        ASSERT_NE(rebuilt, nullptr);
        EXPECT_NE(rebuilt->mVertexHash, program->mVertexHash);
        EXPECT_EQ(rebuilt->mFragmentHash, program->mFragmentHash);
    }

    TEST(SpirvProgram, keeps_unchanged_global_defines)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root);
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        const auto request = environmentRequest();
        const auto program = manager.getSpirvProgram(request);
        ASSERT_NE(program, nullptr);
        const auto generation = manager.getDefineGeneration();
        auto globals = manager.getGlobalDefines();
        manager.setGlobalDefines(globals);
        EXPECT_EQ(manager.getDefineGeneration(), generation);
        EXPECT_EQ(manager.findSpirvProgram(request), program);
    }

    TEST(SpirvProgram, rejects_environment_shader_overrides)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        for (const bool vertex : { false, true })
        {
            SCOPED_TRACE(vertex);
            writeEnvironmentShaders(root, vertex ? "@envMapUV" : "0.0", vertex ? "value()" : "@envMapUV");
            ShaderManager manager;
            manager.setShaderPath(root);
            manager.setSpirvCache(root / "cache");
            auto request = environmentRequest();
            ASSERT_NE(manager.getSpirvProgram(request), nullptr);
            const auto counts = ShaderManagerFixture::counts(manager);
            std::get<1>(request)["envMapUV"] = "9";
            EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
            EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
        }
    }

    TEST(SpirvProgram, preserves_environment_uber_choice)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root);
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        auto request = environmentRequest();
        std::get<1>(request)["normalMapUV"] = "0";
        const auto built = manager.getSpirvProgram(request);
        ASSERT_NE(built, nullptr);
        ASSERT_EQ(built->mDefines.at("gpuUber"), "0");
        const auto counts = ShaderManagerFixture::counts(manager);
        std::get<1>(request)["envMapUV"] = "0";
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
    }

    TEST(SpirvProgram, rejects_unprepared_alias_sources)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root, "0.0", "value()", "lib/environment@envMapUV.frag");
        for (const char* unit : { "1", "9" })
            std::ofstream(root / "lib" / (std::string("environment") + unit + ".frag"))
                << "#version 450\nfloat value() { return 0.5; }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        auto request = environmentRequest();
        ASSERT_NE(manager.getSpirvProgram(request), nullptr);
        const auto counts = ShaderManagerFixture::counts(manager);
        std::get<1>(request)["envMapUV"] = "9";
        EXPECT_EQ(manager.findSpirvProgram(request), nullptr);
        EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
    }

    TEST(SpirvProgram, aliases_after_source_writes)
    {
        const auto root = TestingOpenMW::currentTestDirPath();
        writeEnvironmentShaders(root);
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        auto request = environmentRequest();
        const auto built = manager.getSpirvProgram(request);
        ASSERT_NE(built, nullptr);
        std::get<1>(request)["envMapUV"] = "9";
        const auto counts = ShaderManagerFixture::counts(manager);
        std::future<std::shared_ptr<const SpirvProgram>> lookup;
        auto sources = ShaderManagerFixture::lockSources(manager);
        lookup = std::async(std::launch::async, [&] { return manager.findSpirvProgram(request); });
        const bool waiting = lookup.wait_for(std::chrono::seconds(1)) == std::future_status::timeout;
        sources.unlock();
        EXPECT_TRUE(waiting);
        EXPECT_EQ(lookup.get(), built);
        EXPECT_EQ(manager.findSpirvProgram(request), built);
        EXPECT_EQ(ShaderManagerFixture::counts(manager), counts);
    }

    TEST(SpirvProgram, compiles_each_twin_once_across_threads)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib" / "many.vert") << "#version 450\nvoid main() { gl_Position = vec4(@tint); }\n";
        std::ofstream(root / "lib" / "many.frag")
            << "#version 450\nlayout(location=0) out vec4 colour;\nvoid main() { colour = vec4(@tint); }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        constexpr std::size_t keys = 4;
        constexpr std::size_t threads = 8;
        std::vector<std::array<std::shared_ptr<const SpirvProgram>, keys>> results(threads);
        {
            std::vector<std::jthread> workers;
            workers.reserve(threads);
            for (std::size_t thread = 0; thread < threads; ++thread)
                workers.emplace_back([&, thread] {
                    // Each thread asks in another order.
                    for (std::size_t step = 0; step < keys; ++step)
                    {
                        const std::size_t key = (step + thread) % keys;
                        results[thread][key]
                            = templateTwin(manager, "lib/many", { { "tint", std::to_string(key + 1) + ".0" } },
                                ProgramCapability::Instanced, SpirvTarget::Vulkan13);
                    }
                });
        }
        for (std::size_t key = 0; key < keys; ++key)
        {
            ASSERT_NE(results[0][key], nullptr) << key;
            EXPECT_FALSE(results[0][key]->mFragment.empty()) << key;
            for (std::size_t thread = 1; thread < threads; ++thread)
                EXPECT_EQ(results[thread][key], results[0][key]) << thread << " " << key;
        }
        EXPECT_NE(results[0][0]->mFragmentHash, results[0][1]->mFragmentHash);
    }

    TEST(SpirvProgram, waits_for_shared_stages)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib" / "shared.vert") << "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n";
        std::ofstream(root / "lib" / "other.vert") << "#version 450\nvoid main() { gl_Position = vec4(1.0); }\n";
        for (const char* name : { "shared.frag", "other.frag" })
            std::ofstream(root / "lib" / name)
                << "#version 450\nlayout(location=0) out vec4 colour;\nvoid main() { colour = vec4(@tint); }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "warm");
        ShaderManager::SpirvRequest request{ "lib/shared", { { "tint", "0.5" } }, ProgramCapability::Instanced,
            MaterialMode::Bindless, SpirvTarget::Vulkan13, false, false };
        const auto warm = manager.getSpirvProgram(request);
        ASSERT_NE(warm, nullptr);
        manager.setSpirvCache(root / "cold");
        std::get<1>(request)["tint"] = "1.0";
        ShaderManagerFixture::holdStage(manager, warm->mVertexHash);
        auto shared = std::async(std::launch::async, [&] { return manager.getSpirvProgram(request); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ShaderManagerFixture::pending(manager, request) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        const bool waiting = shared.wait_for(std::chrono::seconds(1)) == std::future_status::timeout;
        auto other = std::async(std::launch::async, [&] {
            auto independent = request;
            std::get<0>(independent) = "lib/other";
            return manager.getSpirvProgram(independent);
        });
        const bool independent = other.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        ShaderManagerFixture::releaseStage(manager, warm->mVertexHash);
        EXPECT_TRUE(waiting);
        EXPECT_TRUE(independent);
        const auto built = shared.get();
        ASSERT_NE(built, nullptr);
        ASSERT_NE(other.get(), nullptr);
        EXPECT_EQ(built->mVertexHash, warm->mVertexHash);
        EXPECT_EQ(built->mVertex, warm->mVertex);
        EXPECT_NE(built->mFragmentHash, warm->mFragmentHash);
        EXPECT_TRUE(ShaderManagerFixture::stagesEmpty(manager));
    }

    TEST(SpirvProgram, retries_failed_stages)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        std::ofstream(root / "lib" / "failed.vert") << "#version 450\nvoid main() { unknownFunction(); }\n";
        std::ofstream(root / "lib" / "failed.frag")
            << "#version 450\nlayout(location=0) out vec4 colour;\nvoid main() { colour = vec4(@tint); }\n";
        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        for (const char* tint : { "0.5", "1.0" })
        {
            EXPECT_EQ(templateTwin(manager, "lib/failed", { { "tint", tint } }, ProgramCapability::Instanced,
                          SpirvTarget::Vulkan13),
                nullptr);
            EXPECT_TRUE(ShaderManagerFixture::stagesEmpty(manager));
        }
    }

    TEST(SpirvProgram, reloads_touched_includes)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(root / "lib");
        const auto write = [&](const char* name, const char* source, bool touched) {
            const std::filesystem::path path = root / "lib" / name;
            std::ofstream(path) << source;
            std::filesystem::last_write_time(path,
                touched ? std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1)
                        : std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
        };
        write("reload.vert", "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", false);
        write("reload.frag",
            "#version 450\n#include \"reload.glsl\"\nlayout(location=0) out vec4 colour;\n"
            "void main() { colour = vec4(value, @tint, 0.0, 1.0); }\n",
            false);
        write("reload.glsl", "const float value = 0.25;\n", false);

        ShaderManager manager;
        manager.setShaderPath(root);
        manager.setSpirvCache(root / "cache");
        const auto get = [&](const char* tint) {
            return templateTwin(
                manager, "lib/reload", { { "tint", tint } }, ProgramCapability::Instanced, SpirvTarget::Vulkan13);
        };
        const auto before = get("0.5");
        const auto other = get("1.0");
        ASSERT_NE(before, nullptr);
        ASSERT_NE(other, nullptr);
        EXPECT_EQ(before->mFragmentConstants, 0u);
        const std::uint64_t generation = manager.getDefineGeneration();
        osgViewer::Viewer viewer;
        unsigned int stops = 0;
        std::uint64_t stoppedGeneration = generation;
        const auto stop = [&] {
            ++stops;
            stoppedGeneration = manager.getDefineGeneration();
            EXPECT_NE(get("0.5"), nullptr);
        };
        manager.triggerShaderReload();
        manager.update(viewer, stop);
        EXPECT_EQ(manager.getDefineGeneration(), generation);
        EXPECT_EQ(get("0.5"), before);
        EXPECT_EQ(stops, 0u);
        write("reload.glsl", "const float value = 0.25;\n", true);
        manager.triggerShaderReload();
        manager.update(viewer, stop);
        EXPECT_EQ(manager.getDefineGeneration(), generation);
        EXPECT_EQ(get("0.5"), before);

        EXPECT_EQ(stops, 1u);
        EXPECT_EQ(stoppedGeneration, generation);
        write("reload.glsl", "layout(constant_id=3) const float value = 0.75;\n", true);
        manager.triggerShaderReload();
        EXPECT_THROW(manager.update(viewer, [] { throw std::runtime_error("Stop failed"); }), std::runtime_error);
        EXPECT_EQ(manager.getDefineGeneration(), generation);
        EXPECT_EQ(get("0.5"), before);
        manager.triggerShaderReload();
        manager.update(viewer, stop);
        EXPECT_EQ(stops, 2u);
        EXPECT_EQ(stoppedGeneration, generation);
        const auto after = get("0.5");
        const auto otherAfter = get("1.0");
        ASSERT_NE(after, nullptr);
        ASSERT_NE(otherAfter, nullptr);
        EXPECT_EQ(after->mFragmentConstants, 1u << 3);
        EXPECT_EQ(manager.getDefineGeneration(), generation + 1);
        EXPECT_EQ(after->mVertexHash, before->mVertexHash);
        EXPECT_NE(after->mFragmentHash, before->mFragmentHash);
        EXPECT_NE(otherAfter->mFragmentHash, other->mFragmentHash);
        const auto source = manager.getSpirvSource(*after, SpirvStage::Fragment);
        ASSERT_TRUE(source);
        EXPECT_NE(source->find("const float value = 0.75;"), std::string::npos);
        EXPECT_NE(source->find("vec4(value, 0.5,"), std::string::npos);
        const auto fresh = get("0.125");
        ASSERT_NE(fresh, nullptr);
        const auto freshSource = manager.getSpirvSource(*fresh, SpirvStage::Fragment);
        ASSERT_TRUE(freshSource);
        EXPECT_NE(freshSource->find("vec4(value, 0.125,"), std::string::npos);

        std::filesystem::last_write_time(
            root / "lib/reload.glsl", std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
        manager.triggerShaderReload();
        manager.update(viewer, stop);
        EXPECT_EQ(manager.getDefineGeneration(), generation + 1);
        EXPECT_EQ(get("0.5"), after);

        EXPECT_EQ(stops, 2u);
        write("reload.glsl", "const float value = @missing;\n", true);
        manager.triggerShaderReload();
        manager.update(viewer, stop);
        EXPECT_EQ(manager.getDefineGeneration(), generation + 1);
        EXPECT_EQ(get("0.5"), after);
        EXPECT_EQ(manager.getSpirvSource(*after, SpirvStage::Fragment), source);
        EXPECT_EQ(stops, 3u);
        EXPECT_EQ(stoppedGeneration, generation + 1);
    }

    TEST(SpirvProgram, follows_a_global_define_change)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        ASSERT_EQ(templateName(entry), "objects");
        const auto get = [&] {
            return templateTwin(
                fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
        };
        const std::shared_ptr<const SpirvProgram> before = get();
        ASSERT_NE(before, nullptr);

        // The settings window flips it at runtime.
        ShaderManager::DefineMap globals = fixture.mManager.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        fixture.mManager.setGlobalDefines(globals);
        const std::shared_ptr<const SpirvProgram> after = get();
        ASSERT_NE(after, nullptr);
        EXPECT_NE(after->mFragmentHash, before->mFragmentHash);
    }

    TEST(SpirvProgram, restores_gl_sources)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        const osg::ref_ptr<osg::Shader> shader = fixture.mManager.getShader(entry.mVertex, entry.mDefines);
        ASSERT_NE(shader, nullptr);
        ASSERT_TRUE(shader->getShaderSource().starts_with("#version 450"));

        ShaderManager::DefineMap globals = fixture.mManager.getGlobalDefines();
        globals["glslVersion"] = "120";
        fixture.mManager.setGlobalDefines(globals);
        EXPECT_TRUE(shader->getShaderSource().starts_with("#version 450"));

        fixture.mManager.setSpirvCache({});
        fixture.mManager.setGlobalDefines(globals);
        EXPECT_TRUE(shader->getShaderSource().starts_with("#version 120"));
        EXPECT_EQ(fixture.mManager.getShader(entry.mVertex, entry.mDefines), shader);
    }

    TEST(SpirvProgram, follows_an_opengl_detour)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        const std::filesystem::path cache = TestingOpenMW::currentTestDirPath();
        Fixture fixture(shaderDir(), cache);
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        const auto get = [&] {
            return templateTwin(
                fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
        };
        ASSERT_NE(get(), nullptr);

        // Vulkan, OpenGL, then two Vulkan entries with equal defines.
        ShaderManager::DefineMap vulkan = fixture.mManager.getGlobalDefines();
        ShaderManager::DefineMap opengl = vulkan;
        opengl["glslVersion"] = "120";
        fixture.mManager.setSpirvCache({});
        fixture.mManager.setGlobalDefines(opengl);
        fixture.mManager.setSpirvCache(cache);
        fixture.mManager.setGlobalDefines(vulkan);
        fixture.mManager.setSpirvCache({});
        fixture.mManager.setSpirvCache(cache);
        fixture.mManager.setGlobalDefines(vulkan);
        EXPECT_NE(get(), nullptr);
    }

    TEST(SpirvProgram, reads_the_second_session_from_the_cache)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        const std::filesystem::path cache = TestingOpenMW::currentTestDirPath();
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        {
            Fixture cold(shaderDir(), cache);
            const std::shared_ptr<const SpirvProgram> program = templateTwin(
                cold.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
            ASSERT_NE(program, nullptr);
            EXPECT_FALSE(program->mCacheHit);
        }
        Fixture warm(shaderDir(), cache);
        const std::shared_ptr<const SpirvProgram> program = templateTwin(
            warm.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
        ASSERT_NE(program, nullptr);
        EXPECT_TRUE(program->mCacheHit);
    }

    TEST(SpirvProgram, hashes_the_preprocessed_source)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        const std::string path = "compatibility/gpuscene_cull.comp";
        ShaderManager::DefineMap defines;
        defines["reverseZ"] = "1";
        const std::optional<std::string> plain = fixture.mManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE);
        ASSERT_TRUE(plain.has_value());

        const auto hash = [](const std::string& source) {
            return makeSpirvKey(SpirvStage::Compute, SpirvTarget::Vulkan14, source, getSpirvCompilerVersion()).mHash;
        };
        // The same bytes at another address agree.
        EXPECT_EQ(hash(*plain), hash(std::string(*plain)));

        std::string token = *plain;
        const std::size_t at = token.find("gl_GlobalInvocationID.x");
        ASSERT_NE(at, std::string::npos);
        token.replace(at, std::strlen("gl_GlobalInvocationID.x"), "gl_GlobalInvocationID.y");
        EXPECT_NE(hash(*plain), hash(token));

        // The capture variant leaves the normal source alone.
        defines["cullReason"] = "1";
        const std::optional<std::string> variant
            = fixture.mManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE);
        ASSERT_TRUE(variant.has_value());
        EXPECT_NE(hash(*plain), hash(*variant));
        defines["cullReason"] = "0";
        const std::optional<std::string> again = fixture.mManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE);
        ASSERT_TRUE(again.has_value());
        EXPECT_EQ(hash(*plain), hash(*again));
    }

    TEST(SpirvProgram, keeps_one_hash_across_sessions)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        const std::filesystem::path cache = TestingOpenMW::currentTestDirPath();
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        std::uint64_t vertex = 0;
        std::uint64_t fragment = 0;
        {
            Fixture cold(shaderDir(), cache);
            const std::shared_ptr<const SpirvProgram> program = templateTwin(
                cold.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
            ASSERT_NE(program, nullptr);
            ASSERT_FALSE(program->mCacheHit);
            vertex = program->mVertexHash;
            fragment = program->mFragmentHash;
        }
        Fixture warm(shaderDir(), cache);
        const std::shared_ptr<const SpirvProgram> program = templateTwin(
            warm.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan14);
        ASSERT_NE(program, nullptr);
        // A capture reads these to prove two arms drew the same programs.
        ASSERT_TRUE(program->mCacheHit);
        EXPECT_EQ(program->mVertexHash, vertex);
        EXPECT_EQ(program->mFragmentHash, fragment);
    }

    TEST(SpirvProgram, gives_back_the_source_it_compiled)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        const TestingOpenMW::ShaderTemplate& entry = TestingOpenMW::shaderTemplates().front();
        const std::shared_ptr<const SpirvProgram> program = templateTwin(
            fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, SpirvTarget::Vulkan13);
        ASSERT_NE(program, nullptr);
        for (const SpirvStage stage : { SpirvStage::Vertex, SpirvStage::Fragment })
        {
            const std::optional<std::string> source = fixture.mManager.getSpirvSource(*program, stage);
            ASSERT_TRUE(source.has_value());
            EXPECT_NE(source->find("void main"), std::string::npos);
            EXPECT_EQ(source->find("//"), std::string::npos);
            EXPECT_EQ(source->find("/*"), std::string::npos);
        }

        // Another target hashes otherwise, so the source is refused.
        SpirvProgram other = *program;
        other.mTarget = SpirvTarget::Vulkan14;
        EXPECT_FALSE(fixture.mManager.getSpirvSource(other, SpirvStage::Vertex).has_value());
    }

    TEST(SpirvProgram, shares_alpha_functions_coverage_reads_alike)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        TestingOpenMW::ShaderTemplate entry = TestingOpenMW::shaderTemplates().front();
        entry.mDefines["alphaToCoverage"] = "1";
        const std::string name = templateName(entry);
        for (const SpirvTarget target : { SpirvTarget::Vulkan12, SpirvTarget::Vulkan14 })
        {
            for (const auto& [merged, kept] : { std::pair(GL_GEQUAL, GL_GREATER), std::pair(GL_LEQUAL, GL_LESS) })
            {
                std::array<std::shared_ptr<const SpirvProgram>, 2> programs;
                std::array<std::vector<std::uint32_t>, 2> plain;
                for (std::size_t i = 0; i < 2; ++i)
                {
                    entry.mDefines["alphaFunc"] = std::to_string(i == 0 ? merged : kept);
                    programs[i] = templateTwin(fixture.mManager, name, entry.mDefines, entry.mCapabilities, target);
                    ASSERT_NE(programs[i], nullptr);
                    // Compiling the raw source checks the shader reads them alike.
                    const std::optional<std::string> source = fixture.mManager.getUnifiedSource(
                        name + ".frag", programs[i]->mDefines, osg::Shader::FRAGMENT);
                    ASSERT_TRUE(source.has_value());
                    auto code = fixture.mManager.compileSpirv(SpirvStage::Fragment, target, *source, name);
                    ASSERT_TRUE(code.has_value());
                    plain[i] = std::move(*code);
                }
                EXPECT_EQ(plain[0], plain[1]) << merged;
                EXPECT_EQ(programs[0]->mFragment, plain[0]) << merged;
                EXPECT_EQ(programs[0]->mFragmentCode, programs[1]->mFragmentCode) << merged;
                EXPECT_NE(programs[0]->mFragmentHash, programs[1]->mFragmentHash) << merged;
            }
        }
    }

    TEST(SpirvProgram, shares_fragment_spirv_across_water_sides)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        for (const std::string_view fragment : { "objects.frag", "bs/default.frag", "bs/nolighting.frag" })
        {
            const auto& templates = TestingOpenMW::shaderTemplates();
            const auto found = std::find_if(templates.begin(), templates.end(),
                [&](const TestingOpenMW::ShaderTemplate& entry) { return entry.mFragment == fragment; });
            ASSERT_NE(found, templates.end()) << fragment;
            TestingOpenMW::ShaderTemplate entry = *found;
            // Dithered statics skip the blended fade path.
            entry.mDefines["ditherFade"] = "1";
            for (const SpirvTarget target : { SpirvTarget::Vulkan12, SpirvTarget::Vulkan14 })
            {
                std::array<std::shared_ptr<const SpirvProgram>, 2> programs;
                for (std::size_t i = 0; i < 2; ++i)
                {
                    entry.mDefines["waterSide"] = i == 0 ? "0" : "1";
                    programs[i] = templateTwin(
                        fixture.mManager, templateName(entry), entry.mDefines, entry.mCapabilities, target);
                    ASSERT_NE(programs[i], nullptr) << fragment;
                }
                EXPECT_EQ(programs[0]->mFragment, programs[1]->mFragment) << fragment;
                EXPECT_EQ(programs[0]->mFragmentCode, programs[1]->mFragmentCode) << fragment;
                // The vertex stage clips each side.
                EXPECT_NE(programs[0]->mVertex, programs[1]->mVertex) << fragment;
            }
        }
    }

    TEST(SpirvProgram, strips_comments_and_keeps_lines)
    {
        EXPECT_EQ(stripComments("a;// one\n/* two\nthree */b\nc /**/d /**/\n"), "a;\n\nb\nc d\n");
        EXPECT_EQ(stripComments("x /* open"), "x ");
        EXPECT_EQ(stripComments("x// end"), "x");
    }

    TEST(SpirvProgram, refuses_a_template_without_the_capability)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        EXPECT_EQ(templateTwin(fixture.mManager, "gui", {}, ProgramCapability::None, SpirvTarget::Vulkan14), nullptr);
    }

    TEST(SpirvProgram, refuses_a_define_set_that_does_not_compile)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        ShaderManager::DefineMap defines = TestingOpenMW::shaderTemplates().front().mDefines;
        defines["diffuseMap"] = "1";
        // No vertex attribute carries this texture unit.
        defines["diffuseMapUV"] = "9";
        testing::internal::CaptureStdout();
        const std::shared_ptr<const SpirvProgram> program = templateTwin(fixture.mManager, "objects", defines,
            ProgramCapability::Instanced | ProgramCapability::ArrayMaterial | ProgramCapability::UberMaterial,
            SpirvTarget::Vulkan14, false);
        const std::string log = testing::internal::GetCapturedStdout();
        EXPECT_EQ(program, nullptr);
        EXPECT_NE(log.find("objects.vert"), std::string::npos) << log;
    }

    TEST(SpirvProgram, takes_fragment_defines_the_vertex_stage_lacks)
    {
        if (shaderDir() == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR is not set";

        Fixture fixture(shaderDir(), TestingOpenMW::currentTestDirPath());
        // The engine sets these per program, not globally.
        ShaderManager::DefineMap globals = fixture.mManager.getGlobalDefines();
        for (const char* name : { "alphaFunc", "alphaToCoverage", "adjustCoverage" })
            globals.erase(name);
        fixture.mManager.setGlobalDefines(globals);
        // OpenGL casting programs share one vertex shader without defines.
        const ShaderManager::DefineMap defines{ { "alphaFunc", std::to_string(GL_ALWAYS) }, { "alphaToCoverage", "0" },
            { "adjustCoverage", "1" }, { "useGPUShader4", "0" } };
        const osg::ref_ptr<osg::Program> program = fixture.mManager.getProgram(
            fixture.mManager.getShader("shadowcasting.vert"), fixture.mManager.getShader("shadowcasting.frag", defines),
            nullptr, {}, ProgramCapability::Instanced | ProgramCapability::ArrayMaterial);
        ASSERT_NE(program, nullptr);
        const osg::ref_ptr<osg::Program> instanced
            = fixture.mManager.getInstancedProgram(*program, MaterialMode::Bindless);
        ASSERT_NE(instanced, nullptr);
        const std::optional<ShaderManager::ProgramSource> source = fixture.mManager.describeProgram(*instanced);
        ASSERT_TRUE(source.has_value());
        EXPECT_EQ(source->mTemplate, "compatibility/shadowcasting");
        EXPECT_EQ(source->mCapabilities, ProgramCapability::Instanced | ProgramCapability::ArrayMaterial);
        for (const auto& [name, value] : defines)
            EXPECT_EQ(source->mDefines.at(name), value) << name;
        const ShaderManager::DefineMap state{ { "alphaFunc", std::to_string(GL_GREATER) }, { "adjustCoverage", "0" },
            { "depthOnly", "0" } };
        const auto request = fixture.mManager.describeSpirv(
            *instanced, MaterialMode::Bindless, SpirvTarget::Vulkan12, true, true, state);
        ASSERT_TRUE(request.has_value());
        EXPECT_EQ(std::get<0>(*request), "compatibility/shadowcasting");
        const ShaderManager::DefineMap& normalized = std::get<1>(*request);
        EXPECT_EQ(normalized.at("alphaToCoverage"), "0");
        EXPECT_EQ(normalized.at("adjustCoverage"), "0");
        EXPECT_EQ(normalized.at("alphaFunc"), std::to_string(GL_GREATER));
        EXPECT_EQ(normalized.at("depthOnly"), "1");
        EXPECT_EQ(normalized.at("depthAlpha"), "1");
        EXPECT_EQ(std::get<2>(*request), source->mCapabilities);
        EXPECT_EQ(std::get<3>(*request), MaterialMode::Bindless);
        EXPECT_EQ(std::get<4>(*request), SpirvTarget::Vulkan12);
        EXPECT_TRUE(std::get<5>(*request));
        EXPECT_FALSE(std::get<6>(*request));
        EXPECT_EQ(fixture.mManager.findSpirvProgram(*request), nullptr);
        EXPECT_TRUE(fixture.mManager.spirvPrograms().empty());
        const auto built = fixture.mManager.getSpirvProgram(
            *instanced, MaterialMode::Bindless, SpirvTarget::Vulkan12, true, true, state);
        ASSERT_NE(built, nullptr);
        EXPECT_EQ(fixture.mManager.findSpirvProgram(*request), built);
        const auto requests = fixture.mManager.spirvPrograms();
        ASSERT_EQ(requests.size(), 1u);
        EXPECT_EQ(requests.begin()->first, *request);
        EXPECT_EQ(requests.begin()->second, built);
        Fixture replay(shaderDir(), TestingOpenMW::currentTestDirPath());
        replay.mManager.setGlobalDefines(globals);
        const auto restored = replay.mManager.getSpirvProgram(*request);
        ASSERT_NE(restored, nullptr);
        EXPECT_TRUE(restored->mCacheHit);
        EXPECT_EQ(restored->mVertexHash, built->mVertexHash);
        EXPECT_EQ(restored->mFragmentHash, built->mFragmentHash);
        EXPECT_EQ(replay.mManager.spirvPrograms().begin()->first, *request);
    }
}
