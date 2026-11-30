#include "blockdecode.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace Vulkan
{
    namespace
    {
        using Texel = std::array<std::uint8_t, 4>;
        using Block = std::array<Texel, 16>;

        enum class Kind
        {
            None,
            Bc1,
            Bc1Alpha,
            Bc2,
            Bc3,
            Bc4,
            Bc5,
            Bc7,
        };

        Kind kindOf(VkFormat format)
        {
            switch (format)
            {
                case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
                case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
                    return Kind::Bc1;
                case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
                case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
                    return Kind::Bc1Alpha;
                case VK_FORMAT_BC2_UNORM_BLOCK:
                case VK_FORMAT_BC2_SRGB_BLOCK:
                    return Kind::Bc2;
                case VK_FORMAT_BC3_UNORM_BLOCK:
                case VK_FORMAT_BC3_SRGB_BLOCK:
                    return Kind::Bc3;
                case VK_FORMAT_BC4_UNORM_BLOCK:
                    return Kind::Bc4;
                case VK_FORMAT_BC5_UNORM_BLOCK:
                    return Kind::Bc5;
                case VK_FORMAT_BC7_UNORM_BLOCK:
                case VK_FORMAT_BC7_SRGB_BLOCK:
                    return Kind::Bc7;
                default:
                    return Kind::None;
            }
        }

        /// Little-endian, whatever the host.
        std::uint64_t readBits(const std::byte* at, std::size_t bytes)
        {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < bytes; ++i)
                value |= std::to_integer<std::uint64_t>(at[i]) << (8 * i);
            return value;
        }

        Texel expand565(unsigned colour)
        {
            const unsigned red = colour >> 11;
            const unsigned green = (colour >> 5) & 63u;
            const unsigned blue = colour & 31u;
            return { static_cast<std::uint8_t>((red << 3) | (red >> 2)),
                static_cast<std::uint8_t>((green << 2) | (green >> 4)),
                static_cast<std::uint8_t>((blue << 3) | (blue >> 2)), 255 };
        }

        /// BC2 and BC3 colours always take four entries.
        void decodeColours(const std::byte* block, bool alwaysFour, bool hole, Block& out)
        {
            const auto first = static_cast<unsigned>(readBits(block, 2));
            const auto second = static_cast<unsigned>(readBits(block + 2, 2));
            std::array<Texel, 4> palette{ expand565(first), expand565(second) };
            const bool four = alwaysFour || first > second;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const unsigned a = palette[0][channel];
                const unsigned b = palette[1][channel];
                palette[2][channel] = static_cast<std::uint8_t>(four ? (2 * a + b + 1) / 3 : (a + b + 1) / 2);
                palette[3][channel] = static_cast<std::uint8_t>(four ? (a + 2 * b + 1) / 3 : 0);
            }
            palette[2][3] = 255;
            palette[3][3] = four || !hole ? 255 : 0;
            const std::uint64_t indices = readBits(block + 4, 4);
            for (std::size_t texel = 0; texel < 16; ++texel)
                out[texel] = palette[(indices >> (2 * texel)) & 3u];
        }

        /// BC3 alpha and BC4 share this block.
        void decodeChannel(const std::byte* block, std::size_t channel, Block& out)
        {
            const unsigned first = std::to_integer<unsigned>(block[0]);
            const unsigned second = std::to_integer<unsigned>(block[1]);
            std::array<std::uint8_t, 8> palette{ static_cast<std::uint8_t>(first), static_cast<std::uint8_t>(second) };
            if (first > second)
                for (unsigned step = 1; step < 7; ++step)
                    palette[step + 1] = static_cast<std::uint8_t>(((7 - step) * first + step * second + 3) / 7);
            else
            {
                for (unsigned step = 1; step < 5; ++step)
                    palette[step + 1] = static_cast<std::uint8_t>(((5 - step) * first + step * second + 2) / 5);
                palette[6] = 0;
                palette[7] = 255;
            }
            const std::uint64_t indices = readBits(block + 2, 6);
            for (std::size_t texel = 0; texel < 16; ++texel)
                out[texel][channel] = palette[(indices >> (3 * texel)) & 7u];
        }

        struct Bc7Mode
        {
            unsigned mSubsets;
            unsigned mPartitionBits;
            unsigned mRotationBits;
            unsigned mSelectionBits;
            unsigned mColourBits;
            unsigned mAlphaBits;
            /// One parity bit per endpoint.
            bool mEndpointParity;
            /// One parity bit per subset.
            bool mSubsetParity;
            unsigned mIndexBits;
            unsigned mSecondIndexBits;
        };

        constexpr std::array<Bc7Mode, 8> sModes{ {
            { 3, 4, 0, 0, 4, 0, true, false, 3, 0 },
            { 2, 6, 0, 0, 6, 0, false, true, 3, 0 },
            { 3, 6, 0, 0, 5, 0, false, false, 2, 0 },
            { 2, 6, 0, 0, 7, 0, true, false, 2, 0 },
            { 1, 0, 2, 1, 5, 6, false, false, 2, 3 },
            { 1, 0, 2, 0, 7, 8, false, false, 2, 2 },
            { 1, 0, 0, 0, 7, 7, true, false, 4, 0 },
            { 2, 6, 0, 0, 5, 5, true, false, 2, 0 },
        } };

        /// Bit n set: texel n is in subset one.
        constexpr std::array<std::uint16_t, 64> sTwoSubsets{ 0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8,
            0xec80, 0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000, 0xf710, 0x008e, 0x7100, 0x08ce,
            0x008c, 0x7310, 0x3100, 0x8cce, 0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c, 0xaaaa,
            0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a, 0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c,
            0x9966, 0x0660, 0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c, 0x9336, 0x9cc6, 0x817e,
            0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22 };

        /// Two bits per texel name its subset.
        constexpr std::array<std::uint32_t, 64> sThreeSubsets{ 0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8,
            0xa5a50000, 0xa0a05050, 0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500, 0xaaaa5500, 0x90909090, 0x94949494,
            0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054, 0xa5a5a500, 0x55a0a0a0, 0xa8a85454, 0x6a6a4040,
            0xa4a45000, 0x1a1a0500, 0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414, 0x50a4a450,
            0x6a5a0200, 0xa9a58000, 0x5090a0a8, 0xa8a09050, 0x24242424, 0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50,
            0x500aa550, 0xaaaa4444, 0x66660000, 0xa5a0a5a0, 0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600, 0xaa444444,
            0x54a854a8, 0x95809580, 0x96969600, 0xa85454a8, 0x80959580, 0xaa141414, 0x96960000, 0xaaaa1414, 0xa05050a0,
            0xa0a5a5a0, 0x96000000, 0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254 };

        /// Anchor texels; subset zero always anchors texel zero.
        constexpr std::array<std::uint8_t, 64> sTwoAnchors{ 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
            15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2, 15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6,
            6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15 };
        constexpr std::array<std::uint8_t, 64> sThreeAnchorsOne{ 3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3,
            3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15, 8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3,
            15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3 };
        constexpr std::array<std::uint8_t, 64> sThreeAnchorsTwo{ 15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15,
            8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8, 15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6,
            6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8 };

        constexpr std::array<unsigned, 4> sWeights2{ 0, 21, 43, 64 };
        constexpr std::array<unsigned, 8> sWeights3{ 0, 9, 18, 27, 37, 46, 55, 64 };
        constexpr std::array<unsigned, 16> sWeights4{ 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

        class BitReader
        {
        public:
            explicit BitReader(const std::byte* block)
                : mLow(readBits(block, 8))
                , mHigh(readBits(block + 8, 8))
            {
            }

            /// Fields are at most eight bits wide.
            unsigned take(unsigned count)
            {
                if (count == 0 || count > 8 || mPosition + count > 128)
                    return 0;
                const unsigned start = mPosition;
                std::uint64_t value = start < 64 ? mLow >> start : mHigh >> (start - 64);
                if (start < 64 && start + count > 64)
                    value |= mHigh << (64 - start);
                mPosition += count;
                return static_cast<unsigned>(value) & ((1u << count) - 1);
            }

        private:
            std::uint64_t mLow;
            std::uint64_t mHigh;
            unsigned mPosition = 0;
        };

        /// Replicates the top bits; no bits reads opaque.
        unsigned widen(unsigned value, unsigned bits)
        {
            if (bits == 0)
                return 255;
            return (value << (8 - bits)) | (value >> (2 * bits - 8));
        }

        std::uint8_t interpolate(unsigned first, unsigned second, unsigned bits, unsigned index)
        {
            const unsigned weight = bits == 2 ? sWeights2[index] : bits == 3 ? sWeights3[index] : sWeights4[index];
            return static_cast<std::uint8_t>(((64 - weight) * first + weight * second + 32) >> 6);
        }

        void decodeBc7(const std::byte* block, Block& out)
        {
            BitReader bits(block);
            unsigned mode = 0;
            while (mode < 8 && bits.take(1) == 0)
                ++mode;
            // A reserved mode decodes to transparent black.
            if (mode == 8)
            {
                out.fill(Texel{ 0, 0, 0, 0 });
                return;
            }
            const Bc7Mode& info = sModes[mode];
            const unsigned partition = bits.take(info.mPartitionBits);
            const unsigned rotation = bits.take(info.mRotationBits);
            const unsigned selection = bits.take(info.mSelectionBits);

            const unsigned count = info.mSubsets * 2;
            std::array<std::array<unsigned, 4>, 6> ends{};
            for (std::size_t channel = 0; channel < 3; ++channel)
                for (unsigned end = 0; end < count; ++end)
                    ends[end][channel] = bits.take(info.mColourBits);
            for (unsigned end = 0; end < count; ++end)
                ends[end][3] = bits.take(info.mAlphaBits);

            unsigned colourBits = info.mColourBits;
            unsigned alphaBits = info.mAlphaBits;
            if (info.mEndpointParity || info.mSubsetParity)
            {
                std::array<unsigned, 6> parity{};
                for (unsigned end = 0; end < count; ++end)
                    parity[end] = info.mEndpointParity || end % 2 == 0 ? bits.take(1) : parity[end - 1];
                for (unsigned end = 0; end < count; ++end)
                    for (unsigned& channel : ends[end])
                        channel = (channel << 1) | parity[end];
                ++colourBits;
                alphaBits += alphaBits != 0 ? 1 : 0;
            }
            for (std::array<unsigned, 4>& end : ends)
            {
                for (std::size_t channel = 0; channel < 3; ++channel)
                    end[channel] = widen(end[channel], colourBits);
                end[3] = widen(end[3], alphaBits);
            }

            const auto subsetOf = [&](unsigned texel) -> unsigned {
                if (info.mSubsets == 2)
                    return (sTwoSubsets[partition] >> texel) & 1u;
                if (info.mSubsets == 3)
                    return (sThreeSubsets[partition] >> (2 * texel)) & 3u;
                return 0;
            };
            const std::array<unsigned, 3> anchors{ 0,
                info.mSubsets == 2 ? sTwoAnchors[partition] : sThreeAnchorsOne[partition],
                sThreeAnchorsTwo[partition] };
            // An anchor index drops its top bit.
            std::array<unsigned, 16> primary{};
            std::array<unsigned, 16> secondary{};
            for (unsigned texel = 0; texel < 16; ++texel)
                primary[texel] = bits.take(info.mIndexBits - (texel == anchors[subsetOf(texel)] ? 1 : 0));
            if (info.mSecondIndexBits != 0)
                for (unsigned texel = 0; texel < 16; ++texel)
                    secondary[texel] = bits.take(info.mSecondIndexBits - (texel == 0 ? 1 : 0));

            for (unsigned texel = 0; texel < 16; ++texel)
            {
                const unsigned subset = subsetOf(texel);
                const std::array<unsigned, 4>& first = ends[std::size_t{ 2 } * subset];
                const std::array<unsigned, 4>& second = ends[std::size_t{ 2 } * subset + 1];
                unsigned colourIndex = primary[texel];
                unsigned colourWidth = info.mIndexBits;
                unsigned alphaIndex = primary[texel];
                unsigned alphaWidth = info.mIndexBits;
                // The selection bit swaps which set colour takes.
                if (info.mSecondIndexBits != 0 && selection == 0)
                {
                    alphaIndex = secondary[texel];
                    alphaWidth = info.mSecondIndexBits;
                }
                else if (info.mSecondIndexBits != 0)
                {
                    colourIndex = secondary[texel];
                    colourWidth = info.mSecondIndexBits;
                }
                Texel& result = out[texel];
                for (std::size_t channel = 0; channel < 3; ++channel)
                    result[channel] = interpolate(first[channel], second[channel], colourWidth, colourIndex);
                result[3] = interpolate(first[3], second[3], alphaWidth, alphaIndex);
                if (rotation != 0)
                    std::swap(result[3], result[rotation - 1]);
            }
        }

        void decodeBlock(Kind kind, const std::byte* source, Block& block)
        {
            switch (kind)
            {
                case Kind::Bc1:
                case Kind::Bc1Alpha:
                    decodeColours(source, false, kind == Kind::Bc1Alpha, block);
                    break;
                case Kind::Bc2:
                {
                    decodeColours(source + 8, true, false, block);
                    const std::uint64_t alphas = readBits(source, 8);
                    for (std::size_t texel = 0; texel < 16; ++texel)
                        block[texel][3] = static_cast<std::uint8_t>(((alphas >> (4 * texel)) & 15u) * 17);
                    break;
                }
                case Kind::Bc3:
                    decodeColours(source + 8, true, false, block);
                    decodeChannel(source, 3, block);
                    break;
                case Kind::Bc4:
                    decodeChannel(source, 0, block);
                    break;
                case Kind::Bc5:
                    decodeChannel(source, 0, block);
                    decodeChannel(source + 8, 1, block);
                    break;
                case Kind::Bc7:
                    decodeBc7(source, block);
                    break;
                case Kind::None:
                    break;
            }
        }
    }

    VkFormat decodedFormat(VkFormat format)
    {
        switch (format)
        {
            case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
            case VK_FORMAT_BC2_SRGB_BLOCK:
            case VK_FORMAT_BC3_SRGB_BLOCK:
            case VK_FORMAT_BC7_SRGB_BLOCK:
                return VK_FORMAT_R8G8B8A8_SRGB;
            case VK_FORMAT_BC4_UNORM_BLOCK:
                return VK_FORMAT_R8_UNORM;
            case VK_FORMAT_BC5_UNORM_BLOCK:
                return VK_FORMAT_R8G8_UNORM;
            default:
                return kindOf(format) == Kind::None ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8B8A8_UNORM;
        }
    }

    std::vector<std::byte> decodeBlocks(
        VkFormat format, const std::byte* source, std::uint32_t width, std::uint32_t height, std::uint32_t depth)
    {
        const Kind kind = kindOf(format);
        if (kind == Kind::None)
            return {};
        const std::size_t channels = kind == Kind::Bc4 ? 1 : kind == Kind::Bc5 ? 2 : 4;
        const std::size_t blockBytes = kind == Kind::Bc1 || kind == Kind::Bc1Alpha || kind == Kind::Bc4 ? 8 : 16;
        std::vector<std::byte> result(std::size_t{ width } * height * depth * channels);
        Block block{};
        for (std::uint32_t slice = 0; slice < depth; ++slice)
            for (std::uint32_t row = 0; row < height; row += 4)
                for (std::uint32_t column = 0; column < width; column += 4)
                {
                    decodeBlock(kind, source, block);
                    source += blockBytes;
                    for (std::uint32_t y = row; y < std::min(row + 4, height); ++y)
                        for (std::uint32_t x = column; x < std::min(column + 4, width); ++x)
                        {
                            const Texel& texel = block[std::size_t{ y - row } * 4 + (x - column)];
                            std::byte* out
                                = result.data() + ((std::size_t{ slice } * height + y) * width + x) * channels;
                            for (std::size_t channel = 0; channel < channels; ++channel)
                                out[channel] = std::byte{ texel[channel] };
                        }
                }
        return result;
    }
}
