#ifndef OPENMW_APPS_OPENMW_LOCALMAPEXTRACTION_HPP
#define OPENMW_APPS_OPENMW_LOCALMAPEXTRACTION_HPP

#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <zlib.h>

namespace OMW
{
    struct LocalMapCellResult
    {
        std::string mId;
        bool mSuccess = false;
        std::string mMessage;
    };

    struct LocalMapExtractionResult
    {
        std::uint64_t mGeneration = 0;
        bool mComplete = true;
        std::vector<LocalMapCellResult> mCells;
    };

    // Shared by extraction and resume discovery: a lone metadata/image file is
    // never proof that an interior map was saved successfully.
    namespace LocalMapOutput
    {
        constexpr std::uint64_t MaxImagePixels = 64ull * 1024 * 1024;
        constexpr std::uint64_t MaxImageAxis = 16384;

        inline bool validDimensions(std::uint64_t width, std::uint64_t height)
        {
            return width > 0 && height > 0 && width <= MaxImageAxis && height <= MaxImageAxis
                && width <= MaxImagePixels / height;
        }

        inline std::string fileStem(std::string id)
        {
            constexpr std::string_view invalid = "/\\:*?\"<>|";
            id.erase(std::remove_if(id.begin(), id.end(), [invalid](unsigned char c) {
                return c < 32 || invalid.find(static_cast<char>(c)) != std::string_view::npos;
            }), id.end());
            while (!id.empty() && (id.back() == '.' || id.back() == ' '))
                id.pop_back();
            return id.empty() ? "_unnamed_cell_" : id;
        }

        struct ImageDimensions
        {
            std::uint32_t mWidth;
            std::uint32_t mHeight;
        };

        inline std::optional<ImageDimensions> pngDimensions(const std::filesystem::path& path)
        {
            std::error_code error;
            if (!std::filesystem::is_regular_file(path, error))
                return std::nullopt;
            const auto size = std::filesystem::file_size(path, error);
            if (error || size < 45 || size > MaxImagePixels * 8 + 1024 * 1024)
                return std::nullopt;
            std::ifstream file(path, std::ios::binary);
            std::array<unsigned char, 8> signature{};
            file.read(reinterpret_cast<char*>(signature.data()), signature.size());
            constexpr std::array<unsigned char, 8> expectedSignature = { 137, 80, 78, 71, 13, 10, 26, 10 };
            if (!file || signature != expectedSignature)
                return std::nullopt;
            auto integer = [](const unsigned char* data) {
                return (std::uint32_t(data[0]) << 24) | (std::uint32_t(data[1]) << 16)
                    | (std::uint32_t(data[2]) << 8) | std::uint32_t(data[3]);
            };
            struct Inflater
            {
                z_stream stream{};
                bool valid = inflateInit(&stream) == Z_OK;
                ~Inflater() { if (valid) inflateEnd(&stream); }
            } inflater;
            if (!inflater.valid)
                return std::nullopt;
            std::optional<ImageDimensions> dimensions;
            std::vector<std::uint32_t> rowSizes;
            std::size_t row = 0;
            std::uint32_t rowOffset = 0;
            bool idat = false, idatClosed = false, streamEnded = false, palette = false;
            unsigned int color = 0;
            std::uint64_t offset = signature.size();
            std::array<unsigned char, 32768> input{}, output{};
            while (offset + 12 <= size)
            {
                std::array<unsigned char, 8> header{};
                file.read(reinterpret_cast<char*>(header.data()), header.size());
                if (!file)
                    return std::nullopt;
                const std::uint32_t length = integer(header.data());
                const std::string type(reinterpret_cast<const char*>(header.data() + 4), 4);
                if (length > 0x7fffffff || length > size - offset - 12
                    || (!dimensions && type != "IHDR") || (dimensions && type == "IHDR"))
                    return std::nullopt;
                for (std::size_t i = 4; i < 8; ++i)
                    if (!((header[i] >= 'A' && header[i] <= 'Z') || (header[i] >= 'a' && header[i] <= 'z')))
                        return std::nullopt;
                if (type == "IDAT")
                {
                    if (idatClosed || (color == 3 && !palette))
                        return std::nullopt;
                    idat = true;
                }
                else if (idat)
                    idatClosed = true;
                if (type == "IHDR" && length != 13)
                    return std::nullopt;
                if (type == "PLTE" && (palette || idat || length == 0 || length > 768 || length % 3))
                    return std::nullopt;
                if (type != "IHDR" && type != "PLTE" && type != "IDAT" && type != "IEND"
                    && (header[4] & 32) == 0)
                    return std::nullopt;
                if (type == "IEND" && length != 0)
                    return std::nullopt;
                std::array<unsigned char, 13> ihdr{};
                uLong checksum = crc32(0, header.data() + 4, 4);
                std::uint32_t remaining = length;
                while (remaining)
                {
                    const auto count = std::min<std::uint32_t>(remaining, input.size());
                    file.read(reinterpret_cast<char*>(input.data()), count);
                    if (!file)
                        return std::nullopt;
                    checksum = crc32(checksum, input.data(), count);
                    if (type == "IHDR")
                        std::copy_n(input.begin(), ihdr.size(), ihdr.begin());
                    if (type == "IDAT")
                    {
                        if (streamEnded)
                            return std::nullopt;
                        auto& stream = inflater.stream;
                        stream.next_in = input.data();
                        stream.avail_in = count;
                        do
                        {
                            stream.next_out = output.data();
                            stream.avail_out = output.size();
                            const auto before = stream.avail_in;
                            const int result = inflate(&stream, Z_NO_FLUSH);
                            const std::size_t produced = output.size() - stream.avail_out;
                            std::size_t consumedOutput = 0;
                            while (consumedOutput < produced)
                            {
                                if (row >= rowSizes.size() || (rowOffset == 0 && output[consumedOutput] > 4))
                                    return std::nullopt;
                                const auto take = std::min<std::size_t>(rowSizes[row] - rowOffset, produced - consumedOutput);
                                consumedOutput += take;
                                rowOffset += take;
                                if (rowOffset == rowSizes[row])
                                {
                                    ++row;
                                    rowOffset = 0;
                                }
                            }
                            if (result == Z_STREAM_END)
                            {
                                streamEnded = true;
                                if (stream.avail_in != 0)
                                    return std::nullopt;
                                break;
                            }
                            if (result != Z_OK && result != Z_BUF_ERROR)
                                return std::nullopt;
                            if (produced == 0 && stream.avail_in == before)
                            {
                                if (stream.avail_in != 0)
                                    return std::nullopt;
                                break;
                            }
                        } while (stream.avail_in != 0 || stream.avail_out == 0);
                    }
                    remaining -= count;
                }
                std::array<unsigned char, 4> storedChecksum{};
                file.read(reinterpret_cast<char*>(storedChecksum.data()), storedChecksum.size());
                if (!file || checksum != integer(storedChecksum.data()))
                    return std::nullopt;
                offset += 12 + length;
                if (type == "IHDR")
                {
                    const ImageDimensions value{ integer(ihdr.data()), integer(ihdr.data() + 4) };
                    const unsigned int bits = ihdr[8];
                    color = ihdr[9];
                    unsigned int channels = 0;
                    if (color == 0 && (bits == 1 || bits == 2 || bits == 4 || bits == 8 || bits == 16)) channels = 1;
                    if (color == 2 && (bits == 8 || bits == 16)) channels = 3;
                    if (color == 3 && (bits == 1 || bits == 2 || bits == 4 || bits == 8)) channels = 1;
                    if (color == 4 && (bits == 8 || bits == 16)) channels = 2;
                    if (color == 6 && (bits == 8 || bits == 16)) channels = 4;
                    if (!validDimensions(value.mWidth, value.mHeight) || channels == 0
                        || ihdr[10] != 0 || ihdr[11] != 0 || ihdr[12] > 1)
                        return std::nullopt;
                    dimensions = value;
                    auto addRows = [&](std::uint32_t width, std::uint32_t height) {
                        if (width && height)
                            rowSizes.insert(rowSizes.end(), height, (width * channels * bits + 7) / 8 + 1);
                    };
                    if (ihdr[12] == 0)
                        addRows(value.mWidth, value.mHeight);
                    else
                    {
                        constexpr std::array<unsigned int, 7> xStart = { 0, 4, 0, 2, 0, 1, 0 };
                        constexpr std::array<unsigned int, 7> yStart = { 0, 0, 4, 0, 2, 0, 1 };
                        constexpr std::array<unsigned int, 7> xStep = { 8, 8, 4, 4, 2, 2, 1 };
                        constexpr std::array<unsigned int, 7> yStep = { 8, 8, 8, 4, 4, 2, 2 };
                        for (std::size_t pass = 0; pass < xStart.size(); ++pass)
                            addRows(value.mWidth > xStart[pass] ? (value.mWidth - xStart[pass] + xStep[pass] - 1) / xStep[pass] : 0,
                                value.mHeight > yStart[pass] ? (value.mHeight - yStart[pass] + yStep[pass] - 1) / yStep[pass] : 0);
                    }
                }
                else if (type == "PLTE")
                    palette = true;
                else if (type == "IEND")
                    return idat && streamEnded && row == rowSizes.size() && rowOffset == 0 && offset == size
                        ? dimensions : std::nullopt;
            }
            return std::nullopt;
        }

        struct InteriorMetadata
        {
            std::uint64_t mWidth = 0;
            std::uint64_t mHeight = 0;
            std::string mId;
        };

        inline std::optional<InteriorMetadata> interiorMetadata(const std::filesystem::path& path)
        {
            std::ifstream file(path);
            if (!file)
                return std::nullopt;
            int version = 0;
            std::uint64_t widthTiles = 0, heightTiles = 0, tileSize = 0;
            InteriorMetadata result;
            unsigned int fields = 0;
            std::array<double, 3> minimum{}, maximum{};
            std::string line;
            while (std::getline(file, line))
            {
                std::istringstream input(line);
                std::string key;
                input >> key;
                if (key == "v:")
                    input >> version;
                else if (key == "wT:")
                    input >> widthTiles;
                else if (key == "hT:")
                    input >> heightTiles;
                else if (key == "tS:")
                    input >> tileSize;
                else if (key == "id:")
                {
                    if (!(input >> std::quoted(result.mId)))
                        return std::nullopt;
                }
                else if (key == "nA:" || key == "oX:" || key == "oY:" || key == "tSc:")
                {
                    double value = 0;
                    if (!(input >> value) || !std::isfinite(value) || (key == "tSc:" && value <= 0))
                        return std::nullopt;
                    fields |= key == "nA:" ? 1 : key == "oX:" ? 2 : key == "oY:" ? 4 : 8;
                }
                else if (key == "min:" || key == "max:")
                {
                    auto& values = key == "min:" ? minimum : maximum;
                    char open = 0, comma1 = 0, comma2 = 0, close = 0;
                    if (!(input >> open >> values[0] >> comma1 >> values[1] >> comma2 >> values[2] >> close)
                        || open != '[' || comma1 != ',' || comma2 != ',' || close != ']'
                        || !std::all_of(values.begin(), values.end(), [](double value) { return std::isfinite(value); }))
                        return std::nullopt;
                    fields |= key == "min:" ? 16 : 32;
                }
            }
            if (file.bad() || fields != 63 || version != 2 || tileSize == 0 || tileSize > MaxImageAxis
                || widthTiles == 0 || heightTiles == 0 || widthTiles > MaxImageAxis / tileSize
                || heightTiles > MaxImageAxis / tileSize)
                return std::nullopt;
            for (std::size_t axis = 0; axis < minimum.size(); ++axis)
                if (minimum[axis] > maximum[axis])
                    return std::nullopt;
            result.mWidth = widthTiles * tileSize;
            result.mHeight = heightTiles * tileSize;
            if (!validDimensions(result.mWidth, result.mHeight))
                return std::nullopt;
            return result;
        }

        inline bool completeInterior(const std::filesystem::path& directory, const std::string& stem,
            std::string_view expectedId = {})
        {
            const auto metadata = interiorMetadata(directory / (stem + ".yaml"));
            const auto image = pngDimensions(directory / (stem + ".png"));
            return metadata && image && metadata->mWidth == image->mWidth && metadata->mHeight == image->mHeight
                && (expectedId.empty() || metadata->mId.empty() || metadata->mId == expectedId);
        }

        inline void replaceFile(const std::filesystem::path& staged, const std::filesystem::path& destination)
        {
            // std::filesystem::rename cannot replace an existing file on Windows.
            std::filesystem::remove(destination);
            std::filesystem::rename(staged, destination);
        }

        inline void publishInterior(const std::filesystem::path& stagedImage,
            const std::filesystem::path& stagedMetadata, const std::filesystem::path& image,
            const std::filesystem::path& metadata)
        {
            // Metadata is the commit marker. Remove it before replacing the image
            // and publish it last, so an interrupted overwrite cannot appear done.
            std::filesystem::remove(metadata);
            replaceFile(stagedImage, image);
            std::filesystem::rename(stagedMetadata, metadata);
        }
    }
}

#endif
