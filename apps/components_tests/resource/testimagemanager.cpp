#include <components/misc/endianness.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/testing/util.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <osg/Image>

namespace
{
    constexpr std::array<unsigned char, 16> sBlock{ 0x40, 0x00, 0xe0, 0xff, 0x07, 0x00, 0xfe, 0xff, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00 };

    void append(std::string& data, std::uint32_t value)
    {
        value = Misc::toLittleEndian(value);
        const char* bytes = reinterpret_cast<const char*>(&value);
        data.append(bytes, sizeof(value));
    }

    std::string makeDds(std::uint32_t format)
    {
        std::string data("DDS ", 4);
        append(data, std::uint32_t{ 124 });
        append(data, std::uint32_t{ 0x00081007 });
        append(data, std::uint32_t{ 4 });
        append(data, std::uint32_t{ 4 });
        append(data, std::uint32_t{ 16 });
        append(data, std::uint32_t{ 0 });
        append(data, std::uint32_t{ 1 });
        data.append(11 * sizeof(std::uint32_t), '\0');
        append(data, std::uint32_t{ 32 });
        append(data, std::uint32_t{ 4 });
        data.append("DX10", 4);
        data.append(5 * sizeof(std::uint32_t), '\0');
        append(data, std::uint32_t{ 0x1000 });
        data.append(4 * sizeof(std::uint32_t), '\0');
        append(data, format);
        append(data, std::uint32_t{ 3 });
        append(data, std::uint32_t{ 0 });
        append(data, std::uint32_t{ 1 });
        append(data, std::uint32_t{ 0 });
        data.append(reinterpret_cast<const char*>(sBlock.data()), sBlock.size());
        return data;
    }

    TEST(ResourceImageManager, loads_bc7_dds)
    {
        if (osg::Image::computeImageSizeInBytes(4, 4, 1, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_UNSIGNED_BYTE, 1) != 16)
            GTEST_SKIP() << "OpenSceneGraph lacks BC7 compression";

        for (const auto& [format, pixels] : { std::pair(std::uint32_t{ 98 }, GL_COMPRESSED_RGBA_BPTC_UNORM),
                 std::pair(std::uint32_t{ 99 }, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM) })
        {
            TestingOpenMW::VFSTestFile file(makeDds(format));
            const auto vfs = TestingOpenMW::createTestVFS({ { VFS::Path::Normalized("texture.dds"), &file } });
            Resource::ImageManager images(vfs.get(), 0);
            const osg::ref_ptr<osg::Image> image = images.getImage(VFS::Path::Normalized("texture.dds"));

            ASSERT_NE(image, images.getWarningImage());
            EXPECT_EQ(image->s(), 4);
            EXPECT_EQ(image->t(), 4);
            EXPECT_EQ(image->getPixelFormat(), pixels);
            EXPECT_EQ(image->getInternalTextureFormat(), pixels);
            EXPECT_EQ(image->getOrigin(), osg::Image::TOP_LEFT);
            EXPECT_EQ(std::memcmp(image->data(), sBlock.data(), sBlock.size()), 0);
        }
    }

    TEST(ResourceImageManager, sizes_compressed_images_by_blocks)
    {
        if (osg::Image::computeImageSizeInBytes(4, 4, 1, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_UNSIGNED_BYTE, 1) != 16)
            GTEST_SKIP() << "OpenSceneGraph lacks BC7 compression";

        TestingOpenMW::VFSTestFile file(makeDds(98));
        const auto vfs = TestingOpenMW::createTestVFS({ { VFS::Path::Normalized("texture.dds"), &file } });
        Resource::ImageManager images(vfs.get(), 0);
        const osg::ref_ptr<osg::Image> image = images.getImage(VFS::Path::Normalized("texture.dds"));
        ASSERT_NE(image, images.getWarningImage());

        // The file holds one block.
        EXPECT_EQ(Resource::imageBytes(*image), sBlock.size());
        // OpenMW's OSG fork clones that much; prebuilt OSG may not.
        if (image->getTotalSizeInBytesIncludingMipmaps() == sBlock.size())
        {
            const osg::ref_ptr<osg::Image> copy = new osg::Image(*image, osg::CopyOp::DEEP_COPY_ALL);
            EXPECT_EQ(std::memcmp(copy->data(), sBlock.data(), sBlock.size()), 0);
        }
    }

    TEST(ResourceImageManager, sizes_compressed_mipmaps_by_blocks)
    {
        if (osg::Image::computeImageSizeInBytes(4, 4, 1, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_UNSIGNED_BYTE, 1) != 16)
            GTEST_SKIP() << "OpenSceneGraph lacks BC7 compression";

        // Four blocks at 8x8, then one at 4x4.
        static std::array<unsigned char, 80> data{};
        const osg::ref_ptr<osg::Image> image = new osg::Image;
        image->setImage(8, 8, 1, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_UNSIGNED_BYTE,
            data.data(), osg::Image::NO_DELETE);
        image->setMipmapLevels({ 64 });
        EXPECT_EQ(Resource::imageBytes(*image), data.size());
    }
}
