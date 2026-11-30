#include "pngtext.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace Diagnostics
{
    namespace
    {
        constexpr std::array<unsigned char, 8> sSignature = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };

        void putBig(std::string& out, std::uint32_t value)
        {
            for (int i = 3; i >= 0; --i)
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
        }

        std::uint32_t readBig(std::string_view data, std::size_t at)
        {
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < 4; ++i)
                value = (value << 8) | static_cast<unsigned char>(data[at + i]);
            return value;
        }
    }

    std::string insertPngComment(std::string_view png, std::string_view comment)
    {
        if (png.size() < sSignature.size() + 12 || std::memcmp(png.data(), sSignature.data(), sSignature.size()) != 0)
            return std::string(png);

        const std::size_t headerStart = sSignature.size();
        const std::uint32_t headerLength = readBig(png, headerStart);
        const std::size_t insertAt = headerStart + 12 + headerLength;
        if (insertAt > png.size())
            return std::string(png);

        // iTXt holds UTF-8; tEXt is Latin-1.
        std::string chunk;
        chunk += "Comment";
        chunk.append(5, '\0');
        chunk += comment;

        std::string out;
        out.reserve(png.size() + chunk.size() + 12);
        out += png.substr(0, insertAt);
        putBig(out, static_cast<std::uint32_t>(chunk.size()));
        const std::string typed = "iTXt" + chunk;
        out += typed;
        putBig(out,
            static_cast<std::uint32_t>(
                crc32(0, reinterpret_cast<const Bytef*>(typed.data()), static_cast<uInt>(typed.size()))));
        out += png.substr(insertAt);
        return out;
    }

    std::string insertJpegComment(std::string_view jpeg, std::string_view comment)
    {
        if (jpeg.size() < 2 || static_cast<unsigned char>(jpeg[0]) != 0xff
            || static_cast<unsigned char>(jpeg[1]) != 0xd8)
            return std::string(jpeg);

        const std::size_t length = std::min<std::size_t>(comment.size(), 0xfffc) + 2;
        std::string out;
        out.reserve(jpeg.size() + length + 2);
        out += jpeg.substr(0, 2);
        out.push_back(static_cast<char>(0xff));
        out.push_back(static_cast<char>(0xfe));
        out.push_back(static_cast<char>((length >> 8) & 0xff));
        out.push_back(static_cast<char>(length & 0xff));
        out += comment.substr(0, length - 2);
        out += jpeg.substr(2);
        return out;
    }
}
