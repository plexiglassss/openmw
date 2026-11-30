#include "imagemanager.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <optional>
#include <osgDB/Registry>

#include <components/debug/debuglog.hpp>
#include <components/files/memorystream.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/hash.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/sceneutil/glextensions.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/pathutil.hpp>

#include "objectcache.hpp"

#ifdef OSG_LIBRARY_STATIC
// This list of plugins should match with the list in the top-level CMakelists.txt.
USE_OSGPLUGIN(png)
USE_OSGPLUGIN(tga)
USE_OSGPLUGIN(dds)
USE_OSGPLUGIN(jpeg)
USE_OSGPLUGIN(bmp)
USE_OSGPLUGIN(osg)
USE_SERIALIZER_WRAPPER_LIBRARY(osg)
#endif

namespace
{

    osg::ref_ptr<osg::Image> createWarningImage()
    {
        osg::ref_ptr<osg::Image> warningImage = new osg::Image;

        int width = 8, height = 8;
        warningImage->allocateImage(width, height, 1, GL_RGB, GL_UNSIGNED_BYTE);
        assert(warningImage->isDataContiguous());
        unsigned char* data = warningImage->data();
        for (int i = 0; i < width * height; ++i)
        {
            data[3 * i] = (255);
            data[3 * i + 1] = (0);
            data[3 * i + 2] = (255);
        }
        return warningImage;
    }

    bool isS3TC(osg::Image* image)
    {
        switch (image->getPixelFormat())
        {
            case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
                return true;
        }
        return false;
    }

    bool checkSupported(osg::Image* image)
    {
        // not bothering with checks for other compression formats right now
        if (!isS3TC(image))
            return true;

        // hashtag yolo (CS might not have context when loading assets)
        if (!SceneUtil::glExtensionsReady())
            return true;

        return SceneUtil::getGLExtensions().isTextureCompressionS3TCSupported;
    }

    osg::ref_ptr<osg::Image> withoutPixels(const osg::Image& image)
    {
        osg::ref_ptr<osg::Image> result = new osg::Image;
        result->setFileName(image.getFileName());
        result->setImage(image.s(), image.t(), image.r(), image.getInternalTextureFormat(), image.getPixelFormat(),
            image.getDataType(), nullptr, osg::Image::NO_DELETE, image.getPacking());
        result->setOrigin(image.getOrigin());
        return result;
    }

    // DDS header layout, offsets counting the four-byte magic.
    constexpr std::size_t ddsFlags = 8;
    constexpr std::size_t ddsHeight = 12;
    constexpr std::size_t ddsWidth = 16;
    constexpr std::size_t ddsDepth = 24;
    constexpr std::size_t ddsMipmaps = 28;
    constexpr std::size_t ddsFormatFlags = 80;
    constexpr std::size_t ddsFourCC = 84;
    constexpr std::size_t ddsHeaderSize = 128;
    constexpr std::size_t ddsDx10Size = 20;
    constexpr std::uint32_t ddsDepthFlag = 0x00800000;
    constexpr std::uint32_t ddsFourCCFlag = 0x4;
    constexpr std::uint32_t ddsPaletteFlag = 0x20;
    constexpr std::uint32_t ddsDx10 = 0x30315844;

    std::uint32_t readWord(const char* bytes)
    {
        std::uint32_t value;
        std::memcpy(&value, bytes, sizeof(value));
        return value;
    }

    void writeWord(char* bytes, std::uint32_t value)
    {
        std::memcpy(bytes, &value, sizeof(value));
    }

    // Format from a 1x1 copy; nullopt means full read.
    std::optional<osgDB::ReaderWriter::ReadResult> readDdsHeader(
        std::istream& stream, const osgDB::ReaderWriter& reader, const osgDB::Options* options)
    {
        // Zeros after the header stand in for 1x1 pixels.
        std::array<char, ddsHeaderSize + ddsDx10Size + 64> bytes{};
        stream.read(bytes.data(), ddsHeaderSize + ddsDx10Size);
        const auto read = static_cast<std::size_t>(stream.gcount());
        const std::uint32_t formatFlags = readWord(&bytes[ddsFormatFlags]);
        const bool dx10 = (formatFlags & ddsFourCCFlag) != 0 && readWord(&bytes[ddsFourCC]) == ddsDx10;
        const std::size_t dataOffset = ddsHeaderSize + (dx10 ? ddsDx10Size : 0);
        // Palette images convert their pixels while reading.
        if (read < dataOffset || (formatFlags & ddsPaletteFlag) != 0)
            return std::nullopt;

        const auto width = static_cast<int>(readWord(&bytes[ddsWidth]));
        const auto height = static_cast<int>(readWord(&bytes[ddsHeight]));
        const std::uint32_t depthWord = readWord(&bytes[ddsDepth]);
        const bool volume = depthWord > 0 && (readWord(&bytes[ddsFlags]) & ddsDepthFlag) != 0;
        const int depth = volume ? static_cast<int>(depthWord) : 1;
        writeWord(&bytes[ddsWidth], 1);
        writeWord(&bytes[ddsHeight], 1);
        writeWord(&bytes[ddsDepth], std::min<std::uint32_t>(depthWord, 1));
        writeWord(&bytes[ddsMipmaps], 1);

        Files::IMemStream small(bytes.data(), bytes.size());
        osgDB::ReaderWriter::ReadResult result = reader.readImage(small, options);
        osg::Image* image = result.getImage();
        if (image == nullptr)
            return result;
        // Software decompression needs the pixels.
        if (!checkSupported(image))
            return std::nullopt;

        const unsigned int size = osg::Image::computeImageSizeInBytes(std::max(width, 1), std::max(height, 1),
            std::max(depth, 1), image->getPixelFormat(), image->getDataType(), image->getPacking());
        stream.clear();
        stream.seekg(0, std::ios::end);
        const std::streamoff end = stream.tellg();
        // Truncated pixels fail the full read.
        if (end < 0 || static_cast<std::size_t>(end) < dataOffset + size)
            return std::nullopt;
        image->setImage(width, height, depth, image->getInternalTextureFormat(), image->getPixelFormat(),
            image->getDataType(), nullptr, osg::Image::NO_DELETE, image->getPacking());
        return result;
    }
}

namespace Resource
{

    ImageManager::ImageManager(const VFS::Manager* vfs, double expiryDelay, bool headersOnly)
        : ResourceManager(vfs, expiryDelay)
        , mWarningImage(createWarningImage())
        // Headers skip the DXT1 alpha scan.
        , mOptions(new osgDB::Options(headersOnly ? "ignoreTga2Fields" : "dds_dxt1_detect_rgba ignoreTga2Fields"))
        , mHeadersOnly(headersOnly)
    {
    }

    ImageManager::~ImageManager() {}

    std::optional<VFS::Path::Normalized> ImageManager::findCompanion(std::string_view diffuse, std::string_view pattern)
    {
        std::size_t hash = std::hash<std::string_view>{}(diffuse);
        Misc::hashCombine(hash, pattern);
        auto& bucket = mCompanions[hash % mCompanions.size()];
        std::lock_guard lock(bucket.mMutex);
        auto& entry = bucket.mEntries[(hash / mCompanions.size()) % bucket.mEntries.size()];
        const auto revision = mVFS->getIndexRevision();
        if (entry.mRevision == revision && entry.mDiffuse == diffuse && entry.mPattern == pattern)
            return entry.mPath;

        std::string file(diffuse);
        Misc::StringUtils::replaceLast(file, ".", std::string(pattern) + ".");
        VFS::Path::Normalized path(file);
        std::optional<VFS::Path::Normalized> found;
        if (mVFS->exists(path))
            found.emplace(std::move(path));
        entry = { std::string(diffuse), std::string(pattern), std::move(found), revision };
        return entry.mPath;
    }

    osg::ref_ptr<osg::Image> ImageManager::getImage(VFS::Path::NormalizedView path, bool disableFlip)
    {
        mVFS->recordDependency(path.value());
        osg::ref_ptr<osg::Object> obj = mCache->getRefFromObjectCache(path);
        if (obj)
            return osg::ref_ptr<osg::Image>(static_cast<osg::Image*>(obj.get()));
        else
        {
            Files::IStreamPtr stream;
            try
            {
                stream = mVFS->get(path);
            }
            catch (std::exception& e)
            {
                Log(Debug::Error) << "Failed to open image: " << e.what();
                mCache->addEntryToObjectCache(path.value(), mWarningImage);
                return mWarningImage;
            }

            std::string ext(Misc::getFileExtension(path.value()));

            // Non-standard, but Morrowind supports this
            if (ext == "targa")
                ext = "tga";

            osgDB::ReaderWriter* reader = osgDB::Registry::instance()->getReaderWriterForExtension(ext);
            if (!reader)
            {
                Log(Debug::Error) << "Error loading " << path << ": no readerwriter for '" << ext << "' found";
                mCache->addEntryToObjectCache(path.value(), mWarningImage);
                return mWarningImage;
            }

            bool killAlpha = false;
            if (reader->supportedExtensions().count("tga"))
            {
                // Morrowind ignores the alpha channel of 16bpp TGA files even when the header says not to
                unsigned char header[18];
                stream->read((char*)header, 18);
                if (stream->gcount() != 18)
                {
                    Log(Debug::Error) << "Error loading " << path << ": couldn't read TGA header";
                    mCache->addEntryToObjectCache(path.value(), mWarningImage);
                    return mWarningImage;
                }
                int type = header[2];
                int depth;
                if (type == 1 || type == 9)
                    depth = header[7];
                else
                    depth = header[16];
                int alphaBPP = header[17] & 0x0F;
                killAlpha = depth == 16 && alphaBPP == 1;
                stream->seekg(0);
            }

            std::optional<osgDB::ReaderWriter::ReadResult> header;
            if (mHeadersOnly && ext == "dds")
            {
                header = readDdsHeader(*stream, *reader, mOptions);
                stream->clear();
                stream->seekg(0);
            }
            osgDB::ReaderWriter::ReadResult result = header ? *header : reader->readImage(*stream, mOptions);
            if (!result.success())
            {
                Log(Debug::Error) << "Error loading " << path << ": " << result.message() << " code "
                                  << result.status();
                mCache->addEntryToObjectCache(path.value(), mWarningImage);
                return mWarningImage;
            }

            osg::ref_ptr<osg::Image> image = result.getImage();

            image->setFileName(std::string(path.value()));
            if (!checkSupported(image))
            {
                static bool uncompress = (getenv("OPENMW_DECOMPRESS_TEXTURES") != nullptr);
                if (!uncompress)
                {
                    Log(Debug::Error) << "Error loading " << path << ": no S3TC texture compression support installed";
                    mCache->addEntryToObjectCache(path.value(), mWarningImage);
                    return mWarningImage;
                }
                else
                {
                    // decompress texture in software if not supported by GPU
                    // requires update to getColor() to be released with OSG 3.6
                    osg::ref_ptr<osg::Image> newImage = new osg::Image;
                    newImage->setFileName(image->getFileName());
                    newImage->setOrigin(image->getOrigin());
                    newImage->allocateImage(image->s(), image->t(), image->r(),
                        image->isImageTranslucent() ? GL_RGBA : GL_RGB, GL_UNSIGNED_BYTE);
                    for (int s = 0; s < image->s(); ++s)
                        for (int t = 0; t < image->t(); ++t)
                            for (int r = 0; r < image->r(); ++r)
                                newImage->setColor(image->getColor(s, t, r), s, t, r);
                    image = newImage;
                }
            }
            else if (killAlpha)
            {
                osg::ref_ptr<osg::Image> newImage = new osg::Image;
                newImage->setFileName(image->getFileName());
                newImage->setOrigin(image->getOrigin());
                newImage->allocateImage(image->s(), image->t(), image->r(), GL_RGB, GL_UNSIGNED_BYTE);
                // OSG just won't write the alpha as there's nowhere to put it.
                for (int s = 0; s < image->s(); ++s)
                    for (int t = 0; t < image->t(); ++t)
                        for (int r = 0; r < image->r(); ++r)
                            newImage->setColor(image->getColor(s, t, r), s, t, r);
                image = newImage;
            }

            // OSG might not set the right origin for DDS
            if (ext == "dds")
                image->setOrigin(osg::Image::TOP_LEFT);

            // Convert the image to the convention we expect
            if (image->getOrigin() == osg::Image::BOTTOM_LEFT && !disableFlip)
            {
                if (image->isCompressed() && !isS3TC(image))
                {
                    // This is most likely a KTX texture that OSG can't flip
                    // We don't want it to be corrupted or displayed incorrectly, so bail
                    // OSGoS *can* flip RGTC, but we can't verify that (yet?)
                    Log(Debug::Error) << "Error loading " << path << ": cannot flip non-S3TC compressed texture";
                    mCache->addEntryToObjectCache(path.value(), mWarningImage);
                    return mWarningImage;
                }

                image->flipVertical();
                image->setOrigin(osg::Image::TOP_LEFT);
            }

            if (mHeadersOnly)
                image = withoutPixels(*image);
            mCache->addEntryToObjectCache(path.value(), image);
            return image;
        }
    }

    osg::Image* ImageManager::getWarningImage()
    {
        return mWarningImage;
    }

    void ImageManager::reportStats(unsigned int frameNumber, osg::Stats* stats) const
    {
        Resource::reportStats("Image", frameNumber, mCache->getStats(), *stats);
    }

    std::size_t imageLevelBytes(const osg::Image& image, unsigned int level)
    {
        const int width = std::max(image.s() >> level, 1);
        const int height = std::max(image.t() >> level, 1);
        const int depth = std::max(image.r() >> level, 1);
        // OSG versions differ in compressed sizing, and older OSG does not
        // recognize BC7 at all. Use the format's block layout for every format
        // accepted by the native uploader instead of its pixel-size fallback.
        std::size_t block = 0;
        switch (image.getPixelFormat())
        {
            case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RED_RGTC1_EXT:
            case GL_COMPRESSED_RGB8_ETC2:
                block = 8;
                break;
            case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
            case GL_COMPRESSED_RED_GREEN_RGTC2_EXT:
            case GL_COMPRESSED_RGBA_BPTC_UNORM:
            case GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM:
            case GL_COMPRESSED_RGBA8_ETC2_EAC:
            case GL_COMPRESSED_RGBA_ASTC_4x4_KHR:
                block = 16;
                break;
        }
        if (block != 0)
            return ((std::size_t(width) + 3) / 4) * ((std::size_t(height) + 3) / 4) * depth * block;
        return osg::Image::computeImageSizeInBytes(
            width, height, depth, image.getPixelFormat(), image.getDataType(), image.getPacking());
    }

    std::size_t imageBytes(const osg::Image& image)
    {
        std::size_t bytes = 0;
        for (unsigned int level = 0; level < image.getNumMipmapLevels(); ++level)
            bytes += imageLevelBytes(image, level);
        return bytes;
    }
}
