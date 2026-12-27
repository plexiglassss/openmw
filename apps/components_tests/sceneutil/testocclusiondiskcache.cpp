#include <components/sceneutil/occlusiondiskcache.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace
{
    class OcclusionDiskCacheTest : public testing::Test
    {
    protected:
        const std::filesystem::path mPath = std::filesystem::temp_directory_path()
            / ("openmw-occlusion-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))
            / "cache.bin";

        void TearDown() override
        {
            std::error_code ignored;
            std::filesystem::remove_all(mPath.parent_path(), ignored);
        }

        static std::string key(const std::string& data)
        {
            std::istringstream stream(data);
            auto hash = SceneUtil::occlusionFileHash("meshes/wall.nif", stream);
            EXPECT_EQ(stream.tellg(), std::streampos(0));
            return hash;
        }

        static osg::ref_ptr<SceneUtil::OcclusionPlaneSet> geometry(const std::string& hash)
        {
            osg::ref_ptr<SceneUtil::OcclusionPlaneSet> entry = new SceneUtil::OcclusionPlaneSet;
            entry->mFileHash = hash;
            auto& p = entry->mPlanes.emplace_back();
            p.mHasSecondTriangle = true;
            p.mTwoSided = true;
            p.mVertices = { osg::Vec3f(0, 0, 0), osg::Vec3f(2, 0, 0), osg::Vec3f(0, 3, 0), osg::Vec3f(2, 3, 0) };
            return entry;
        }
    };

    TEST_F(OcclusionDiskCacheTest, GeometryAndEmptyResultsSurviveRestart)
    {
        EXPECT_TRUE(SceneUtil::readOcclusionCache(mPath, true, true).empty());
        const std::string wall = key("wall");
        const std::string empty = key("empty");
        auto entry = geometry(wall);
        auto& triangle = entry->mSupplementalTriangles.emplace_back();
        triangle.mTwoSided = true;
        triangle.mVertices[1] = osg::Vec3f(-12.5f, 9.f, 17.f);
        SceneUtil::OcclusionDiskCache original;
        original[wall] = entry;
        original[empty] = nullptr;
        SceneUtil::writeOcclusionCache(mPath, original, true);
        const auto restored = SceneUtil::readOcclusionCache(mPath, true, true);
        ASSERT_EQ(restored.size(), 2u);
        EXPECT_FALSE(restored.at(empty).valid());
        const auto& hit = restored.at(wall);
        ASSERT_TRUE(hit.valid());
        EXPECT_EQ(hit->mFileHash, wall);
        ASSERT_EQ(hit->mPlanes.size(), 1u);
        EXPECT_TRUE(hit->mPlanes.front().mHasSecondTriangle);
        EXPECT_TRUE(hit->mPlanes.front().mTwoSided);
        EXPECT_EQ(hit->mPlanes.front().mVertices, entry->mPlanes.front().mVertices);
        EXPECT_DOUBLE_EQ(hit->directionalArea(osg::Vec3d(0, 0, -1)), 6.);
        ASSERT_EQ(hit->mSupplementalTriangles.size(), 1u);
        EXPECT_TRUE(hit->mSupplementalTriangles.front().mTwoSided);
        EXPECT_EQ(hit->mSupplementalTriangles.front().mVertices, triangle.mVertices);
        EXPECT_TRUE(SceneUtil::readOcclusionCache(mPath, true, false).empty());
    }

    TEST_F(OcclusionDiskCacheTest, ChangedContentMissesWithoutDiscardingOtherMeshes)
    {
        const std::string first = key(std::string(4100, 'a'));
        const std::string other = key("another mesh");
        const std::string replacement = key(std::string(4099, 'a') + "b");
        SceneUtil::writeOcclusionCache(mPath, { { first, geometry(first) }, { other, geometry(other) } }, false);
        const auto cached = SceneUtil::readOcclusionCache(mPath, false, false);
        EXPECT_EQ(cached.count(replacement), 0u);
        EXPECT_EQ(cached.count(first), 1u);
        EXPECT_EQ(cached.count(other), 1u);
        SceneUtil::writeOcclusionCache(mPath, { { replacement, geometry(replacement) }, { other, cached.at(other) } }, false);
        const auto updated = SceneUtil::readOcclusionCache(mPath, true, false);
        EXPECT_EQ(updated.count(first), 0u);
        EXPECT_EQ(updated.count(replacement), 1u);
        EXPECT_DOUBLE_EQ(updated.at(other)->directionalArea(osg::Vec3d(0, 0, 1)), 6.);
    }

    TEST_F(OcclusionDiskCacheTest, RejectsStaleCorruptAndTruncatedData)
    {
        const std::string wall = key("wall");
        const SceneUtil::OcclusionDiskCache original{ { wall, geometry(wall) } };
        SceneUtil::writeOcclusionCache(mPath, original, false);
        auto overwrite = [&](std::streamoff position) {
            std::fstream file(mPath, std::ios::binary | std::ios::in | std::ios::out);
            file.seekp(position);
            file.put('X');
            ASSERT_TRUE(file.good());
        };
        overwrite(0);
        EXPECT_TRUE(SceneUtil::readOcclusionCache(mPath, true, false).empty());
        SceneUtil::writeOcclusionCache(mPath, original, false);
        overwrite(40);
        EXPECT_THROW(SceneUtil::readOcclusionCache(mPath, true, false), std::runtime_error);
        std::filesystem::resize_file(mPath, 3);
        EXPECT_THROW(SceneUtil::readOcclusionCache(mPath, true, false), std::runtime_error);
        SceneUtil::writeOcclusionCache(mPath, original, false);
        EXPECT_EQ(SceneUtil::readOcclusionCache(mPath, true, false).count(wall), 1u);
    }

    TEST_F(OcclusionDiskCacheTest, FailedReplacementPreservesPreviousCache)
    {
        const std::string wall = key("wall");
        SceneUtil::OcclusionDiskCache entries{ { wall, geometry(wall) } };
        SceneUtil::writeOcclusionCache(mPath, entries, false);
        entries.at(wall)->mPlanes.resize(SceneUtil::OcclusionPlaneSet::MaxPlanes + 1);
        EXPECT_THROW(SceneUtil::writeOcclusionCache(mPath, entries, false), std::runtime_error);
        const auto restored = SceneUtil::readOcclusionCache(mPath, true, false);
        EXPECT_EQ(restored.at(wall)->mPlanes.size(), 1u);
    }
}
