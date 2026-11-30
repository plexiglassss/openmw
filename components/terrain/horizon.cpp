#include "horizon.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <limits>
#include <numbers>

#include <components/misc/thread.hpp>

namespace Terrain::Horizon
{
    namespace
    {
        int quads(const Grid& grid)
        {
            return grid.mVertices - 1;
        }

        int topLevel(const Grid& grid)
        {
            return std::countr_zero(static_cast<unsigned>(quads(grid)));
        }

        /// One texel per footprint, finest level first.
        struct Step
        {
            float mDistance = 0.f;
            int mLevel = 0;
        };

        std::vector<Step> makeSteps(const Grid& grid, const Options& options)
        {
            const float reach = options.mRadius / (grid.mCellSize / static_cast<float>(quads(grid)));
            std::vector<Step> steps;
            const int share = options.mShare;
            // A wider share leaves the fine block.
            assert(share <= 8);
            int distance = 1;
            while (static_cast<float>(distance) <= reach)
            {
                int level = 0;
                if (share > 0)
                    while (level < topLevel(grid) && distance >= (share << (level + 1)))
                        ++level;
                steps.push_back({ static_cast<float>(distance), level });
                distance += 1 << level;
            }
            return steps;
        }

        /// Azimuth of one stored direction.
        double azimuthOf(const Options& options, int direction)
        {
            const bool closed = options.mSpan < 2 * std::numbers::pi_v<float>;
            const int gaps = closed ? options.mDirections - 1 : options.mDirections;
            return options.mAzimuth + static_cast<double>(options.mSpan) * direction / std::max(gaps, 1);
        }

        std::uint8_t encode(float angle)
        {
            const float share = std::clamp(angle / (0.5f * std::numbers::pi_v<float>), 0.f, 1.f);
            return static_cast<std::uint8_t>(std::lround(std::sqrt(share) * 255.f));
        }

        std::uint8_t encodeReach(float distance)
        {
            const float share = std::clamp(distance / sReachScale, 0.f, 1.f);
            return static_cast<std::uint8_t>(std::lround(std::sqrt(share) * 255.f));
        }

        /// Rounds to the nearest half; tiny values read zero.
        std::uint16_t toHalf(float value)
        {
            const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
            const std::uint32_t sign = (bits >> 16) & 0x8000u;
            const int exponent = static_cast<int>((bits >> 23) & 0xffu) - 127 + 15;
            const std::uint32_t mantissa = bits & 0x7fffffu;
            if (exponent <= 0)
                return static_cast<std::uint16_t>(sign);
            if (exponent >= 30)
                return static_cast<std::uint16_t>(sign | 0x7bffu);
            std::uint32_t half = sign | (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13);
            // A carry into the exponent still rounds right.
            if ((mantissa & 0x1000u) != 0)
                ++half;
            return static_cast<std::uint16_t>(half);
        }

        /// First level the coarse maxima hold.
        int firstCoarse(const Grid& grid)
        {
            return topLevel(grid) - 3;
        }
    }

    Fit fitVolume(const Fit& wanted, std::uint32_t limit)
    {
        // Each direction is a slice, far fewer than the side.
        const auto fits
            = [&](const Fit& fit) { return static_cast<std::uint32_t>((2 * fit.mRadius + 1) * fit.mSamples) <= limit; };
        if (fits(wanted))
            return wanted;
        // Low detail first, then fewer cells.
        Fit result = wanted;
        result.mSamples = std::min(wanted.mSamples, 32);
        result.mDirections = std::min(wanted.mDirections, 8);
        if (fits(result))
            return result;
        const int across = static_cast<int>(limit) / result.mSamples;
        result.mRadius = std::clamp((across - 1) / 2, 0, wanted.mRadius);
        return result;
    }

    bool highDetail(std::string_view quality)
    {
        if (quality != "auto")
            return quality == "high";
        // Eight threads and an 8 GB machine afford high detail.
        return Misc::getUsableThreadCount() >= 8 && Misc::getPhysicalMemoryBytes() >= (std::uint64_t{ 7 } << 30);
    }

    std::vector<float> summarize(const Grid& grid, std::span<const float> heights)
    {
        const int quadCount = quads(grid);
        const int first = firstCoarse(grid);
        const int top = topLevel(grid);
        std::vector<float> result;
        std::vector<float> below;
        for (int level = first; level <= top; ++level)
        {
            const int size = quadCount >> level;
            std::vector<float> values(static_cast<std::size_t>(size) * size, grid.mFill);
            if (!heights.empty())
            {
                for (int y = 0; y < size; ++y)
                    for (int x = 0; x < size; ++x)
                    {
                        float high = std::numeric_limits<float>::lowest();
                        if (level == first)
                        {
                            const int span = 1 << level;
                            for (int v = y * span; v <= (y + 1) * span; ++v)
                                for (int u = x * span; u <= (x + 1) * span; ++u)
                                    high = std::max(high, heights[static_cast<std::size_t>(v) * grid.mVertices + u]);
                        }
                        else
                        {
                            const int wide = size * 2;
                            for (int v = y * 2; v <= y * 2 + 1; ++v)
                                for (int u = x * 2; u <= x * 2 + 1; ++u)
                                    high = std::max(high, below[static_cast<std::size_t>(v) * wide + u]);
                        }
                        values[static_cast<std::size_t>(y) * size + x] = high;
                    }
            }
            result.insert(result.end(), values.begin(), values.end());
            below = std::move(values);
        }
        return result;
    }

    Field::Field(const Grid& grid, int cellX, int cellY, int reach, int fine, const Cells& heights, const Cells& coarse)
        : mGrid(grid)
        , mReach(reach)
    {
        const int quadCount = quads(grid);
        const int fineCells = std::min(fine, reach);
        const int first = firstCoarse(grid);
        const int top = topLevel(grid);

        mVertices.mSize = (2 * fineCells + 1) * quadCount + 1;
        mVertices.mOffset = (mReach - fineCells) * quadCount;
        mVertices.mValues.assign(static_cast<std::size_t>(mVertices.mSize) * mVertices.mSize, grid.mFill);
        // Land wins over a missing neighbour's shared edge.
        for (int pass = 0; pass < 2; ++pass)
            for (int dy = -fineCells; dy <= fineCells; ++dy)
                for (int dx = -fineCells; dx <= fineCells; ++dx)
                {
                    const std::span<const float> cell = heights(cellX + dx, cellY + dy);
                    if (cell.empty() != (pass == 0))
                        continue;
                    const int baseX = (dx + fineCells) * quadCount;
                    const int baseY = (dy + fineCells) * quadCount;
                    for (int v = 0; v <= quadCount; ++v)
                        for (int u = 0; u <= quadCount; ++u)
                            mVertices.mValues[static_cast<std::size_t>(baseY + v) * mVertices.mSize + baseX + u]
                                = cell.empty() ? grid.mFill : cell[static_cast<std::size_t>(v) * grid.mVertices + u];
                }

        mLevels.resize(static_cast<std::size_t>(top) + 1);
        for (int level = 1; level < first; ++level)
        {
            Level& target = mLevels[level];
            target.mSize = (2 * fineCells + 1) * (quadCount >> level);
            target.mOffset = mVertices.mOffset;
            target.mValues.resize(static_cast<std::size_t>(target.mSize) * target.mSize);
            for (int y = 0; y < target.mSize; ++y)
                for (int x = 0; x < target.mSize; ++x)
                {
                    float high = std::numeric_limits<float>::lowest();
                    if (level == 1)
                    {
                        for (int v = y * 2; v <= y * 2 + 2; ++v)
                            for (int u = x * 2; u <= x * 2 + 2; ++u)
                                high = std::max(high, at(mVertices, u, v));
                    }
                    else
                    {
                        for (int v = y * 2; v <= y * 2 + 1; ++v)
                            for (int u = x * 2; u <= x * 2 + 1; ++u)
                                high = std::max(high, at(mLevels[level - 1], u, v));
                    }
                    target.mValues[static_cast<std::size_t>(y) * target.mSize + x] = high;
                }
        }

        const int side = 2 * mReach + 1;
        for (int level = first; level <= top; ++level)
        {
            Level& target = mLevels[level];
            target.mSize = side * (quadCount >> level);
            target.mValues.resize(static_cast<std::size_t>(target.mSize) * target.mSize);
        }
        std::vector<float> derived;
        for (int dy = -mReach; dy <= mReach; ++dy)
            for (int dx = -mReach; dx <= mReach; ++dx)
            {
                std::span<const float> summary = coarse ? coarse(cellX + dx, cellY + dy) : std::span<const float>();
                if (summary.empty())
                {
                    derived = summarize(grid, heights(cellX + dx, cellY + dy));
                    summary = derived;
                }
                std::size_t read = 0;
                for (int level = first; level <= top; ++level)
                {
                    Level& target = mLevels[level];
                    const int size = quadCount >> level;
                    const int baseX = (dx + mReach) * size;
                    const int baseY = (dy + mReach) * size;
                    for (int y = 0; y < size; ++y)
                        for (int x = 0; x < size; ++x)
                            target.mValues[static_cast<std::size_t>(baseY + y) * target.mSize + baseX + x]
                                = summary[read++];
                }
            }
    }

    const float& Field::at(const Level& level, int x, int y) const
    {
        x = std::clamp(x, 0, level.mSize - 1);
        y = std::clamp(y, 0, level.mSize - 1);
        return level.mValues[static_cast<std::size_t>(y) * level.mSize + x];
    }

    float Field::height(float x, float y) const
    {
        const float localX = x - static_cast<float>(mVertices.mOffset);
        const float localY = y - static_cast<float>(mVertices.mOffset);
        const float floorX = std::floor(localX);
        const float floorY = std::floor(localY);
        const int u = static_cast<int>(floorX);
        const int v = static_cast<int>(floorY);
        const float fx = localX - floorX;
        const float fy = localY - floorY;
        const float low = at(mVertices, u, v) + (at(mVertices, u + 1, v) - at(mVertices, u, v)) * fx;
        const float high = at(mVertices, u, v + 1) + (at(mVertices, u + 1, v + 1) - at(mVertices, u, v + 1)) * fx;
        return low + (high - low) * fy;
    }

    float Field::highest(int level, float x, float y) const
    {
        const Level& source = mLevels[level];
        const float scale = 1.f / static_cast<float>(1 << level);
        const int u = static_cast<int>(std::floor((x - static_cast<float>(source.mOffset)) * scale));
        const int v = static_cast<int>(std::floor((y - static_cast<float>(source.mOffset)) * scale));
        return at(source, u, v);
    }

    void Field::compute(const Options& options, std::span<std::uint8_t> out, std::span<std::uint8_t> reaches) const
    {
        const Grid& grid = mGrid;
        const int quadCount = quads(grid);
        const int samples = options.mSamples;
        const int stride = quadCount / samples;
        assert(stride * samples == quadCount);
        assert(out.size() >= static_cast<std::size_t>(options.mDirections) * samples * samples);
        assert(reaches.empty() || reaches.size() >= out.size());
        const float spacing = grid.mCellSize / static_cast<float>(quadCount);
        const std::vector<Step> steps = makeSteps(grid, options);
        // Vertex steps come first, texel steps after.
        const std::size_t texels = static_cast<std::size_t>(
            std::find_if(steps.begin(), steps.end(), [](const Step& step) { return step.mLevel > 0; }) - steps.begin());
        const float corner = static_cast<float>(mReach * quadCount);

        std::vector<float> offsetX(steps.size());
        std::vector<float> offsetY(steps.size());
        std::vector<float> inverse(steps.size());
        for (int direction = 0; direction < options.mDirections; ++direction)
        {
            const double azimuth = azimuthOf(options, direction);
            const float cosine = static_cast<float>(std::cos(azimuth));
            const float sine = static_cast<float>(std::sin(azimuth));
            for (std::size_t i = 0; i < steps.size(); ++i)
            {
                offsetX[i] = steps[i].mDistance * cosine;
                offsetY[i] = steps[i].mDistance * sine;
                inverse[i] = 1.f / steps[i].mDistance;
            }
            const std::size_t first = static_cast<std::size_t>(direction) * samples * samples;
            std::uint8_t* row = out.data() + first;
            std::uint8_t* reach = reaches.empty() ? nullptr : reaches.data() + first;
            for (int sampleY = 0; sampleY < samples; ++sampleY)
                for (int sampleX = 0; sampleX < samples; ++sampleX)
                {
                    const float x = corner + static_cast<float>(sampleX * stride);
                    const float y = corner + static_cast<float>(sampleY * stride);
                    const float base = height(x, y);
                    float best = 0.f;
                    float far = 0.f;
                    const auto keep = [&](float slope, std::size_t i) {
                        far = slope > best ? steps[i].mDistance : far;
                        best = std::max(best, slope);
                    };
                    for (std::size_t i = 0; i < texels; ++i)
                        keep((height(x + offsetX[i], y + offsetY[i]) - base) * inverse[i], i);
                    for (std::size_t i = texels; i < steps.size(); ++i)
                        keep((highest(steps[i].mLevel, x + offsetX[i], y + offsetY[i]) - base) * inverse[i], i);
                    *row++ = encode(std::atan(best / spacing));
                    if (reach != nullptr)
                        *reach++ = encodeReach(far * spacing);
                }
        }
    }

    void Field::ground(const Options& options, std::span<std::uint16_t> out) const
    {
        const int quadCount = quads(mGrid);
        const int samples = options.mSamples;
        const int stride = quadCount / samples;
        assert(out.size() >= static_cast<std::size_t>(samples) * samples);
        const float corner = static_cast<float>(mReach * quadCount);
        std::uint16_t* write = out.data();
        for (int sampleY = 0; sampleY < samples; ++sampleY)
            for (int sampleX = 0; sampleX < samples; ++sampleX)
                *write++ = toHalf(height(
                    corner + static_cast<float>(sampleX * stride), corner + static_cast<float>(sampleY * stride)));
    }

    float decode(float value)
    {
        return 0.5f * std::numbers::pi_v<float> * value * value;
    }

    float horizonAt(std::span<const std::uint8_t> tile, const Options& options, float x, float y, float azimuth)
    {
        const int samples = options.mSamples;
        const int directions = options.mDirections;
        const auto sample = [&](int direction) {
            const std::uint8_t* layer = tile.data() + static_cast<std::size_t>(direction) * samples * samples;
            const float cx = std::clamp(x, 0.f, static_cast<float>(samples - 1));
            const float cy = std::clamp(y, 0.f, static_cast<float>(samples - 1));
            const int u = std::min(static_cast<int>(cx), samples - 2);
            const int v = std::min(static_cast<int>(cy), samples - 2);
            const float fx = cx - static_cast<float>(u);
            const float fy = cy - static_cast<float>(v);
            const auto read = [&](int du, int dv) {
                return static_cast<float>(layer[static_cast<std::size_t>(v + dv) * samples + u + du]) / 255.f;
            };
            const float low = read(0, 0) + (read(1, 0) - read(0, 0)) * fx;
            const float high = read(0, 1) + (read(1, 1) - read(0, 1)) * fx;
            return low + (high - low) * fy;
        };
        constexpr float full = 2.f * std::numbers::pi_v<float>;
        const bool closed = options.mSpan < full;
        const float gaps = static_cast<float>(closed ? directions - 1 : directions);
        float turn = azimuth - options.mAzimuth;
        turn -= std::floor(turn / full) * full;
        turn *= gaps / options.mSpan;
        if (closed)
        {
            // Past either end reads the nearer end.
            const float over = turn - gaps;
            if (over > 0.f)
                turn = over * options.mSpan / gaps > 0.5f * (full - options.mSpan) ? 0.f : gaps;
        }
        const int lower = std::min(static_cast<int>(turn), directions - 1);
        const float blend = turn - static_cast<float>(lower);
        const float value = sample(lower) + (sample((lower + 1) % directions) - sample(lower)) * blend;
        return decode(value);
    }
}
