#ifndef OPENMW_COMPONENTS_MISC_PCMWAVE_H
#define OPENMW_COMPONENTS_MISC_PCMWAVE_H

#include <bit>
#include <cstdint>
#include <istream>
#include <string_view>
#include <vector>

namespace Misc
{
    // Only small, single-data-chunk, uncompressed S16 effects. Do not guess
    // at broken headers or other formats. Leave the destination untouched on
    // a miss so the usual decoder can open the file with all its workarounds.
    inline bool readPcmWave(std::istream& stream, std::vector<char>& samples, int& rate, int& channels)
    {
        if constexpr (std::endian::native != std::endian::little)
            return false;
        const auto u16 = [](const char* p) -> std::uint32_t {
            return static_cast<unsigned char>(p[0]) | (static_cast<unsigned char>(p[1]) << 8);
        };
        const auto u32 = [&](const char* p) { return u16(p) | (u16(p + 2) << 16); };
        char header[12];
        if (!stream.read(header, sizeof(header)) || std::string_view(header, 4) != "RIFF"
            || std::string_view(header + 8, 4) != "WAVE")
            return false;
        const auto size = u32(header + 4);
        if (size < 38 || size > 4u * 1024 * 1024)
            return false;

        std::uint32_t left = size - 4;
        std::uint32_t count = 0;
        std::uint32_t hz = 0;
        std::vector<char> pcm;
        for (unsigned int chunks = 0; left != 0; ++chunks)
        {
            if (chunks >= 32 || left < 8 || !stream.read(header, 8))
                return false;
            left -= 8;
            const std::string_view id(header, 4);
            const auto length = u32(header + 4);
            if (length > left || length + (length & 1u) > left)
                return false;
            left -= length + (length & 1u);
            if (id == "fmt ")
            {
                char fmt[18];
                if (count || (length != 16 && length != 18) || !stream.read(fmt, length)
                    || u16(fmt) != 1 || u16(fmt + 14) != 16 || (length == 18 && u16(fmt + 16) != 0))
                    return false;
                count = u16(fmt + 2);
                hz = u32(fmt + 4);
                if ((count != 1 && count != 2) || hz < 8000 || hz > 192000
                    || u16(fmt + 12) != count * 2 || u32(fmt + 8) != count * hz * 2)
                    return false;
            }
            else if (id == "data")
            {
                if (!count || !length || !pcm.empty() || length % (count * 2) != 0)
                    return false;
                pcm.resize(length);
                if (!stream.read(pcm.data(), length))
                    return false;
            }
            else
            {
                if (id != "LIST" && id != "JUNK" && id != "fact" && id != "smpl"
                    && id != "inst" && id != "acid" && id != "id3 " && id != "bext")
                    return false;
                auto skip = length + (length & 1u);
                if (id == "LIST")
                {
                    char kind[4];
                    if (length < 4 || !stream.read(kind, 4) || std::string_view(kind, 4) == "wavl")
                        return false;
                    skip -= 4;
                }
                stream.ignore(skip);
                if (stream.gcount() != static_cast<std::streamsize>(skip))
                    return false;
            }
        }
        if (pcm.empty() || stream.peek() != std::char_traits<char>::eof() || stream.bad())
            return false;
        channels = static_cast<int>(count);
        rate = static_cast<int>(hz);
        samples.swap(pcm);
        return true;
    }
}

#endif
