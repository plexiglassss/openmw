#include <components/diagnostics/pngtext.hpp>

#include <osg/Image>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>

#include <gtest/gtest.h>

#include <sstream>
#include <string>

#ifdef OSG_LIBRARY_STATIC
USE_OSGPLUGIN(png)
#endif

namespace Diagnostics
{
    namespace
    {
        osg::ref_ptr<osg::Image> makeImage()
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(8, 4, 1, GL_RGB, GL_UNSIGNED_BYTE);
            for (int i = 0; i < 8 * 4 * 3; ++i)
                image->data()[i] = static_cast<unsigned char>(i * 7);
            return image;
        }

        TEST(DiagnosticsPngText, commentSurvivesAReadBack)
        {
            osgDB::ReaderWriter* png = osgDB::Registry::instance()->getReaderWriterForExtension("png");
            ASSERT_NE(png, nullptr);

            std::ostringstream written;
            ASSERT_TRUE(png->writeImage(*makeImage(), written).success());

            const std::string comment = "openmw 0.52.0 abcdef1 clockwork\nopengl llvmpipe\nBalmora f600";
            const std::string tagged = insertPngComment(written.str(), comment);
            EXPECT_GT(tagged.size(), written.str().size());
            EXPECT_NE(tagged.find(std::string("iTXtComment\0\0\0\0\0", 16)), std::string::npos);
            EXPECT_NE(tagged.find(comment), std::string::npos);

            std::istringstream stream(tagged);
            osgDB::ReaderWriter::ReadResult result = png->readImage(stream);
            ASSERT_TRUE(result.success()) << result.message();
            EXPECT_EQ(result.getImage()->s(), 8);
            EXPECT_EQ(result.getImage()->t(), 4);
        }

        TEST(DiagnosticsPngText, jpegCommentGoesAfterTheStartMarker)
        {
            const std::string jpeg = std::string("\xff\xd8", 2) + "body";
            const std::string tagged = insertJpegComment(jpeg, "openmw clockwork");
            ASSERT_EQ(tagged.size(), jpeg.size() + 4 + 16);
            EXPECT_EQ(static_cast<unsigned char>(tagged[2]), 0xff);
            EXPECT_EQ(static_cast<unsigned char>(tagged[3]), 0xfe);
            EXPECT_EQ(static_cast<unsigned char>(tagged[4]) * 256 + static_cast<unsigned char>(tagged[5]), 18);
            EXPECT_EQ(tagged.substr(6, 16), "openmw clockwork");
            EXPECT_EQ(tagged.substr(tagged.size() - 4), "body");
        }

        TEST(DiagnosticsPngText, otherBuffersAreLeftAlone)
        {
            EXPECT_EQ(insertPngComment("not a png at all", "x"), "not a png at all");
            EXPECT_EQ(insertJpegComment("not a jpeg", "x"), "not a jpeg");
        }
    }
}
