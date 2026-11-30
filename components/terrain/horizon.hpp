#ifndef OPENMW_COMPONENTS_TERRAIN_HORIZON_H
#define OPENMW_COMPONENTS_TERRAIN_HORIZON_H

#include <cstdint>
#include <functional>
#include <numbers>
#include <span>
#include <string_view>
#include <vector>

/// Terrain horizon angles, a function of the heightmap alone.
namespace Terrain::Horizon
{
    /// How one cell lays out its heights.
    struct Grid
    {
        /// Vertices per cell side, a power of two plus one.
        int mVertices = 65;
        float mCellSize = 8192.f;
        /// What a cell without land reads.
        float mFill = 0.f;
    };

    /// What one cell's horizon holds.
    struct Options
    {
        /// Samples along a cell side.
        int mSamples = 64;
        int mDirections = 16;
        /// First direction's azimuth, radians from east toward north.
        float mAzimuth = 0.f;
        /// Azimuths covered; under a full turn both ends are stored.
        float mSpan = 2.f * std::numbers::pi_v<float>;
        /// Farthest a caster may stand.
        float mRadius = 81920.f;
        /// Distance per footprint width, up to 8; zero marches vertices.
        int mShare = 8;
    };

    /// One cell's values by cell index; empty when absent.
    using Cells = std::function<std::span<const float>(int x, int y)>;

    /// Distance a stored reach of one decodes to.
    inline constexpr float sReachScale = 81920.f;

    /// Detail and window a device can hold.
    struct Fit
    {
        int mSamples = 0;
        int mDirections = 0;
        /// Cells around the camera's; zero leaves the term unused.
        int mRadius = 0;
    };

    /// Lowers detail, then the window, to a 3D image limit.
    Fit fitVolume(const Fit& wanted, std::uint32_t limit);

    /// Whether a quality setting asks for high detail here.
    bool highDetail(std::string_view quality);

    /// Coarse maxima of one cell, finest level first.
    std::vector<float> summarize(const Grid& grid, std::span<const float> heights);

    /// Heights around one cell: fine nearby, coarse beyond.
    class Field
    {
    public:
        /// Empty heights read the fill; empty coarse derives them.
        Field(const Grid& grid, int cellX, int cellY, int reach, int fine, const Cells& heights,
            const Cells& coarse = {});

        /// Encoded angles, direction by direction, rows of samples.
        /// @param reaches Distance to the caster setting each angle.
        void compute(const Options& options, std::span<std::uint8_t> out, std::span<std::uint8_t> reaches = {}) const;

        /// Ground heights as half floats, rows of samples.
        void ground(const Options& options, std::span<std::uint16_t> out) const;

    private:
        struct Level
        {
            std::vector<float> mValues;
            int mSize = 0;
            /// Window vertices before the level's first texel.
            int mOffset = 0;
        };

        const float& at(const Level& level, int x, int y) const;

        /// Height at a point, in vertices from the window corner.
        float height(float x, float y) const;

        /// Highest height of the level texel holding the point.
        float highest(int level, float x, float y) const;

        Grid mGrid;
        int mReach = 0;
        /// Vertices of the fine block, then every level.
        Level mVertices;
        std::vector<Level> mLevels;
    };

    /// Elevation angle of a normalized byte, finer near the ground.
    float decode(float value);

    /// The receiver's horizon at samples from the tile corner.
    float horizonAt(std::span<const std::uint8_t> tile, const Options& options, float x, float y, float azimuth);
}

#endif
