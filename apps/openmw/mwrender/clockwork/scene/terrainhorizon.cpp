#include "terrainhorizon.hpp"

#include <components/debug/debuglog.hpp>
#include <components/esm/esmterrain.hpp>
#include <components/esm/exteriorcelllocation.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esmterrain/storage.hpp>
#include <components/misc/thread.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace MWRender::Clockwork
{
    namespace
    {
        /// Cells around the camera's; 81920 units.
        constexpr int sMaxRadius = 10;
        /// Seconds a cell's angles take to fade in.
        constexpr float sFadeSeconds = 1.f;

        int wrap(int value, int size)
        {
            const int rest = value % size;
            return rest < 0 ? rest + size : rest;
        }

        std::size_t slotOf(int x, int y, int cells)
        {
            return static_cast<std::size_t>(y) * static_cast<std::size_t>(cells) + static_cast<std::size_t>(x);
        }
    }

    TerrainHorizon::TerrainHorizon(ESMTerrain::Storage& storage, std::string_view quality, std::uint32_t maxVolume)
        : mStorage(storage)
    {
        const unsigned threads = Misc::getUsableThreadCount();
        const bool high = Terrain::Horizon::highDetail(quality);
        const Terrain::Horizon::Fit wanted{ high ? 64 : 32, high ? 16 : 8, sMaxRadius };
        const Terrain::Horizon::Fit fit = Terrain::Horizon::fitVolume(wanted, maxVolume);
        if (fit.mRadius == 0)
            Log(Debug::Warning) << "Distant terrain shadows off: 3D image limit " << maxVolume;
        else if (fit.mSamples != wanted.mSamples || fit.mRadius != wanted.mRadius)
            Log(Debug::Warning) << "Distant terrain shadows reach " << fit.mRadius << " cells, "
                                << (fit.mSamples == 64 ? "high" : "low") << " detail, 3D limit " << maxVolume;
        mMaxRadius = fit.mRadius;
        mOptions.mSamples = fit.mSamples;
        mOptions.mDirections = fit.mDirections;
        // The sun and moon light stand in the southern half.
        mOptions.mAzimuth = -std::numbers::pi_v<float>;
        mOptions.mSpan = std::numbers::pi_v<float>;
        // The main, record and audio threads come first.
        const std::size_t workers = std::clamp<std::size_t>(threads > 4 ? (threads - 4) / 2 : 1, 1, 4);
        for (std::size_t index = 0; index < workers; ++index)
            mWorkers.emplace_back([this] { work(); });
        Log(Debug::Info) << "Horizon workers: " << workers << " of " << threads << " threads, "
                         << (fit.mSamples == 64 ? "high" : "low") << " detail";
    }

    TerrainHorizon::~TerrainHorizon()
    {
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mWork.notify_all();
        for (std::thread& worker : mWorkers)
            worker.join();
    }

    void TerrainHorizon::update(const osg::Vec3f& eye, float viewDistance, bool active, float dt)
    {
        const float cellSize = mGrid.mCellSize;
        const int radius
            = std::clamp(static_cast<int>(std::ceil(viewDistance / cellSize)), std::min(mMaxRadius, 1), mMaxRadius);
        if (radius != mRadius)
        {
            mRadius = radius;
            const std::size_t cells = 2 * static_cast<std::size_t>(radius) + 1;
            mSlots.assign(cells * cells, Slot{ { std::numeric_limits<int>::min(), 0 }, false, 0.f });
            mCentre.reset();
            mTiles.clear();
            mReadyChanged = true;
            const std::lock_guard<std::mutex> lock(mMutex);
            mQueue.clear();
            mOptions.mRadius = static_cast<float>(radius) * cellSize;
        }
        // A window of one cell covers nothing.
        if (!active || mRadius == 0)
        {
            for (Slot& slot : mSlots)
                if (slot.mFade > 0.f)
                {
                    slot.mFade = 0.f;
                    mReadyChanged = true;
                }
            return;
        }

        const Cell centre{ static_cast<int>(std::floor(eye.x() / cellSize)),
            static_cast<int>(std::floor(eye.y() / cellSize)) };
        if (mCentre != centre)
            recentre(centre);

        std::vector<std::pair<Cell, Result>> done;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            done.swap(mDone);
        }
        const int cells = 2 * mRadius + 1;
        for (auto& [cell, result] : done)
        {
            const int x = wrap(cell.first, cells);
            const int y = wrap(cell.second, cells);
            Slot& slot = mSlots[slotOf(x, y, cells)];
            if (slot.mCell != cell || slot.mLoaded)
                continue;
            slot.mLoaded = true;
            mTiles.push_back({ static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), std::move(result.mAngles),
                std::move(result.mGround) });
        }
        if (mQueued.has_value()
            && std::all_of(mSlots.begin(), mSlots.end(), [](const Slot& slot) { return slot.mLoaded; }))
        {
            const std::chrono::duration<double> taken = std::chrono::steady_clock::now() - *mQueued;
            Log(Debug::Verbose) << "Horizon covered " << mSlots.size() << " cells in " << taken.count() << " s";
            mQueued.reset();
        }
        for (Slot& slot : mSlots)
            if (slot.mLoaded && slot.mFade < 1.f)
            {
                slot.mFade = std::min(1.f, slot.mFade + dt / sFadeSeconds);
                mReadyChanged = true;
            }
    }

    void TerrainHorizon::recentre(Cell centre)
    {
        const int cells = 2 * mRadius + 1;
        const Cell corner{ centre.first - mRadius, centre.second - mRadius };
        std::vector<Cell> wanted;
        for (int y = 0; y < cells; ++y)
            for (int x = 0; x < cells; ++x)
            {
                const Cell cell{ corner.first + wrap(x - corner.first, cells),
                    corner.second + wrap(y - corner.second, cells) };
                Slot& slot = mSlots[slotOf(x, y, cells)];
                if (slot.mCell != cell)
                {
                    // A cleared slot reads as lit.
                    if (slot.mLoaded)
                        mTiles.push_back(
                            { static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), nullptr, nullptr });
                    slot = Slot{ cell, false, 0.f };
                    mReadyChanged = true;
                }
                if (!slot.mLoaded)
                    wanted.push_back(cell);
            }
        const auto distance = [&](const Cell& cell) {
            const int dx = cell.first - centre.first;
            const int dy = cell.second - centre.second;
            return dx * dx + dy * dy;
        };
        std::sort(wanted.begin(), wanted.end(),
            [&](const Cell& left, const Cell& right) { return distance(left) < distance(right); });
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mQueue.assign(wanted.begin(), wanted.end());
            // Jobs read maxima one search radius past the window.
            const int kept = 2 * mRadius + 1;
            mKept = { { centre.first - kept, centre.second - kept }, { centre.first + kept, centre.second + kept } };
            std::erase_if(mCoarse, [&](const auto& entry) {
                const Cell& cell = entry.first;
                return cell.first < mKept.first.first || cell.second < mKept.first.second
                    || cell.first > mKept.second.first || cell.second > mKept.second.second;
            });
        }
        mWork.notify_all();
        mCentre = centre;
        if (!wanted.empty() && !mQueued.has_value())
            mQueued = std::chrono::steady_clock::now();
    }

    void TerrainHorizon::take(HorizonFrame& frame)
    {
        if (mSlots.empty())
            return;
        const std::size_t cells = 2 * static_cast<std::size_t>(mRadius) + 1;
        frame.mCells = static_cast<std::uint32_t>(cells);
        frame.mSamples = static_cast<std::uint32_t>(mOptions.mSamples);
        frame.mDirections = static_cast<std::uint32_t>(mOptions.mDirections);
        frame.mTiles = std::move(mTiles);
        mTiles.clear();
        if (!std::exchange(mReadyChanged, false))
            return;
        frame.mReady.resize(mSlots.size());
        for (std::size_t index = 0; index < mSlots.size(); ++index)
            frame.mReady[index] = mSlots[index].mLoaded
                ? static_cast<std::uint8_t>(std::lround(mSlots[index].mFade * 255.f))
                : std::uint8_t{ 0 };
    }

    void TerrainHorizon::work()
    {
        // Loading and the frame threads go first.
        Misc::setCurrentThreadIdlePriority();
        while (true)
        {
            Cell cell;
            Terrain::Horizon::Options options;
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mWork.wait(lock, [this] { return mStop || !mQueue.empty(); });
                if (mStop)
                    return;
                cell = mQueue.front();
                mQueue.pop_front();
                options = mOptions;
            }
            Result result = build(cell, options);
            const std::lock_guard<std::mutex> lock(mMutex);
            mDone.emplace_back(cell, std::move(result));
        }
    }

    std::span<const float> TerrainHorizon::heights(Cell cell, std::shared_ptr<const ESMTerrain::LandObject>& keep)
    {
        keep = mStorage.getLand(ESM::ExteriorCellLocation(cell.first, cell.second, ESM::Cell::sDefaultWorldspaceId));
        const ESM::LandData* data = keep != nullptr ? keep->getData(ESM::Land::DATA_VHGT) : nullptr;
        if (data == nullptr || data->getLandSize() != mGrid.mVertices)
            return {};
        return data->getHeights();
    }

    TerrainHorizon::Maxima TerrainHorizon::coarse(Cell cell)
    {
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const auto found = mCoarse.find(cell);
            if (found != mCoarse.end())
                return found->second;
        }
        std::shared_ptr<const ESMTerrain::LandObject> land;
        Maxima made
            = std::make_shared<const std::vector<float>>(Terrain::Horizon::summarize(mGrid, heights(cell, land)));
        const std::lock_guard<std::mutex> lock(mMutex);
        if (cell.first >= mKept.first.first && cell.second >= mKept.first.second && cell.first <= mKept.second.first
            && cell.second <= mKept.second.second)
            mCoarse.emplace(cell, made);
        return made;
    }

    TerrainHorizon::Result TerrainHorizon::build(Cell cell, const Terrain::Horizon::Options& options)
    {
        std::vector<std::shared_ptr<const ESMTerrain::LandObject>> lands;
        std::vector<Maxima> maxima;
        const Terrain::Horizon::Cells fine = [&](int x, int y) { return heights({ x, y }, lands.emplace_back()); };
        const Terrain::Horizon::Cells far = [&](int x, int y) -> std::span<const float> {
            return *maxima.emplace_back(coarse({ x, y }));
        };
        const int reach = static_cast<int>(std::ceil(options.mRadius / mGrid.mCellSize));
        const Terrain::Horizon::Field field(mGrid, cell.first, cell.second, reach, 1, fine, far);
        const std::size_t area = static_cast<std::size_t>(options.mSamples) * options.mSamples;
        const std::size_t plane = static_cast<std::size_t>(options.mDirections) * area;
        auto angles = std::make_shared<std::vector<std::uint8_t>>(2 * plane);
        field.compute(options, std::span(*angles).first(plane), std::span(*angles).subspan(plane));
        auto ground = std::make_shared<std::vector<std::uint16_t>>(area);
        field.ground(options, *ground);
        return { std::move(angles), std::move(ground) };
    }
}
