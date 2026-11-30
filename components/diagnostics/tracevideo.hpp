#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_TRACEVIDEO_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_TRACEVIDEO_H

#include "tracerecorder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace osg
{
    class Image;
}

namespace Diagnostics
{
    /// Reduced frames a second while a trace records.
    inline constexpr double sVideoRate = 10;
    /// Seconds between full-size keyframes.
    inline constexpr double sKeySeconds = 2;

    enum class ShotKind
    {
        /// The reduced frame, P1.
        Frame,
        /// The frame at full size, P2.
        Key,
        /// The reduced depth, P2.
        Depth,
    };

    /// One trace video readback, rows top-down.
    struct TraceShot
    {
        ShotKind mKind = ShotKind::Frame;
        /// RGBA texels, or one float per depth texel.
        std::vector<std::byte> mBytes;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        /// The colour texels are BGRA.
        bool mSwap = false;
        unsigned mFrame = 0;
        double mWallTime = 0;
    };

    /// Fills an RGB image from top-down four-byte texels.
    void readbackToImage(const std::byte* bytes, std::size_t width, std::size_t height, bool swap, osg::Image& image);

    /// Encodes an image as png or jpg.
    using ImageEncoder = std::function<std::string(const osg::Image& image, const std::string& format, int quality)>;

    // Files a trace's video under a byte budget.
    class TraceVideo
    {
    public:
        /// Video bytes past which P2 shots drop.
        static constexpr std::size_t sOptionalBytes = std::size_t{ 3 } * 1024 * 1024;
        /// Video bytes past which frames drop too.
        static constexpr std::size_t sBudgetBytes = std::size_t{ 6 } * 1024 * 1024;

        /// @param lines Watermark lines; the third gains frame and time.
        void start(ImageEncoder encoder, const std::array<std::string, 3>& lines, bool watermark, double wallTime);

        /// The recorder's worker calls this.
        void add(const TraceShot& shot, TraceFiles& files);

        /// Shots the budget or the encoder dropped.
        std::size_t dropped() const;

        /// Counts and formats for video/video.json.
        std::string summary() const;

    private:
        std::string encode(const TraceShot& shot) const;

        ImageEncoder mEncoder;
        std::array<std::string, 3> mLines;
        bool mWatermark = false;
        double mStart = 0;
        std::size_t mBytes = 0;
        std::array<std::size_t, 3> mStored{};
        std::array<std::size_t, 3> mDropped{};
    };
}

#endif
