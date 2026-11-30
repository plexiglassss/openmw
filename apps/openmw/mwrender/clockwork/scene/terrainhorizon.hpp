#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_TERRAINHORIZON_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_TERRAINHORIZON_H

#include "scenedevice.hpp"

#include <components/terrain/horizon.hpp>

#include <osg/Vec3f>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace ESMTerrain
{
    class LandObject;
    class Storage;
}

namespace MWRender::Clockwork
{
    /// Horizon angles of the cells around the camera.
    class TerrainHorizon
    {
    public:
        /// @param quality Low, high, or auto from the machine.
        /// @param maxVolume The device's largest 3D image side.
        TerrainHorizon(ESMTerrain::Storage& storage, std::string_view quality, std::uint32_t maxVolume);

        ~TerrainHorizon();

        TerrainHorizon(const TerrainHorizon&) = delete;

        TerrainHorizon& operator=(const TerrainHorizon&) = delete;

        /// Main thread; active is false outside the default worldspace.
        void update(const osg::Vec3f& eye, float viewDistance, bool active, float dt);

        /// Main thread: hands over the uploads since the last call.
        void take(HorizonFrame& frame);

    private:
        using Cell = std::pair<int, int>;
        using Maxima = std::shared_ptr<const std::vector<float>>;

        /// What one cell's job hands back.
        struct Result
        {
            std::shared_ptr<const std::vector<std::uint8_t>> mAngles;
            std::shared_ptr<const std::vector<std::uint16_t>> mGround;
        };

        struct Slot
        {
            Cell mCell{ 0, 0 };
            bool mLoaded = false;
            float mFade = 0.f;
        };

        /// Reassigns every slot around the camera's cell.
        void recentre(Cell centre);

        void work();

        Result build(Cell cell, const Terrain::Horizon::Options& options);

        /// Heights the land holds; keep owns them.
        std::span<const float> heights(Cell cell, std::shared_ptr<const ESMTerrain::LandObject>& keep);

        Maxima coarse(Cell cell);

        ESMTerrain::Storage& mStorage;
        Terrain::Horizon::Grid mGrid;
        Terrain::Horizon::Options mOptions;

        /// The widest window the device holds.
        int mMaxRadius = 0;

        /// @note The main thread owns these.
        int mRadius = -1;
        std::vector<Slot> mSlots;
        std::optional<Cell> mCentre;
        std::vector<HorizonTile> mTiles;
        bool mReadyChanged = false;
        /// When cells first queued, until they all land.
        std::optional<std::chrono::steady_clock::time_point> mQueued;

        std::mutex mMutex;
        std::condition_variable mWork;
        std::deque<Cell> mQueue;
        std::vector<std::pair<Cell, Result>> mDone;
        /// Coarse maxima around the window, shared by jobs.
        std::map<Cell, Maxima> mCoarse;
        /// Cells whose coarse maxima the cache keeps.
        std::pair<Cell, Cell> mKept{};
        bool mStop = false;
        std::vector<std::thread> mWorkers;
    };
}

#endif
