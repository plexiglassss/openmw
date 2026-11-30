#include <components/vfs/manager.hpp>

#include <components/bsa/bsafile.hpp>
#include <components/testing/util.hpp>
#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/filesystemarchive.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

namespace
{
    TEST(VFSManagerTest, UsesWinningSource)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        const std::filesystem::path first = root / "first";
        const std::filesystem::path second = root / "second";
        std::filesystem::create_directories(first / "Meshes");
        std::filesystem::create_directories(second / "meshes");
        std::ofstream(first / "Meshes" / "Shared.NIF") << "first";
        std::ofstream(second / "meshes" / "shared.nif") << "second";

        VFS::Manager vfs;
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(first));
        vfs.buildIndex();
        const VFS::Path::NormalizedView name("meshes/shared.nif");
        EXPECT_EQ(vfs.getSourcePath(name), first / "Meshes" / "Shared.NIF");

        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(second));
        vfs.buildIndex();
        EXPECT_EQ(vfs.getSourcePath(name), second / "meshes" / "shared.nif");
        std::string contents;
        *vfs.get(name) >> contents;
        EXPECT_EQ(contents, "second");
    }

    TEST(VFSManagerTest, UsesArchiveSource)
    {
        const std::filesystem::path root = TestingOpenMW::currentTestDirPath();
        const std::filesystem::path archive = root / "content.bsa";
        std::filesystem::remove(archive);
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
        vfs.buildIndex();
        const VFS::Path::NormalizedView first("meshes/first.nif");
        const VFS::Path::NormalizedView second("meshes/second.nif");
        EXPECT_EQ(vfs.getSourcePath(first), archive);
        EXPECT_EQ(vfs.getSourcePath(second), archive);

        const std::filesystem::path loose = root / "loose";
        std::filesystem::create_directories(loose / "meshes");
        std::ofstream(loose / "meshes" / "first.nif") << "override";
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(loose));
        vfs.buildIndex();
        EXPECT_EQ(vfs.getSourcePath(first), loose / "meshes" / "first.nif");
        EXPECT_EQ(vfs.getSourcePath(second), archive);
        std::string contents;
        *vfs.get(first) >> contents;
        EXPECT_EQ(contents, "override");
        *vfs.get(second) >> contents;
        EXPECT_EQ(contents, "second");
    }

    TEST(VFSManagerTest, RejectsMissingSource)
    {
        const VFS::Manager vfs;
        EXPECT_THROW(vfs.getSourcePath(VFS::Path::NormalizedView("missing.nif")), std::runtime_error);
    }
} // namespace
