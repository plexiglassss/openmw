#include "tracevideo.hpp"

#include "json.hpp"
#include "watermark.hpp"

#include <components/debug/debuglog.hpp>

#include <osg/Image>
#include <osg/ref_ptr>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <numeric>
#include <string_view>

namespace Diagnostics
{
    namespace
    {
        constexpr std::array<std::string_view, 3> sKindNames{ "frame", "key", "depth" };
        constexpr std::array<std::string_view, 3> sFolders{ "", "key/", "depth/" };
        /// Octaves of stored depth from level 255 to 0.
        constexpr double sDepthOctaves = 24;
        constexpr int sQuality = 85;

        /// Zero is the sky; reversed depth falls with distance.
        unsigned char depthLevel(float stored)
        {
            if (!(stored > 0.f))
                return 0;
            const double level = 255.0 + 255.0 / sDepthOctaves * std::log2(static_cast<double>(stored));
            return static_cast<unsigned char>(std::clamp(std::lround(level), 1L, 255L));
        }

        void writeKinds(Json& json, std::string_view name, const std::array<std::size_t, 3>& counts)
        {
            json.key(name).beginObject();
            for (std::size_t kind = 0; kind < counts.size(); ++kind)
                json.key(sKindNames[kind]).value(static_cast<double>(counts[kind]));
            json.endObject();
        }
    }

    void TraceVideo::start(
        ImageEncoder encoder, const std::array<std::string, 3>& lines, bool watermark, double wallTime)
    {
        mEncoder = std::move(encoder);
        mLines = lines;
        mWatermark = watermark;
        mStart = wallTime;
        mBytes = 0;
        mStored = {};
        mDropped = {};
    }

    void TraceVideo::add(const TraceShot& shot, TraceFiles& files)
    {
        const auto kind = static_cast<std::size_t>(shot.mKind);
        const std::size_t limit = shot.mKind == ShotKind::Frame ? sBudgetBytes : sOptionalBytes;
        std::string encoded;
        try
        {
            if (mBytes < limit)
                encoded = encode(shot);
        }
        catch (const std::exception& error)
        {
            Log(Debug::Warning) << "The trace video lost frame " << shot.mFrame << ": " << error.what();
        }
        if (encoded.empty() || mBytes + encoded.size() > limit)
        {
            ++mDropped[kind];
            return;
        }
        const std::string path = std::format(
            "video/{}{:06}.{}", sFolders[kind], mStored[kind]++, shot.mKind == ShotKind::Depth ? "png" : "jpg");
        mBytes += encoded.size();
        files[path] = std::move(encoded);

        Json json;
        json.beginObject();
        json.key("frame").value(static_cast<double>(shot.mFrame));
        json.key("wall_time").value(shot.mWallTime);
        json.pair("kind", sKindNames[kind]);
        json.pair("file", path);
        json.key("width").value(static_cast<double>(shot.mWidth));
        json.key("height").value(static_cast<double>(shot.mHeight));
        json.endObject();
        std::string& index = files["video/index.jsonl"];
        index += json.text();
        index += '\n';
    }

    std::size_t TraceVideo::dropped() const
    {
        return std::accumulate(mDropped.begin(), mDropped.end(), std::size_t{ 0 });
    }

    std::string TraceVideo::summary() const
    {
        Json json;
        json.beginObject();
        json.key("rate").value(sVideoRate);
        json.key("key_seconds").value(sKeySeconds);
        json.key("quality").value(static_cast<double>(sQuality));
        json.key("bytes").value(static_cast<double>(mBytes));
        json.key("budget").beginObject();
        json.key("P1").value(static_cast<double>(sBudgetBytes));
        json.key("P2").value(static_cast<double>(sOptionalBytes));
        json.endObject();
        writeKinds(json, "stored", mStored);
        writeKinds(json, "dropped", mDropped);
        json.pair("index", "frame, wall_time, kind, file, width, height");
        json.pair("depth", "255 + 255 / 24 * log2(reversed depth), 0 is sky");
        json.endObject();
        return json.text();
    }

    void readbackToImage(const std::byte* bytes, std::size_t width, std::size_t height, bool swap, osg::Image& image)
    {
        image.allocateImage(static_cast<int>(width), static_cast<int>(height), 1, GL_RGB, GL_UNSIGNED_BYTE);
        // The readback is top-down, the image bottom-up.
        for (std::size_t row = 0; row < height; ++row)
        {
            const auto* source = reinterpret_cast<const unsigned char*>(bytes) + row * width * 4;
            unsigned char* const target = image.data(0, static_cast<int>(height - 1 - row));
            for (std::size_t texel = 0; texel < width; ++texel)
            {
                const unsigned char* const colour = source + texel * 4;
                target[texel * 3 + 0] = swap ? colour[2] : colour[0];
                target[texel * 3 + 1] = colour[1];
                target[texel * 3 + 2] = swap ? colour[0] : colour[2];
            }
        }
    }

    std::string TraceVideo::encode(const TraceShot& shot) const
    {
        const bool depth = shot.mKind == ShotKind::Depth;
        const std::size_t width = shot.mWidth;
        const std::size_t height = shot.mHeight;
        osg::ref_ptr<osg::Image> image = new osg::Image;
        if (!depth)
            readbackToImage(shot.mBytes.data(), width, height, shot.mSwap, *image);
        else
        {
            image->allocateImage(static_cast<int>(width), static_cast<int>(height), 1, GL_LUMINANCE, GL_UNSIGNED_BYTE);
            for (std::size_t row = 0; row < height; ++row)
            {
                const auto* source = reinterpret_cast<const unsigned char*>(shot.mBytes.data()) + row * width * 4;
                unsigned char* const target = image->data(0, static_cast<int>(height - 1 - row));
                for (std::size_t texel = 0; texel < width; ++texel)
                {
                    float stored = 0;
                    std::memcpy(&stored, source + texel * 4, sizeof(stored));
                    target[texel] = depthLevel(stored);
                }
            }
        }
        if (mWatermark && !depth)
        {
            std::array<std::string, 3> lines = mLines;
            lines[2] = std::format("{} f{} +{:.2f}s", lines[2], shot.mFrame, shot.mWallTime - mStart);
            drawWatermark(image->data(), image->s(), image->t(), 3, lines);
        }
        image->dirty();
        return mEncoder(*image, depth ? "png" : "jpg", depth ? 0 : sQuality);
    }
}
