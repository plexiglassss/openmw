#ifndef OPENMW_MWRENDER_GROUNDINSPECTION_HPP
#define OPENMW_MWRENDER_GROUNDINSPECTION_HPP

#include <algorithm>
#include <cmath>
#include <exception>
#include <optional>
#include <string>

#include <components/esm3/loadland.hpp>
#include <components/esm3/loadltex.hpp>
#include <components/esmterrain/storage.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"
#include "../mwphysics/raycasting.hpp"
#include "../mwworld/cell.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/groundcoverstore.hpp"
#include "../mwworld/refdata.hpp"
#include "landmanager.hpp"
#include "renderingmanager.hpp"

namespace MWRender
{
    struct GroundInsight
    {
        int mCellX = 0, mCellY = 0, mTileX = 0, mTileY = 0;
        int mVtex = -1;
        std::string mLandPlugin, mTexture, mTextureProvider;
        bool mTextureResolved = false, mTextureExists = false;
        bool mGroundcoverEnabled = false, mGrassAvailable = false;
        float mDensity = 0.f;
        int mGrassCount = 0;
        float mGrassDistance = 0.f, mGrassZ = 0.f;
        std::string mGrassMesh, mGrassId, mGrassProvider;
        bool mGrassMeshExists = false;
    };

    inline bool validGroundPosition(const osg::Vec3f& pos)
    {
        // Reject invalid/overflowing coordinates before converting to cell indices.
        return std::isfinite(pos.x()) && std::isfinite(pos.y()) && std::isfinite(pos.z())
            && std::abs(pos.x()) < 100000000.f && std::abs(pos.y()) < 100000000.f;
    }

    // Inspect authored ESM3 LAND data at a point and groundcover placements within 128 units.
    // LAND VTEX tiles are intentionally raw tiles, not an approximation of shader blend weights.
    inline std::optional<GroundInsight> inspectGround(MWBase::World& world, const osg::Vec3f& pos)
    {
        if (!validGroundPosition(pos))
            return std::nullopt;
        const auto player = world.getPlayerPtr();
        if (player.isEmpty() || !player.isInCell() || !player.getCell()->isExterior()
            || player.getCell()->getCell()->getWorldSpace() != ESM::Cell::sDefaultWorldspaceId)
            return std::nullopt;
        if ((player.getRefData().getPosition().asVec3() - pos).length2() > 8192.f * 8192.f)
            return std::nullopt;

        constexpr float cellSize = ESM::Land::REAL_SIZE;
        constexpr int tileCount = ESM::Land::LAND_TEXTURE_SIZE;
        constexpr float tileSize = cellSize / tileCount;
        constexpr float radius = 128.f;
        const auto cellAt = [=](float coordinate) { return static_cast<int>(std::floor(coordinate / cellSize)); };
        GroundInsight result;
        result.mCellX = cellAt(pos.x());
        result.mCellY = cellAt(pos.y());
        result.mTileX = std::clamp(static_cast<int>(std::floor((pos.x() - result.mCellX * cellSize) / tileSize)), 0, tileCount - 1);
        result.mTileY = std::clamp(static_cast<int>(std::floor((pos.y() - result.mCellY * cellSize) / tileSize)), 0, tileCount - 1);
        auto* render = world.getRenderingManager();
        if (!render)
            return std::nullopt;
        const auto land = render->getLandManager()->getLand(
            ESM::ExteriorCellLocation(result.mCellX, result.mCellY, ESM::Cell::sDefaultWorldspaceId));
        if (!land)
            return std::nullopt;

        const auto& files = world.getContentFiles();
        const int plugin = land->getPlugin();
        if (plugin >= 0 && static_cast<std::size_t>(plugin) < files.size())
            result.mLandPlugin = files[static_cast<std::size_t>(plugin)];
        const auto& vfs = *MWBase::Environment::get().getResourceSystem()->getVFS();
        const auto& store = *MWBase::Environment::get().getESMStore();
        VFS::Path::NormalizedView path("_land_default.dds");
        if (const auto* data = land->getData(ESM::Land::DATA_VTEX))
        {
            const auto textures = data->getTextures();
            const auto index = static_cast<std::size_t>(result.mTileY * tileCount + result.mTileX);
            if (index < textures.size())
            {
                result.mVtex = textures[index];
                if (result.mVtex == 0)
                    result.mTextureResolved = true;
                else if (const auto* record = store.get<ESM::LandTexture>().search(result.mVtex - 1, plugin))
                {
                    path = record->getNormalized();
                    result.mTextureResolved = true;
                }
            }
        }
        const auto texture = Misc::ResourceHelpers::correctTexturePath(path, vfs);
        result.mTexture = texture.value();
        result.mTextureExists = vfs.exists(texture);
        if (result.mTextureExists)
            result.mTextureProvider = vfs.getArchive(texture);

        result.mGroundcoverEnabled = Settings::groundcover().mEnabled;
        result.mDensity = Settings::groundcover().mDensity;
        if (!result.mGroundcoverEnabled)
            return result;
        // Only read the cell(s) intersecting the search circle, including seams.
        // The store caches sorted placement lists; a query visits only the local X interval.
        try
        {
            float nearest = radius * radius;
            for (int x = cellAt(pos.x() - radius); x <= cellAt(pos.x() + radius); ++x)
            {
                for (int y = cellAt(pos.y() - radius); y <= cellAt(pos.y() + radius); ++y)
                {
                    auto placements = render->getGroundcoverStore().getDiagnosticPlacements(x, y);
                    if (!placements)
                        return result;
                    auto it = std::lower_bound(placements->begin(), placements->end(), pos.x() - radius,
                        [](const auto& entry, float minimum) { return entry.mX < minimum; });
                    for (; it != placements->end() && it->mX <= pos.x() + radius; ++it)
                    {
                        const float dx = it->mX - pos.x(), dy = it->mY - pos.y();
                        const float distance = dx * dx + dy * dy;
                        if (distance > radius * radius)
                            continue;
                        ++result.mGrassCount;
                        if (distance <= nearest)
                        {
                            nearest = distance;
                            result.mGrassDistance = std::sqrt(distance);
                            result.mGrassMesh = it->mMesh;
                            result.mGrassId = it->mId;
                            result.mGrassZ = it->mZ;
                        }
                    }
                }
            }
            if (!result.mGrassMesh.empty())
            {
                const auto mesh = VFS::Path::toNormalized(result.mGrassMesh);
                result.mGrassMeshExists = vfs.exists(mesh);
                if (result.mGrassMeshExists)
                    result.mGrassProvider = vfs.getArchive(mesh);
            }
            result.mGrassAvailable = true;
        }
        catch (const std::exception&)
        {
            // A failed inspection is not evidence of missing placements.
            result.mGrassAvailable = false;
        }
        return result;
    }

    // Called only by the native opt-in diagnostic at 5 Hz. The separate camera
    // ray includes terrain irrespective of normal focus settings and never changes
    // the game's focus/activation state. It also works beyond the normal item reach.
    inline std::optional<osg::Vec3f> groundFocus(MWBase::World& world)
    {
        const auto player = world.getPlayerPtr();
        if (player.isEmpty() || !player.isInCell() || !player.getCell()->isExterior()
            || player.getCell()->getCell()->getWorldSpace() != ESM::Cell::sDefaultWorldspaceId)
            return std::nullopt;
        auto* render = world.getRenderingManager();
        if (!render)
            return std::nullopt;
        const auto ray = render->castCameraToViewportRay(0.5f, 0.5f, 2048.f, true, false, false);
        if (!ray.mHit || !ray.mHitObject.isEmpty() || ray.mHitRefnum.isSet() || !validGroundPosition(ray.mHitPointWorld))
            return std::nullopt;
        // A rendering hit with no reference may also be water or non-reference geometry.
        // Confirm the point is close to terrain, using the terrain-only collision mask.
        const auto terrain = world.getRayCasting()->castRay(ray.mHitPointWorld + osg::Vec3f(0, 0, 16),
            ray.mHitPointWorld - osg::Vec3f(0, 0, 16), MWPhysics::CollisionType_HeightMap);
        if (!terrain.mHit)
            return std::nullopt;
        return terrain.mHitPos;
    }
}
#endif
