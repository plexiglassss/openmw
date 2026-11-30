#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/scene/materialcatalog.hpp>
#include <apps/openmw/mwrender/clockwork/scene/modelreaders.hpp>

#include <components/bsa/bsafile.hpp>
#include <components/resource/bgsmfilemanager.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/niffilemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/serialization/binarywriter.hpp>
#include <components/settings/settings.hpp>
#include <components/shader/removedalphafunc.hpp>
#include <components/testing/util.hpp>
#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/filesystemarchive.hpp>
#include <components/vfs/manager.hpp>

#include <osg/BlendEquation>
#include <osg/BlendFunc>
#include <osg/ColorMaski>
#include <osg/CullFace>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/LineWidth>
#include <osg/PolygonMode>
#include <osg/PolygonOffset>
#include <osg/Stencil>

#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <thread>

namespace
{
    using namespace MWRender::Clockwork;

    TEST(MaterialModelReaderTest, DiscoveryDoesNotParseDummyResources)
    {
        struct Reader final : osgDB::ReaderWriter
        {
            mutable unsigned mReads = 0;
            mutable unsigned mFeatureProbes = 0;
            ReadResult readNode(const std::string&, const Options*) const override
            {
                ++mReads;
                return ReadResult::ERROR_IN_READING_FILE;
            }
            ReadResult readNode(std::istream&, const Options*) const override
            {
                ++mReads;
                return ReadResult::ERROR_IN_READING_FILE;
            }
            Features supportedFeatures() const override
            {
                ++mFeatureProbes;
                return FEATURE_READ_NODE;
            }
        };
        osgDB::Registry::ReaderWriterList registered;
        EXPECT_TRUE(materialModelCandidate("nif", registered));
        EXPECT_FALSE(materialModelCandidate("dae", registered));
        osg::ref_ptr<Reader> reader = new Reader;
        registered.push_back(reader);
        for (const std::string extension : { "osg", "osgt", "osgb", "osgx", "osg2", "dae" })
        {
            EXPECT_FALSE(materialModelCandidate(extension, registered));
            reader->supportsExtension(extension, "test model format");
            EXPECT_TRUE(materialModelCandidate(extension, registered));
        }
        reader->supportsExtension("jpg", "non-model format");
        EXPECT_FALSE(materialModelCandidate("jpg", registered));
        EXPECT_FALSE(materialModelCandidate("unknown", registered));
        EXPECT_EQ(reader->mReads, 0u);
        EXPECT_EQ(reader->mFeatureProbes, 0u);
    }

    TEST(MaterialModelReaderTest, SelectsOnlyExistingReferencedModelsAndAnimationVariants)
    {
        struct Unread final : VFS::File
        {
            mutable unsigned mReads = 0;
            Files::IStreamPtr open() override { ++mReads; throw std::runtime_error("unread broken mesh"); }
            std::filesystem::file_time_type getLastModified() const override { return {}; }
            std::string getStem() const override { return "unused"; }
            const std::filesystem::path& getSourcePath() const override { static const std::filesystem::path p; return p; }
        } broken;
        TestingOpenMW::VFSTestFile model("model"), animation("keyframes");
        auto vfs = TestingOpenMW::createTestVFS({
            { VFS::Path::Normalized("meshes/used.nif"), &model },
            { VFS::Path::Normalized("meshes/xused.nif"), &model },
            { VFS::Path::Normalized("meshes/xused.kf"), &animation },
            { VFS::Path::Normalized("meshes/used_sh.nif"), &model },
            { VFS::Path::Normalized("meshes/used_dist_2.nif"), &model },
            { VFS::Path::Normalized("meshes/used_lod.nif"), &model },
            { VFS::Path::Normalized("animations/used/bones.nif"), &model },
            { VFS::Path::Normalized("animations/xused/sub/bones.nif"), &model },
            { VFS::Path::Normalized("meshes/unused.nif"), &broken },
            { VFS::Path::Normalized("meshes/unused_sh.nif"), &broken },
            { VFS::Path::Normalized("meshes/used_dist_bad.nif"), &broken },
            { VFS::Path::Normalized("animations/unused/bones.nif"), &broken },
        });
        std::vector<VFS::Path::Normalized> roots{ VFS::Path::Normalized("meshes/used.nif"),
            VFS::Path::Normalized("meshes/used.nif"), VFS::Path::Normalized("meshes/missing.nif") };
        EXPECT_EQ(materialModelPaths(*vfs, roots, { { "nif", true } }),
            (std::vector<VFS::Path::Normalized>{ VFS::Path::Normalized("animations/used/bones.nif"),
                VFS::Path::Normalized("animations/xused/sub/bones.nif"),
                VFS::Path::Normalized("meshes/used.nif"), VFS::Path::Normalized("meshes/used_dist_2.nif"),
                VFS::Path::Normalized("meshes/used_lod.nif"), VFS::Path::Normalized("meshes/used_sh.nif"),
                VFS::Path::Normalized("meshes/xused.nif") }));
        EXPECT_EQ(broken.mReads, 0u);
        EXPECT_TRUE(materialModelPaths(*vfs, roots, { { "nif", false } }).empty());
    }

    MaterialStamps stampsOf(const VFS::Manager& vfs)
    {
        auto stamps = materialStamps(vfs);
        EXPECT_TRUE(stamps);
        return stamps ? std::move(*stamps) : MaterialStamps{};
    }

    class MaterialCatalogTest : public testing::Test
    {
    protected:
        std::filesystem::path mRoot;
        std::filesystem::path mPath;
        MaterialIdentity mIdentity{ 0x0123456789abcdef, 0xfedcba9876543210 };
        MaterialCatalog mCatalog;
        Settings::CategorySettingValueMap mSettings;

        void TearDown() override { Settings::Manager::mUserSettings = std::move(mSettings); }

        void SetUp() override
        {
            mSettings = Settings::Manager::mUserSettings;
            mRoot = TestingOpenMW::currentTestDirPath();
            std::filesystem::remove_all(mRoot);
            std::filesystem::create_directories(mRoot / "shaders");
            mPath = mRoot / "catalog.bin";
            std::ofstream(mRoot / "shaders/material.glsl") << "first";
            mCatalog.mPrograms.emplace_back("compatibility/objects",
                Shader::ShaderManager::DefineMap{ { "normalMap", "1" }, { "fragmentOnly", "vec3(1, 2, 3)\n" } },
                Shader::ProgramCapability::Instanced | Shader::ProgramCapability::UberMaterial,
                Shader::MaterialMode::Bindless, Shader::SpirvTarget::Vulkan12, true, false);
            mCatalog.mPrograms.emplace_back("compatibility/terrain", Shader::ShaderManager::DefineMap{},
                Shader::ProgramCapability::Instanced, Shader::MaterialMode::Legacy, Shader::SpirvTarget::Vulkan14,
                false, true);
            PipelineKey key;
            key.mVertex = 0xfedcba9876543210;
            key.mFragment = 0x0123456789abcdef;
            key.mColourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            key.mDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
            key.mNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            key.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            key.mOffsetFactor = 1.2345678f;
            key.mOffsetUnits = -12.75f;
            key.mBlend = true;
            key.mDepthWrite = false;
            key.mStencil = true;
            key.mStencilMask = 0x12345678;
            key.mStencilReference = 0xabcdef98;
            key.mDynamicFrontFace = true;
            key.mSamples = VK_SAMPLE_COUNT_8_BIT;
            key.mAlphaToCoverage = true;
            key.mFadeHoles = true;
            key.mLocalSlots = false;
            mCatalog.mPipelines.push_back({ key, 1 });
        }

        std::optional<MaterialIdentity> identity(const VFS::Manager& vfs,
            const Shader::ShaderManager::DefineMap& globals = {}, std::string_view configuration = "settings",
            const Vulkan::VulkanCaps& caps = {})
        {
            return materialIdentity(
                stampsOf(vfs), mRoot / "shaders", globals, Shader::SpirvTarget::Vulkan14, caps, configuration);
        }

        std::vector<char> readBytes()
        {
            std::ifstream stream(mPath, std::ios::binary);
            return { std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
        }

        void writeBytes(const std::vector<char>& bytes)
        {
            std::ofstream(mPath, std::ios::binary | std::ios::trunc).write(bytes.data(), bytes.size());
        }

        static void storeNumber(std::vector<char>& bytes, std::size_t offset, std::uint32_t value)
        {
            auto* first = reinterpret_cast<std::byte*>(bytes.data() + offset);
            Serialization::BinaryWriter writer(first, first + sizeof(value));
            writer(nullptr, value);
        }

        static void updateChecksum(std::vector<char>& bytes)
        {
            const auto checksum = static_cast<std::uint32_t>(crc32(crc32(0, nullptr, 0),
                reinterpret_cast<const Bytef*>(bytes.data() + 32), static_cast<uInt>(bytes.size() - 32)));
            storeNumber(bytes, 28, checksum);
        }
    };

    TEST_F(MaterialCatalogTest, PreservesRequestsAndKeys)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto loaded = readMaterialCatalog(mPath, mIdentity);
        ASSERT_TRUE(loaded);
        EXPECT_EQ(loaded->mPrograms, mCatalog.mPrograms);
        ASSERT_EQ(loaded->mPipelines.size(), mCatalog.mPipelines.size());
        EXPECT_EQ(loaded->mPipelines[0].mKey, mCatalog.mPipelines[0].mKey);
        EXPECT_EQ(loaded->mPipelines[0].mProgram, 1u);
        EXPECT_EQ(loaded->mPipelines[0].mKey.mLayout, VK_NULL_HANDLE);
        EXPECT_FALSE(readMaterialCatalog(mPath, MaterialIdentity{ 2, 3 }));

        mCatalog.mPipelines[0].mKey.mSamples = VK_SAMPLE_COUNT_1_BIT;
        mCatalog.mPipelines[0].mKey.mSlotOutput = true;
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto replaced = readMaterialCatalog(mPath, mIdentity);
        ASSERT_TRUE(replaced);
        EXPECT_EQ(replaced->mPipelines[0].mKey.mSamples, VK_SAMPLE_COUNT_1_BIT);
        EXPECT_EQ(replaced->mPipelines[0].mKey, mCatalog.mPipelines[0].mKey);
        EXPECT_TRUE(replaced->mPipelines[0].mKey.mSlotOutput);
    }

    TEST_F(MaterialCatalogTest, RejectsLiveLayouts)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
#if VK_USE_64_BIT_PTR_DEFINES
        mCatalog.mPipelines[0].mKey.mLayout = reinterpret_cast<VkPipelineLayout>(std::uintptr_t{ 1 });
#else
        mCatalog.mPipelines[0].mKey.mLayout = 1;
#endif
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto loaded = readMaterialCatalog(mPath, mIdentity);
        ASSERT_TRUE(loaded);
        EXPECT_EQ(loaded->mPipelines[0].mKey.mLayout, VK_NULL_HANDLE);
    }

    TEST_F(MaterialCatalogTest, RejectsBrokenFiles)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto original = readBytes();
        ASSERT_GT(original.size(), 36u);
        auto bytes = original;
        bytes.back() ^= 1;
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        bytes = original;
        storeNumber(bytes, bytes.size() - 4, 2);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        bytes = original;
        bytes[bytes.size() - 5] = 2;
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        bytes = original;
        storeNumber(bytes, 32, 65537);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        bytes = original;
        storeNumber(bytes, 4, 0xffffffff);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        writeBytes(std::vector<char>(original.begin(), original.end() - 1));
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));
        std::filesystem::resize_file(mPath, 64 * 1024 * 1024 + 1);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));
    }

    TEST_F(MaterialCatalogTest, TracksWinningSources)
    {
        const auto first = mRoot / "first";
        const auto second = mRoot / "second";
        std::filesystem::create_directories(first / "meshes");
        std::filesystem::create_directories(second / "meshes");
        std::ofstream(first / "meshes/shared.nif") << "same";
        std::ofstream(second / "meshes/shared.nif") << "same";
        std::filesystem::last_write_time(
            second / "meshes/shared.nif", std::filesystem::last_write_time(first / "meshes/shared.nif"));
        VFS::Manager vfs;
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(first));
        vfs.buildIndex();
        const auto before = identity(vfs);
        ASSERT_TRUE(before);
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(second));
        vfs.buildIndex();
        const auto after = identity(vfs);
        ASSERT_TRUE(after);
        EXPECT_NE(before, after);
    }

    TEST_F(MaterialCatalogTest, TracksArchiveChanges)
    {
        const auto path = mRoot / "content.bsa";
        {
            Bsa::BSAFile archive;
            archive.open(path);
            std::stringstream first("first");
            std::stringstream second("second");
            archive.addFile("meshes/first.nif", first);
            archive.addFile("meshes/second.nif", second);
        }
        VFS::Manager vfs;
        vfs.addArchive(VFS::makeBsaArchive(path, nullptr));
        vfs.buildIndex();
        const auto before = identity(vfs);
        ASSERT_TRUE(before);
        std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(2));
        const auto after = identity(vfs);
        ASSERT_TRUE(after);
        EXPECT_NE(before, after);
    }

    TEST_F(MaterialCatalogTest, TracksLooseFileStamps)
    {
        const auto data = mRoot / "data";
        const auto path = data / "meshes/model.nif";
        std::filesystem::create_directories(data / "meshes");
        std::ofstream(path) << "mesh";
        VFS::Manager vfs;
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(data));
        vfs.buildIndex();
        const auto before = identity(vfs);
        ASSERT_TRUE(before);
        const auto time = std::filesystem::last_write_time(path);
        std::filesystem::last_write_time(path, time + std::chrono::seconds(2));
        const auto touched = identity(vfs);
        ASSERT_TRUE(touched);
        EXPECT_NE(before, touched);
        std::ofstream(path) << "longer mesh";
        std::filesystem::last_write_time(path, time);
        const auto resized = identity(vfs);
        ASSERT_TRUE(resized);
        EXPECT_NE(before, resized);
        std::ofstream(path) << "mesh";
        std::filesystem::last_write_time(path, time);
        EXPECT_EQ(identity(vfs), before);
    }

    TEST_F(MaterialCatalogTest, StampsMatchSourceStamps)
    {
        const auto data = mRoot / "data";
        std::filesystem::create_directories(data / "meshes");
        for (int i = 0; i < 100; ++i)
            std::ofstream(data / std::format("meshes/model{}.nif", i)) << std::string(i, 'x');
        const auto archive = mRoot / "content.bsa";
        {
            Bsa::BSAFile bsa;
            bsa.open(archive);
            std::stringstream first("first");
            std::stringstream second("second");
            bsa.addFile("meshes/first.nif", first);
            bsa.addFile("meshes/second.nif", second);
        }
        VFS::Manager vfs;
        vfs.addArchive(VFS::makeBsaArchive(archive, nullptr));
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(data));
        vfs.buildIndex();
        const auto stamps = materialStamps(vfs);
        ASSERT_TRUE(stamps);
        ASSERT_EQ(stamps->size(), 102u);
        for (const auto& [name, stamp] : *stamps)
        {
            SCOPED_TRACE(name);
            EXPECT_EQ(materialSourceStamp(vfs, VFS::Path::Normalized(name)), stamp);
        }
    }

    TEST_F(MaterialCatalogTest, TracksAddedNormalMaps)
    {
        const auto data = mRoot / "data";
        std::filesystem::create_directories(data / "meshes");
        std::filesystem::create_directories(data / "textures");
        std::ofstream(data / "meshes/model.nif") << "mesh";
        std::ofstream(data / "textures/model.dds") << "diffuse";
        VFS::Manager vfs;
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(data));
        vfs.buildIndex();
        const auto before = identity(vfs);
        ASSERT_TRUE(before);
        std::ofstream(data / "textures/model_n.dds") << "normal";
        vfs.reset();
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(data));
        vfs.buildIndex();
        const auto after = identity(vfs);
        ASSERT_TRUE(after);
        EXPECT_NE(before, after);
    }

    TEST_F(MaterialCatalogTest, KeepsIndependentSettings)
    {
        const auto before = materialSettings();
        for (const Settings::CategorySetting& setting : {
                 Settings::CategorySetting{ "Fog", "distant land fog start" },
                 { "Fog", "distant land fog end" },
                 { "Fog", "distant underwater fog start" },
                 { "Fog", "distant underwater fog end" },
                 { "Fog", "distant interior fog start" },
                 { "Fog", "distant interior fog end" },
                 { "Fog", "volumetric fog glow radius" },
                 { "Fog", "first person carried glow" },
                 { "Fog", "meshless light shadows" },
                 { "Shaders", "ambient occlusion strength" },
                 { "Shaders", "upgrade resolution divisor" },
                 { "Shaders", "light radius multiplier" },
                 { "Shaders", "interior fill" },
                 { "Shaders", "carried light reach multiplier" },
                 { "Shadows", "indoor shadow floor margin" },
                 { "Shadows", "indoor shadow reach multiplier" },
                 { "Shadows", "local shadow source radius" },
                 { "Shadows", "carried light shadow source radius" },
                 { "Post Processing", "tone mapping exposure" },
                 { "Post Processing", "tone mapping desaturation threshold" },
                 { "Post Processing", "tone mapping desaturation rate" },
                 { "Post Processing", "tone mapping white point" },
                 { "Video", "gamma" },
                 { "Video", "contrast" },
                 { "Video", "framerate limit" },
                 { "Video", "vsync mode" },
                 { "Video", "window border" },
                 { "Video", "minimize on focus loss" },
                 { "Video", "screen" },
                 { "Video", "window mode" },
                 { "Video", "resolution x" },
                 { "Video", "resolution y" },
                 { "Camera", "field of view" },
                 { "Camera", "first person field of view" },
                 { "Sound", "volume" },
             })
        {
            SCOPED_TRACE(setting.first + ":" + setting.second);
            Settings::Manager::mUserSettings = mSettings;
            for (const char* value : { "1", "1.0", "2" })
            {
                Settings::Manager::mUserSettings[setting] = value;
                EXPECT_EQ(materialSettings(), before);
            }
        }
    }

    TEST_F(MaterialCatalogTest, TracksMaterialSettings)
    {
        for (const Settings::CategorySetting& setting : {
                 Settings::CategorySetting{ "Shaders", "auto use object normal maps" },
                 { "Fog", "radial fog" },
                 { "Post Processing", "tone mapping" },
                 { "Video", "antialiasing" },
                 { "Camera", "reverse z" },
                 { "Models", "skyatmosphere" },
                 { "Shaders", "indirect light" },
                 { "Shaders", "physical falloff cap" },
                 { "Fog", "volumetric fog interior glow" },
                 { "Shadows", "local shadow strength" },
                 { "Post Processing", "transparent postpass" },
                 { "Shaders", "surface relief" },
                 { "Shadows", "light fixture shadows" },
                 { "Post Processing", "enabled" },
             })
        {
            SCOPED_TRACE(setting.first + ":" + setting.second);
            const auto before = materialSettings();
            Settings::Manager::mUserSettings[setting] = "changed";
            EXPECT_NE(materialSettings(), before);
        }
    }

    TEST_F(MaterialCatalogTest, TracksShaderAndSettings)
    {
        const VFS::Manager vfs;
        const auto before = identity(vfs);
        ASSERT_TRUE(before);
        Vulkan::VulkanCaps caps;
        caps.mSamples = VK_SAMPLE_COUNT_4_BIT;
        for (const auto& changed :
            { identity(vfs, { { "normalMap", "1" } }), identity(vfs, { { "fogLights", "1" } }),
                identity(vfs, {}, "changed settings"), identity(vfs, {}, "settings", caps),
                materialIdentity(stampsOf(vfs), mRoot / "shaders", {}, Shader::SpirvTarget::Vulkan12, {}, "settings") })
        {
            ASSERT_TRUE(changed);
            EXPECT_NE(before, changed);
        }
        EXPECT_NE(identity(vfs, { { "sunVolume", "0" } }), identity(vfs, { { "sunVolume", "1" } }));
        const auto path = mRoot / "shaders/material.glsl";
        const auto time = std::filesystem::last_write_time(path);
        std::ofstream(path) << "other";
        std::filesystem::last_write_time(path, time);
        const auto after = identity(vfs);
        ASSERT_TRUE(after);
        EXPECT_NE(before, after);
    }
    class MaterialIndexTest : public MaterialCatalogTest
    {
    protected:
        VFS::Manager mVfs;
        MaterialIndex mIndex;

        void SetUp() override
        {
            MaterialCatalogTest::SetUp();
            std::filesystem::create_directories(mRoot / "data/meshes");
            std::filesystem::create_directories(mRoot / "data/textures");
            std::ofstream(mRoot / "data/meshes/first.nif") << "first";
            std::ofstream(mRoot / "data/meshes/second.nif") << "second";
            rebuild();
            MaterialDescription material;
            material.mSource
                = { "compatibility/objects", { { "normalMap", "0" } }, Shader::ProgramCapability::Instanced };
            material.mRecipe.mState = new osg::StateSet;
            material.mRecipe.mActor = true;
            mIndex.mMaterials.push_back(std::move(material));
            for (const char* name : { "meshes/first.nif", "meshes/second.nif" })
                addAsset(name);
        }

        void rebuild()
        {
            mVfs.reset();
            mVfs.addArchive(std::make_unique<VFS::FileSystemArchive>(mRoot / "data"));
            mVfs.buildIndex();
        }

        void addAsset(const char* name)
        {
            const auto stamp = materialSourceStamp(mVfs, VFS::Path::Normalized(name));
            ASSERT_TRUE(stamp);
            MaterialAsset asset;
            asset.mDependencies.emplace(name, *stamp);
            asset.mMaterials.push_back(0);
            mIndex.mAssets.emplace(std::pair{ std::string(name), false }, std::move(asset));
        }

        static bool hasAsset(const MaterialIndex& index, const char* name)
        {
            return index.mAssets.contains({ name, false });
        }
    };

    TEST_F(MaterialIndexTest, ReusesUnchangedAssets)
    {
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        ASSERT_EQ(loaded->mAssets.size(), 2u);
        EXPECT_TRUE(hasAsset(*loaded, "meshes/first.nif"));
        EXPECT_TRUE(hasAsset(*loaded, "meshes/second.nif"));
        ASSERT_EQ(loaded->mMaterials.size(), 1u);
        EXPECT_EQ(loaded->mMaterials[0].mSource.mDefines, mIndex.mMaterials[0].mSource.mDefines);
        EXPECT_TRUE(loaded->mMaterials[0].mRecipe.mActor);
    }

    TEST_F(MaterialIndexTest, RejectsOnlyChangedAssets)
    {
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        std::ofstream(mRoot / "data/meshes/first.nif") << "changed model";
        const auto changed = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(changed);
        EXPECT_FALSE(hasAsset(*changed, "meshes/first.nif"));
        EXPECT_TRUE(hasAsset(*changed, "meshes/second.nif"));
        std::filesystem::remove(mRoot / "data/meshes/first.nif");
        rebuild();
        const auto removed = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(removed);
        EXPECT_FALSE(hasAsset(*removed, "meshes/first.nif"));
        EXPECT_TRUE(hasAsset(*removed, "meshes/second.nif"));
    }

    TEST_F(MaterialIndexTest, RejectsTouchedAssets)
    {
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto path = mRoot / "data/meshes/first.nif";
        std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(2));
        const auto touched = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(touched);
        EXPECT_FALSE(hasAsset(*touched, "meshes/first.nif"));
        EXPECT_TRUE(hasAsset(*touched, "meshes/second.nif"));
    }

    TEST_F(MaterialIndexTest, RejectsChangedWinner)
    {
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto overridePath = mRoot / "override/meshes";
        std::filesystem::create_directories(overridePath);
        std::filesystem::copy_file(mRoot / "data/meshes/first.nif", overridePath / "first.nif");
        std::filesystem::last_write_time(
            overridePath / "first.nif", std::filesystem::last_write_time(mRoot / "data/meshes/first.nif"));
        mVfs.addArchive(std::make_unique<VFS::FileSystemArchive>(mRoot / "override"));
        mVfs.buildIndex();
        const auto loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        EXPECT_FALSE(hasAsset(*loaded, "meshes/first.nif"));
        EXPECT_TRUE(hasAsset(*loaded, "meshes/second.nif"));
    }

    TEST_F(MaterialIndexTest, TracksAbsentMaps)
    {
        for (const char* name : { "textures/first_n.dds", "textures/first_nh.dds", "textures/first_spec.dds" })
        {
            SCOPED_TRACE(name);
            auto& asset = mIndex.mAssets.at({ "meshes/first.nif", false });
            const VFS::Path::Normalized dependency(name);
            const auto absent = materialSourceStamp(mVfs, dependency);
            ASSERT_TRUE(absent);
            ASSERT_EQ(*absent, MaterialIdentity{});
            asset.mDependencies.insert_or_assign(name, *absent);
            ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
            auto loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
            ASSERT_TRUE(loaded);
            ASSERT_TRUE(hasAsset(*loaded, "meshes/first.nif"));
            std::ofstream(mRoot / "data" / name) << "map";
            rebuild();
            loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
            ASSERT_TRUE(loaded);
            EXPECT_FALSE(hasAsset(*loaded, "meshes/first.nif"));
            EXPECT_TRUE(hasAsset(*loaded, "meshes/second.nif"));
            const auto present = materialSourceStamp(mVfs, dependency);
            ASSERT_TRUE(present);
            asset.mDependencies.insert_or_assign(name, *present);
            ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
            loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
            ASSERT_TRUE(loaded);
            ASSERT_TRUE(hasAsset(*loaded, "meshes/first.nif"));
            std::filesystem::remove(mRoot / "data" / name);
            rebuild();
            loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
            ASSERT_TRUE(loaded);
            EXPECT_FALSE(hasAsset(*loaded, "meshes/first.nif"));
            EXPECT_TRUE(hasAsset(*loaded, "meshes/second.nif"));
            asset.mDependencies.erase(name);
        }
    }

    TEST_F(MaterialIndexTest, SeparatesPipelineInputs)
    {
        const auto discovery = materialRecipeIdentity("discovery settings", {});
        const auto pipeline = identity(mVfs);
        ASSERT_TRUE(pipeline);
        ASSERT_TRUE(writeMaterialIndex(mPath, discovery, mIndex));
        const auto catalogPath = mRoot / "pipelines.bin";
        ASSERT_TRUE(writeMaterialCatalog(catalogPath, *pipeline, mCatalog));
        Vulkan::VulkanCaps caps;
        caps.mSamples = VK_SAMPLE_COUNT_4_BIT;
        const auto changed = identity(mVfs, { { "fogLights", "1" } }, "changed settings", caps);
        ASSERT_TRUE(changed);
        EXPECT_FALSE(readMaterialCatalog(catalogPath, *changed));
        auto loaded = readMaterialIndex(mPath, discovery, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        EXPECT_EQ(loaded->mAssets.size(), 2u);
        std::ofstream(mRoot / "shaders/material.glsl") << "new shader";
        const auto shader = identity(mVfs);
        ASSERT_TRUE(shader);
        EXPECT_FALSE(readMaterialCatalog(catalogPath, *shader));
        loaded = readMaterialIndex(mPath, discovery, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        EXPECT_EQ(loaded->mAssets.size(), 2u);
        EXPECT_FALSE(readMaterialIndex(mPath, materialRecipeIdentity("changed discovery", {}), stampsOf(mVfs)));
        osg::ref_ptr<osg::StateSet> inherited = new osg::StateSet;
        const auto before = materialRecipeIdentity("discovery settings", { inherited });
        inherited->setDefine("ditherFade");
        EXPECT_NE(before, materialRecipeIdentity("discovery settings", { inherited }));
    }

    TEST_F(MaterialIndexTest, PreservesRecipeState)
    {
        auto& recipe = mIndex.mMaterials[0].mRecipe;
        recipe.mGrass = true;
        recipe.mSky = true;
        auto& state = *recipe.mState;
        state.setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA));
        state.setAttribute(new Shader::RemovedAlphaFunc(osg::AlphaFunc::GREATER, 0.5f), osg::StateAttribute::PROTECTED);
        state.setAttribute(new osg::BlendEquation(osg::BlendEquation::FUNC_SUBTRACT, osg::BlendEquation::RGBA_MAX));
        state.setAttribute(new osg::ColorMask(false, true, false, true));
        state.setAttribute(new osg::ColorMaski(1, true, false, true, false));
        state.setAttribute(new osg::CullFace(osg::CullFace::FRONT));
        state.setAttribute(new osg::Depth(osg::Depth::EQUAL, 0.25, 0.75, false));
        state.setAttribute(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
        osg::ref_ptr<osg::PolygonMode> polygon = new osg::PolygonMode;
        polygon->setMode(osg::PolygonMode::FRONT, osg::PolygonMode::LINE);
        polygon->setMode(osg::PolygonMode::BACK, osg::PolygonMode::POINT);
        state.setAttribute(polygon);
        state.setAttribute(new osg::PolygonOffset(-2.5f, 3.25f));
        osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
        stencil->setFunction(osg::Stencil::NOTEQUAL, 7, 0x12345678);
        stencil->setOperation(osg::Stencil::REPLACE, osg::Stencil::INCR_WRAP, osg::Stencil::DECR);
        stencil->setWriteMask(0xabcdef01);
        state.setAttribute(stencil);
        state.setMode(GL_STENCIL_TEST, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state.setDefine("customDefine", "body", osg::StateAttribute::PROTECTED);
        state.setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        state.setRenderBinDetails(17, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        state.setNestRenderBins(false);
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        ASSERT_EQ(loaded->mMaterials.size(), 1u);
        const auto& result = loaded->mMaterials[0].mRecipe;
        ASSERT_TRUE(result.mState);
        EXPECT_EQ(result.mState->compare(state, true), 0);
        EXPECT_EQ(result.mState->getRenderingHint(), state.getRenderingHint());
        EXPECT_EQ(result.mState->getNestRenderBins(), state.getNestRenderBins());
        EXPECT_TRUE(result.mActor);
        EXPECT_TRUE(result.mGrass);
        EXPECT_TRUE(result.mSky);
    }

    TEST_F(MaterialIndexTest, PreservesAutomaticDepth)
    {
        auto& state = *mIndex.mMaterials[0].mRecipe.mState;
        state.setAttribute(new SceneUtil::AutoDepth(osg::Depth::GREATER, 0.125, 0.75, false));
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto loaded = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(loaded);
        ASSERT_EQ(loaded->mMaterials.size(), 1u);
        const auto& restored = *loaded->mMaterials[0].mRecipe.mState;
        EXPECT_EQ(restored.compare(state, true), 0);
        const Shader::SpirvProgram program;
        EXPECT_EQ(pipelineKey(state, program, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT),
            pipelineKey(restored, program, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT));
    }

    TEST_F(MaterialIndexTest, SkipsExternalReaders)
    {
        std::ofstream(mRoot / "data/meshes/external.osgt") << "external reader";
        rebuild();
        addAsset("meshes/external.osgt");
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, mIndex));
        EXPECT_FALSE(std::filesystem::exists(mPath));
    }

    TEST_F(MaterialIndexTest, RejectsBrokenIndex)
    {
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto original = readBytes();
        auto bytes = original;
        bytes.back() ^= 1;
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, stampsOf(mVfs)));
        bytes = original;
        storeNumber(bytes, bytes.size() - 4, 1);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, stampsOf(mVfs)));
        bytes = original;
        storeNumber(bytes, 4, 0xffffffff);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, stampsOf(mVfs)));
        writeBytes(std::vector<char>(original.begin(), original.end() - 1));
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, stampsOf(mVfs)));
    }

    TEST_F(MaterialIndexTest, CapturesCachedLookups)
    {
        Resource::ImageManager images(&mVfs, 0);
        const VFS::Path::Normalized image("textures/missing.dds");
        const auto cached = images.getImage(image);
        VFS::FileDependencies dependencies(mVfs);
        EXPECT_EQ(images.getImage(image), cached);
        ASSERT_EQ(dependencies.mPaths.size(), 1u);
        EXPECT_TRUE(dependencies.mPaths.contains(image));
        EXPECT_TRUE(dependencies.mComplete);
    }

    TEST_F(MaterialIndexTest, CapturesCachedModels)
    {
        const std::string header = "NetImmerse File Format, Version 4.0.0.2\n";
        std::vector<char> bytes(header.begin(), header.end());
        bytes.resize(bytes.size() + 12);
        storeNumber(bytes, header.size(), 0x04000002);
        std::ofstream(mRoot / "data/meshes/first.nif", std::ios::binary).write(bytes.data(), bytes.size());
        Resource::NifFileManager models(&mVfs, nullptr);
        const VFS::Path::Normalized path("meshes/first.nif");
        const auto cached = models.get(path);
        ASSERT_TRUE(cached);
        VFS::FileDependencies dependencies(mVfs);
        EXPECT_EQ(models.get(path), cached);
        ASSERT_EQ(dependencies.mPaths.size(), 1u);
        EXPECT_TRUE(dependencies.mPaths.contains(path));
        EXPECT_TRUE(dependencies.mComplete);
    }

    TEST_F(MaterialIndexTest, RecordsFailedModels)
    {
        Resource::ResourceSystem resources(&mVfs, 0, nullptr);
        Resource::SceneManager& scenes = *resources.getSceneManager();
        const auto shaders = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders";
        scenes.setShaderPath(shaders);
        auto defines = TestingOpenMW::collectVulkanDefaults(shaders);
        scenes.getShaderManager().setGlobalDefines(defines);
        Resource::ImageManager headers(&mVfs, 0, true);
        // The scan loads the error marker before any model.
        ASSERT_TRUE(scenes.getErrorTemplate());
        // Not a NIF file, so the load falls back.
        const VFS::Path::Normalized model("meshes/first.nif");
        MaterialAsset asset;
        {
            VFS::FileDependencies dependencies(mVfs);
            ASSERT_TRUE(scenes.loadMaterialTemplate(model, headers));
            EXPECT_TRUE(dependencies.mComplete);
            ASSERT_EQ(dependencies.mPaths, std::set<VFS::Path::Normalized>{ model });
            const auto stamp = materialSourceStamp(mVfs, model);
            ASSERT_TRUE(stamp);
            asset.mDependencies.emplace(model.value(), *stamp);
        }
        asset.mMaterials.push_back(0);
        mIndex.mAssets.clear();
        mIndex.mAssets.emplace(std::pair{ std::string(model.value()), false }, std::move(asset));
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, mIndex));
        const auto reused = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(reused);
        EXPECT_TRUE(hasAsset(*reused, "meshes/first.nif"));
        std::ofstream(mRoot / "data/meshes/first.nif") << "changed model";
        const auto changed = readMaterialIndex(mPath, mIdentity, stampsOf(mVfs));
        ASSERT_TRUE(changed);
        EXPECT_FALSE(hasAsset(*changed, "meshes/first.nif"));
    }

    TEST_F(MaterialIndexTest, CapturesCachedMaterials)
    {
        std::filesystem::create_directories(mRoot / "data/materials");
        std::vector<char> bytes(1024);
        std::copy_n("BGSM", 4, bytes.begin());
        storeNumber(bytes, 4, 2);
        std::ofstream(mRoot / "data/materials/first.bgsm", std::ios::binary).write(bytes.data(), bytes.size());
        rebuild();
        Resource::BgsmFileManager materials(&mVfs, 0);
        const VFS::Path::Normalized path("materials/first.bgsm");
        const auto cached = materials.get(path);
        ASSERT_TRUE(cached);
        VFS::FileDependencies dependencies(mVfs);
        EXPECT_EQ(materials.get(path), cached);
        ASSERT_EQ(dependencies.mPaths.size(), 1u);
        EXPECT_TRUE(dependencies.mPaths.contains(path));
        EXPECT_TRUE(dependencies.mComplete);
    }

    TEST_F(MaterialIndexTest, BoundsCaptureLifetime)
    {
        const VFS::Path::Normalized first("meshes/first.nif");
        const VFS::Path::Normalized second("meshes/second.nif");
        const VFS::Path::Normalized missing("textures/first_n.dds");
        VFS::FileDependencies outer(mVfs);
        EXPECT_TRUE(mVfs.exists(first));
        {
            VFS::FileDependencies inner(mVfs);
            EXPECT_FALSE(mVfs.exists(missing));
            EXPECT_TRUE(inner.mPaths.contains(missing));
            EXPECT_FALSE(outer.mPaths.contains(missing));
        }
        std::thread other([&] { mVfs.exists(missing); });
        other.join();
        EXPECT_FALSE(outer.mPaths.contains(missing));
        EXPECT_TRUE(mVfs.find(second));
        EXPECT_TRUE(outer.mPaths.contains(second));
        EXPECT_TRUE(outer.mComplete);
        mVfs.discardDependencies();
        EXPECT_FALSE(outer.mComplete);
    }

    using Fingerprint = std::pair<std::size_t, std::uint32_t>;

    Fingerprint fingerprint(const std::vector<char>& bytes)
    {
        return { bytes.size(),
            static_cast<std::uint32_t>(crc32(
                crc32(0, nullptr, 0), reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size()))) };
    }

    template <class T>
    std::string bytesOf(T value)
    {
        std::string result(sizeof(T), '\0');
        auto* first = reinterpret_cast<std::byte*>(result.data());
        Serialization::BinaryWriter writer(first, first + sizeof(T));
        writer(nullptr, value);
        return result;
    }

    std::size_t replaceAll(std::vector<char>& bytes, std::string_view from, std::string_view to)
    {
        EXPECT_EQ(from.size(), to.size());
        std::size_t count = 0;
        for (auto it = std::search(bytes.begin(), bytes.end(), from.begin(), from.end()); it != bytes.end();
             it = std::search(it, bytes.end(), from.begin(), from.end()))
        {
            it = std::copy(to.begin(), to.end(), it);
            ++count;
        }
        return count;
    }

    osg::ref_ptr<osg::StateSet> fullState()
    {
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA));
        state->setAttribute(
            new Shader::RemovedAlphaFunc(osg::AlphaFunc::GREATER, 0.5f), osg::StateAttribute::PROTECTED);
        state->setAttribute(new osg::BlendEquation(osg::BlendEquation::FUNC_SUBTRACT, osg::BlendEquation::RGBA_MAX));
        state->setAttribute(new osg::ColorMask(false, true, false, true));
        state->setAttribute(new osg::ColorMaski(1, true, false, true, false));
        state->setAttribute(new osg::CullFace(osg::CullFace::FRONT));
        state->setAttribute(new osg::Depth(osg::Depth::EQUAL, 0.25, 0.75, false));
        state->setAttribute(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
        osg::ref_ptr<osg::PolygonMode> polygon = new osg::PolygonMode;
        polygon->setMode(osg::PolygonMode::FRONT, osg::PolygonMode::LINE);
        polygon->setMode(osg::PolygonMode::BACK, osg::PolygonMode::POINT);
        state->setAttribute(polygon);
        state->setAttribute(new osg::PolygonOffset(-2.5f, 3.25f));
        osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
        stencil->setFunction(osg::Stencil::NOTEQUAL, 7, 0x12345678);
        stencil->setOperation(osg::Stencil::REPLACE, osg::Stencil::INCR_WRAP, osg::Stencil::DECR);
        stencil->setWriteMask(0xabcdef01);
        state->setAttribute(stencil);
        state->setMode(GL_STENCIL_TEST, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        state->setDefine("customDefine", "body", osg::StateAttribute::PROTECTED);
        state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        state->setRenderBinDetails(17, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        state->setNestRenderBins(false);
        return state;
    }

    MaterialAsset modelAsset(const std::string& model, std::vector<std::uint32_t> materials)
    {
        MaterialAsset asset;
        asset.mDependencies.emplace(model, MaterialIdentity{ 1, 2 });
        asset.mMaterials = std::move(materials);
        return asset;
    }

    MaterialIndex fullIndex()
    {
        MaterialIndex index;
        MaterialDescription full;
        full.mSource = { "compatibility/objects", { { "normalMap", "1" }, { "fragmentOnly", "vec3(1)" } },
            Shader::ProgramCapability::Instanced | Shader::ProgramCapability::UberMaterial };
        full.mRecipe.mState = fullState();
        full.mRecipe.mActor = true;
        full.mRecipe.mSky = true;
        index.mMaterials.push_back(std::move(full));
        MaterialDescription automatic;
        automatic.mSource = { "compatibility/terrain", {}, Shader::ProgramCapability::None };
        automatic.mRecipe.mState = new osg::StateSet;
        automatic.mRecipe.mState->setAttribute(new SceneUtil::AutoDepth(osg::Depth::GREATER, 0.125, 0.75, false));
        automatic.mRecipe.mState->setAttribute(new osg::AlphaFunc(osg::AlphaFunc::LESS, 0.25f));
        automatic.mRecipe.mGrass = true;
        index.mMaterials.push_back(std::move(automatic));
        MaterialAsset first = modelAsset("meshes/a.nif", { 0, 1 });
        first.mDependencies.emplace("textures/a.dds", MaterialIdentity{});
        index.mAssets.emplace(std::pair{ std::string("meshes/a.nif"), false }, std::move(first));
        index.mAssets.emplace(std::pair{ std::string("meshes/a.nif"), true }, modelAsset("meshes/a.nif", { 1 }));
        return index;
    }

    const MaterialStamps sFullStamps{ { "meshes/a.nif", MaterialIdentity{ 1, 2 } },
        { "meshes/b.nif", MaterialIdentity{ 1, 2 } } };

    TEST_F(MaterialCatalogTest, KeepsCacheBytes)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        // Catalog v4 adds one mSlotOutput byte to this fixture's sole pipeline key.
        EXPECT_EQ(fingerprint(readBytes()), (Fingerprint{ 302, 0x6487a767 }));
        const MaterialIndex index = fullIndex();
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, index));
        const auto bytes = readBytes();
        EXPECT_EQ(fingerprint(bytes), (Fingerprint{ 753, 0xeb92ff97 }));
        const auto loaded = readMaterialIndex(mPath, mIdentity, sFullStamps);
        ASSERT_TRUE(loaded);
        ASSERT_EQ(loaded->mMaterials.size(), index.mMaterials.size());
        for (std::size_t i = 0; i < index.mMaterials.size(); ++i)
        {
            const auto& expected = index.mMaterials[i];
            const auto& actual = loaded->mMaterials[i];
            EXPECT_EQ(actual.mSource.mTemplate, expected.mSource.mTemplate);
            EXPECT_EQ(actual.mSource.mDefines, expected.mSource.mDefines);
            EXPECT_EQ(actual.mSource.mCapabilities, expected.mSource.mCapabilities);
            EXPECT_EQ(actual.mRecipe.mState->compare(*expected.mRecipe.mState, true), 0);
            EXPECT_EQ(std::tuple(actual.mRecipe.mActor, actual.mRecipe.mGrass, actual.mRecipe.mSky),
                std::tuple(expected.mRecipe.mActor, expected.mRecipe.mGrass, expected.mRecipe.mSky));
        }
        ASSERT_EQ(loaded->mAssets.size(), index.mAssets.size());
        for (const auto& [key, asset] : index.mAssets)
        {
            ASSERT_TRUE(loaded->mAssets.contains(key));
            EXPECT_EQ(loaded->mAssets.at(key).mDependencies, asset.mDependencies);
            EXPECT_EQ(loaded->mAssets.at(key).mMaterials, asset.mMaterials);
        }
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, *loaded));
        EXPECT_EQ(readBytes(), bytes);
        const osg::ref_ptr<osg::StateSet> inherited = fullState();
        EXPECT_EQ(materialRecipeIdentity("settings", { inherited.get() }),
            (MaterialIdentity{ 0xd61293b98f66aa41, 0xae843bcedffaf84e }));
    }

    TEST_F(MaterialCatalogTest, RejectsPriorVersion)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto original = readBytes();
        for (std::uint32_t version = 1; version < 4; ++version)
        {
            SCOPED_TRACE(version);
            auto bytes = original;
            storeNumber(bytes, 4, version);
            writeBytes(bytes);
            EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));
        }
    }

    TEST_F(MaterialCatalogTest, ReportsCacheWriteFailureWithoutReplacingValidCache)
    {
        std::string reason = "stale";
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, fullIndex(), &reason));
        EXPECT_TRUE(reason.empty());
        const auto original = readBytes();
        auto invalid = fullIndex();
        invalid.mMaterials[1].mRecipe.mState->setAttribute(
            new osg::PolygonOffset(std::numeric_limits<float>::infinity(), 0));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, invalid, &reason));
        EXPECT_FALSE(reason.empty());
        EXPECT_EQ(readBytes(), original);
        EXPECT_FALSE(writeMaterialIndex(mPath / "impossible.bin", mIdentity, fullIndex(), &reason));
        EXPECT_NE(reason.find("create cache directory:"), std::string::npos);
    }

    TEST_F(MaterialCatalogTest, RejectsNonFiniteNumbers)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto original = readBytes();
        for (const float number : { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity() })
        {
            auto bytes = original;
            ASSERT_EQ(replaceAll(bytes, bytesOf(1.2345678f), bytesOf(number)), 1u);
            updateChecksum(bytes);
            writeBytes(bytes);
            EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));
            auto catalog = mCatalog;
            catalog.mPipelines[0].mKey.mOffsetUnits = number;
            EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));
        }
        auto index = fullIndex();
        index.mMaterials[1].mRecipe.mState->setAttribute(
            new osg::PolygonOffset(std::numeric_limits<float>::infinity(), 0));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
        index = fullIndex();
        index.mMaterials[1].mRecipe.mState->setAttribute(
            new SceneUtil::AutoDepth(osg::Depth::LESS, std::numeric_limits<double>::quiet_NaN(), 1.0, true));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
    }

    TEST_F(MaterialCatalogTest, RejectsHeadersAndTails)
    {
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        const auto catalog = readBytes();
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, fullIndex()));
        const auto index = readBytes();
        const auto reads = [&](const std::vector<char>& bytes) {
            writeBytes(bytes);
            return bytes[3] == catalog[3] ? readMaterialCatalog(mPath, mIdentity).has_value()
                                          : readMaterialIndex(mPath, mIdentity, sFullStamps).has_value();
        };
        for (const auto& original : { catalog, index })
        {
            EXPECT_TRUE(reads(original));
            for (const std::size_t offset : { std::size_t{ 0 }, std::size_t{ 8 } })
            {
                auto bytes = original;
                storeNumber(bytes, offset, 7);
                writeBytes(bytes);
                EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));
                EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));
            }
            auto bytes = original;
            bytes.push_back(0);
            updateChecksum(bytes);
            EXPECT_FALSE(reads(bytes));
            EXPECT_FALSE(reads(std::vector<char>(original.begin(), original.begin() + 31)));
        }
    }

    TEST_F(MaterialCatalogTest, RejectsDuplicateEntries)
    {
        std::get<1>(mCatalog.mPrograms[1]) = { { "defineA", "1" }, { "defineB", "2" } };
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, mCatalog));
        auto bytes = readBytes();
        ASSERT_EQ(replaceAll(bytes, "defineB", "defineA"), 1u);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialCatalog(mPath, mIdentity));

        auto index = fullIndex();
        index.mAssets.at({ "meshes/a.nif", false }).mDependencies.emplace("textures/b.dds", MaterialIdentity{});
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, index));
        bytes = readBytes();
        ASSERT_EQ(replaceAll(bytes, "textures/b.dds", "textures/a.dds"), 1u);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));

        // Only reused models count as duplicates.
        for (const bool current : { true, false })
        {
            index = fullIndex();
            auto asset = modelAsset("meshes/b.nif", { 0 });
            if (!current)
                asset.mDependencies.at("meshes/b.nif") = { 3, 4 };
            index.mAssets.emplace(std::pair{ std::string("meshes/b.nif"), false }, std::move(asset));
            ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, index));
            const auto loaded = readMaterialIndex(mPath, mIdentity, sFullStamps);
            ASSERT_TRUE(loaded);
            EXPECT_EQ(loaded->mAssets.size(), current ? 3u : 2u);
            bytes = readBytes();
            ASSERT_EQ(replaceAll(bytes, "meshes/b.nif", "meshes/a.nif"), 2u);
            updateChecksum(bytes);
            writeBytes(bytes);
            EXPECT_EQ(readMaterialIndex(mPath, mIdentity, sFullStamps).has_value(), !current);
        }
    }

    TEST_F(MaterialCatalogTest, RejectsInvalidRecords)
    {
        auto catalog = mCatalog;
        catalog.mPipelines[0].mProgram = 2;
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));
        catalog = mCatalog;
        std::get<0>(catalog.mPrograms[0]).clear();
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));

        auto index = fullIndex();
        index.mAssets.at({ "meshes/a.nif", true }).mMaterials.push_back(2);
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
        index = fullIndex();
        index.mMaterials[0].mRecipe.mState = nullptr;
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
        index = fullIndex();
        index.mAssets.emplace(std::pair{ std::string("Meshes/B.nif"), false }, modelAsset("Meshes/B.nif", { 0 }));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
        index = fullIndex();
        index.mAssets.emplace(std::pair{ std::string("meshes/b.nif"), false }, modelAsset("meshes/a.nif", { 0 }));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));

        // Writing keeps dependency names; reading checks them.
        index = fullIndex();
        index.mAssets.at({ "meshes/a.nif", false }).mDependencies.emplace("Textures\\B.dds", MaterialIdentity{});
        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, index));
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));

        ASSERT_TRUE(writeMaterialIndex(mPath, mIdentity, fullIndex()));
        const auto original = readBytes();
        auto bytes = original;
        const std::string_view model = "meshes/a.nif";
        const auto name = std::search(bytes.begin(), bytes.end(), model.begin(), model.end());
        ASSERT_NE(name, bytes.end());
        name[7] = 'c';
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));

        // ColorMaski: type, member 1, flags, then the indexed flag.
        const std::string indexed = bytesOf(osg::StateAttribute::COLORMASK) + bytesOf(1u) + bytesOf(0u);
        bytes = original;
        ASSERT_EQ(replaceAll(bytes, indexed + '\1', indexed + '\0'), 1u);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));
        bytes = original;
        ASSERT_EQ(replaceAll(bytes, indexed, bytesOf(osg::StateAttribute::LINEWIDTH) + bytesOf(1u) + bytesOf(0u)), 1u);
        updateChecksum(bytes);
        writeBytes(bytes);
        EXPECT_FALSE(readMaterialIndex(mPath, mIdentity, sFullStamps));
    }

    TEST_F(MaterialCatalogTest, RejectsOversizedRecords)
    {
        auto catalog = mCatalog;
        auto& defines = std::get<1>(catalog.mPrograms[1]);
        for (int i = 0; defines.size() <= 1024; ++i)
            defines.emplace(std::format("define{}", i), "1");
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));
        catalog = mCatalog;
        std::get<0>(catalog.mPrograms[1]) = std::string(65537, 'x');
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));
        std::get<0>(catalog.mPrograms[1]).pop_back();
        ASSERT_TRUE(writeMaterialCatalog(mPath, mIdentity, catalog));
        const auto program = catalog.mPrograms[1];
        catalog.mPrograms.resize(1025, program);
        EXPECT_FALSE(writeMaterialCatalog(mPath, mIdentity, catalog));
        const auto kept = readMaterialCatalog(mPath, mIdentity);
        ASSERT_TRUE(kept);
        EXPECT_EQ(kept->mPrograms.size(), 2u);

        auto index = fullIndex();
        auto& dependencies = index.mAssets.at({ "meshes/a.nif", false }).mDependencies;
        for (int i = 0; dependencies.size() <= 4096; ++i)
            dependencies.emplace(std::format("textures/{}.dds", i), MaterialIdentity{});
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
        index = fullIndex();
        index.mMaterials[1].mRecipe.mState->setAttribute(new osg::LineWidth(2));
        EXPECT_FALSE(writeMaterialIndex(mPath, mIdentity, index));
    }

} // namespace

#include <apps/openmw/mwrender/gpuscenekeys.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/attach.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/testing/util.hpp>
#include <components/vfs/manager.hpp>

#include <osg/AlphaFunc>
#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Program>
#include <osg/Texture2D>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <vector>

namespace
{
    struct FindRig : osg::NodeVisitor
    {
        FindRig() : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN) { setNodeMaskOverride(~0u); }
        void apply(osg::Drawable& drawable) override
        {
            if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
                mRig = rig;
        }
        SceneUtil::RigGeometry* mRig = nullptr;
    };

    osg::ref_ptr<osg::StateSet> effectiveState(osg::Node& drawable)
    {
        auto paths = drawable.getParentalNodePaths();
        EXPECT_EQ(paths.size(), 1u);
        if (paths.size() != 1)
            return new osg::StateSet;
        std::vector<const osg::StateSet*> states;
        for (const osg::Node* node : paths.front())
            if (node->getStateSet())
                states.push_back(node->getStateSet());
        // OSG's parental path ends at the queried node. Avoid duplicating it.
        if ((paths.front().empty() || paths.front().back() != &drawable) && drawable.getStateSet())
            states.push_back(drawable.getStateSet());
        return MWRender::mergeSurfaceState(states);
    }

    TEST(AttachmentShaderRegression, KeepsTheProgramAndInheritedMaterialAfterRealAttach)
    {
        const auto directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(directory / "compatibility");
        for (const char* extension : { ".vert", ".frag" })
            std::ofstream(directory / "compatibility" / (std::string("objects") + extension))
                << "#version 120\n// diffuse @diffuseMap @diffuseMapUV\nvoid main() {}\n";

        VFS::Manager vfs;
        Resource::ResourceSystem resources(&vfs, 0, nullptr);
        auto& scenes = *resources.getSceneManager();
        scenes.setShaderPath(directory);
        scenes.setRetainRigState(true);

        osg::ref_ptr<SceneUtil::Skeleton> source = new SceneUtil::Skeleton;
        source->setName("Original skeleton");
        osg::ref_ptr<osg::Group> materialOwner = new osg::Group;
        materialOwner->setName("Unmatched material owner");
        source->addChild(materialOwner);

        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        const std::array points{ osg::Vec3f(-1, 0, 0), osg::Vec3f(1, 0, 0), osg::Vec3f(0, 0, 2) };
        geometry->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        normals->push_back(osg::Vec3f(0, -1, 0));
        geometry->setNormalArray(normals, osg::Array::BIND_OVERALL);
        const std::array uv{ osg::Vec2f(0, 0), osg::Vec2f(1, 0), osg::Vec2f(0.5f, 1) };
        geometry->setTexCoordArray(0, new osg::Vec2Array(uv.begin(), uv.end()));
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
        osg::ref_ptr<SceneUtil::RigGeometry> original = new SceneUtil::RigGeometry;
        original->setName("Tri Chest");
        original->setSourceGeometry(geometry);
        std::vector<SceneUtil::RigGeometry::BoneInfo> bones(1);
        bones[0].mName = "Bip01";
        bones[0].mInvBindMatrix.makeIdentity();
        bones[0].mBoundSphere = osg::BoundingSpheref(osg::Vec3f(), 4.f);
        original->setBoneInfo(std::move(bones));
        original->setInfluences({ { { 0, 1.f } }, { { 0, 1.f } }, { { 0, 1.f } } });
        materialOwner->addChild(original);
        ASSERT_EQ(original->getStateSet(), nullptr);

        osg::ref_ptr<osg::Texture2D> diffuse = new osg::Texture2D;
        diffuse->setName("parent-diffuse");
        osg::StateSet* ownerState = materialOwner->getOrCreateStateSet();
        ownerState->setTextureAttributeAndModes(0, diffuse);
        ownerState->setTextureAttribute(0, new SceneUtil::TextureType("diffuseMap"));
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse(osg::Vec4f(0.2f, 0.4f, 0.7f, 0.6f));
        ownerState->setAttributeAndModes(material);
        ownerState->setMode(GL_BLEND, osg::StateAttribute::ON);
        ownerState->setAttributeAndModes(new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        ownerState->setAttributeAndModes(new osg::AlphaFunc(osg::AlphaFunc::GREATER, 0.35f));
        osg::ref_ptr<osg::Depth> depth = new osg::Depth;
        depth->setWriteMask(false);
        ownerState->setAttributeAndModes(depth);
        ownerState->setRenderBinDetails(10, "DepthSortedBin");

        // Uses the actual SceneManager-created ShaderVisitor.
        scenes.recreateShaders(source);
        auto before = effectiveState(*original);
        ASSERT_NE(before->getAttribute(osg::StateAttribute::PROGRAM), nullptr);
        ASSERT_EQ(before->getTextureAttribute(0, osg::StateAttribute::TEXTURE), diffuse);

        osg::ref_ptr<SceneUtil::Skeleton> destination = new SceneUtil::Skeleton;
        destination->setName("Destination skeleton");
        osg::ref_ptr<const osg::Node> constSource = source.get();
        // Exercises real named-subtree extraction, instance cloning and attachment.
        auto attached = SceneUtil::attach(constSource, destination, "Chest", destination, &scenes, nullptr);
        FindRig find;
        attached->accept(find);
        ASSERT_NE(find.mRig, nullptr);
        ASSERT_NE(find.mRig, original.get());
        auto after = effectiveState(*find.mRig);
        EXPECT_NE(after->getAttribute(osg::StateAttribute::PROGRAM), nullptr);
        EXPECT_EQ(after->getTextureAttribute(0, osg::StateAttribute::TEXTURE), diffuse);
        const auto* afterMaterial = dynamic_cast<const SceneUtil::Material*>(
            after->getAttribute(osg::StateAttribute::MATERIAL));
        ASSERT_NE(afterMaterial, nullptr);
        EXPECT_EQ(afterMaterial->getDiffuse(), material->getDiffuse());
        const auto* diffuseUniform = after->getUniform("material.diffuse");
        ASSERT_NE(diffuseUniform, nullptr);
        osg::Vec4f diffuseValue;
        ASSERT_TRUE(diffuseUniform->get(diffuseValue));
        EXPECT_EQ(diffuseValue, material->getDiffuse());
        EXPECT_EQ(after->getMode(GL_BLEND), before->getMode(GL_BLEND));
        const auto* afterDepth = dynamic_cast<const osg::Depth*>(after->getAttribute(osg::StateAttribute::DEPTH));
        ASSERT_NE(afterDepth, nullptr);
        EXPECT_FALSE(afterDepth->getWriteMask());
        EXPECT_EQ(after->getBinName(), before->getBinName());
        EXPECT_EQ(after->getBinNumber(), before->getBinNumber());
        const auto* alpha = after->getUniform("alphaRef");
        ASSERT_NE(alpha, nullptr);
        float reference = 0;
        ASSERT_TRUE(alpha->get(reference));
        EXPECT_FLOAT_EQ(reference, 0.35f);

        const auto originalState = original->getStateSet();
        osg::ref_ptr<SceneUtil::Skeleton> secondDestination = new SceneUtil::Skeleton;
        secondDestination->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        auto second = SceneUtil::attach(constSource, secondDestination, "Chest", secondDestination, &scenes, nullptr);
        FindRig secondFind;
        second->accept(secondFind);
        ASSERT_NE(secondFind.mRig, nullptr);
        EXPECT_EQ(effectiveState(*secondFind.mRig)->getMode(GL_BLEND),
            osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        second->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::ALWAYS));
        EXPECT_EQ(dynamic_cast<const osg::Depth*>(effectiveState(*find.mRig)->getAttribute(
            osg::StateAttribute::DEPTH))->getFunction(), depth->getFunction());
        EXPECT_EQ(original->getStateSet(), originalState);
        EXPECT_EQ(effectiveState(*original)->getTextureAttribute(0, osg::StateAttribute::TEXTURE), diffuse);

        // The OpenGL path retains its original attachment graph and state policy.
        scenes.setRetainRigState(false);
        osg::ref_ptr<SceneUtil::Skeleton> legacyDestination = new SceneUtil::Skeleton;
        auto legacy = SceneUtil::attach(constSource, legacyDestination, "Chest", legacyDestination, &scenes, nullptr);
        FindRig legacyFind;
        legacy->accept(legacyFind);
        ASSERT_NE(legacyFind.mRig, nullptr);
        EXPECT_EQ(effectiveState(*legacyFind.mRig)->getAttribute(osg::StateAttribute::PROGRAM), nullptr);
    }
}
