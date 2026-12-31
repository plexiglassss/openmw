#include "scene.hpp"
#include "queryrevision.hpp"
#include <components/terrain/nextgrid.hpp>
#include <components/terrain/preloadprediction.hpp>
#include <components/vfs/manager.hpp>

#include <components/diagnostics/exteriorarrival.hpp>
#include <components/diagnostics/loading.hpp>
#include <components/diagnostics/timing.hpp>
#include <components/diagnostics/streaming.hpp>
#include <components/esm4/loadcell.hpp>
#include <components/esm4/loaddoor.hpp>

#include <algorithm>
#include <array>

#include <atomic>
#include <chrono>
#include <limits>

#include <BulletCollision/CollisionDispatch/btCollisionObject.h>

#include <osg/ref_ptr>

#include <components/debug/debuglog.hpp>
#include <components/detournavigator/agentbounds.hpp>
#include <components/detournavigator/debug.hpp>
#include <components/detournavigator/heightfieldshape.hpp>
#include <components/detournavigator/navigator.hpp>
#include <components/detournavigator/updateguard.hpp>
#include <components/esm/esmterrain.hpp>
#include <components/esm/records.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/misc/convert.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/settings/values.hpp>
#include <components/terrain/terraingrid.hpp>
#include <components/vfs/pathutil.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwrender/camera.hpp"
#include "../mwrender/landmanager.hpp"
#include "../mwrender/postprocessor.hpp"
#include "../mwrender/renderingmanager.hpp"

#include "../mwphysics/actor.hpp"
#include "../mwphysics/heightfield.hpp"
#include "../mwphysics/object.hpp"
#include "../mwphysics/physicssystem.hpp"

#include "../mwworld/actionteleport.hpp"

#include "cellpreloader.hpp"
#include "cellstore.hpp"
#include "cellvisitors.hpp"
#include "class.hpp"
#include "esmstore.hpp"
#include "localscripts.hpp"
#include "player.hpp"
#include "postponedphysics.hpp"
#include "worldimp.hpp"

namespace
{
    using MWWorld::RotationOrder;

    // A handful of records per transition, available in the ordinary log without
    // requiring a timing CSV. Detailed resource stages are captured per insertion below.
    class TransitionTimer
    {
        using Clock = std::chrono::steady_clock;
        const char* mName;
        Clock::time_point mStart = Clock::now();
        Clock::time_point mLast = mStart;

    public:
        explicit TransitionTimer(const char* name) : mName(name) {}
        void phase(const char* name)
        {
            const auto now = Clock::now();
            Log(Debug::Info) << "Cell transition " << mName << ": " << name << " = "
                             << std::chrono::duration<double, std::milli>(now - mLast).count() << " ms";
            mLast = now;
        }
        ~TransitionTimer()
        {
            Log(Debug::Info) << "Cell transition " << mName << ": total = "
                             << std::chrono::duration<double, std::milli>(Clock::now() - mStart).count() << " ms";
        }
    };

    // Only used by the object insertion loop during a moving exterior grid
    // change. Let the real listener decide when to show the first frame.
    // After an expensive repaint, advance insertion before asking it to
    // traverse the whole loading view again. Never sleep or defer game work.
    class GridInsertionProgress final : public Loading::Listener
    {
        using Clock = std::chrono::steady_clock;
        using Milliseconds = std::chrono::duration<double, std::milli>;

        Loading::Listener& mListener;
        std::size_t mPending = 0;
        Clock::time_point mPaintAfter{};
        Clock::time_point mInputAfter{};

    public:
        explicit GridInsertionProgress(Loading::Listener& listener) : mListener(listener) {}

        void increaseProgress(std::size_t increase) override
        {
            mPending += increase;
            const auto start = Clock::now();
            if (start < mPaintAfter)
            {
                // Match the loading screen's normal input cadence, even if
                // consecutive object counts share the next presentation.
                if (start >= mInputAfter)
                {
                    Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingInput);
                    MWBase::Environment::get().getInputManager()->update(0, true, true);
                    mInputAfter = Clock::now() + inputPeriod();
                }
                return;
            }

            flush();
            const auto end = Clock::now();
            const auto elapsed = end - start;
            if (elapsed > std::chrono::microseconds(8333))
            {
                mInputAfter = end + inputPeriod();
                mPaintAfter = end + std::min(elapsed, std::chrono::duration_cast<Clock::duration>(
                    std::chrono::milliseconds(50)));
            }
        }

        void flush()
        {
            if (mPending != 0)
            {
                mListener.increaseProgress(mPending);
                mPending = 0;
            }
        }

    private:
        static Clock::duration inputPeriod()
        {
            const double limit = MWBase::Environment::get().getFrameRateLimit();
            const double rate = limit > 0.0 ? std::clamp(limit, 20.0, 120.0) : 120.0;
            return std::chrono::duration_cast<Clock::duration>(Milliseconds(1000.0 / rate));
        }
    };

    osg::Quat makeActorOsgQuat(const ESM::Position& position)
    {
        return osg::Quat(position.rot[2], osg::Vec3(0, 0, -1));
    }

    osg::Quat makeInversedOrderObjectOsgQuat(const ESM::Position& position)
    {
        const float xr = position.rot[0];
        const float yr = position.rot[1];
        const float zr = position.rot[2];

        return osg::Quat(xr, osg::Vec3(-1, 0, 0)) * osg::Quat(yr, osg::Vec3(0, -1, 0))
            * osg::Quat(zr, osg::Vec3(0, 0, -1));
    }

    osg::Quat makeInverseNodeRotation(const MWWorld::Ptr& ptr)
    {
        const auto& pos = ptr.getRefData().getPosition();
        return ptr.getClass().isActor() ? makeActorOsgQuat(pos) : makeInversedOrderObjectOsgQuat(pos);
    }

    osg::Quat makeDirectNodeRotation(const MWWorld::Ptr& ptr)
    {
        const auto& pos = ptr.getRefData().getPosition();
        return ptr.getClass().isActor() ? makeActorOsgQuat(pos) : Misc::Convert::makeOsgQuat(pos);
    }

    osg::Quat makeNodeRotation(const MWWorld::Ptr& ptr, RotationOrder order)
    {
        if (order == RotationOrder::inverse)
            return makeInverseNodeRotation(ptr);
        return makeDirectNodeRotation(ptr);
    }

    void setNodeRotation(const MWWorld::Ptr& ptr, MWRender::RenderingManager& rendering, const osg::Quat& rotation)
    {
        if (ptr.getRefData().getBaseNode())
            rendering.rotateObject(ptr, rotation);
    }

    VFS::Path::Normalized getModel(const MWWorld::Ptr& ptr)
    {
        if (Misc::ResourceHelpers::isHiddenMarker(ptr.getCellRef().getRefId()))
            return {};
        return ptr.getClass().getCorrectedModel(ptr);
    }

    // ESM3 statics always use Class::getCorrectedModel's plain mesh prefix.
    // Reuse storage, never a previous reference's model or visibility. An
    // insertion triggered recursively has its own scratch space.
    void setStaticModel(const MWWorld::Ptr& ptr, VFS::Path::Normalized& result)
    {
        result.clear();
        if (Misc::ResourceHelpers::isHiddenMarker(ptr.getCellRef().getRefId()))
            return;
        const auto raw = ptr.getClass().getModel(ptr);
        if (raw.empty())
            return;
        static constexpr VFS::Path::NormalizedView prefix("meshes");
        result = prefix;
        result /= raw;
    }

    // Null node meant to distinguish objects that aren't in the scene from paged objects
    // TODO: find a more clever way to make paging exclusion more reliable?
    static osg::ref_ptr<SceneUtil::PositionAttitudeTransform> pagedNode = new SceneUtil::PositionAttitudeTransform;

    void addObject(const MWWorld::Ptr& ptr, const MWWorld::World& world, const std::vector<ESM::RefNum>& pagedRefs,
        MWPhysics::PhysicsSystem& physics, MWRender::RenderingManager& rendering,
        VFS::Path::Normalized* staticModel = nullptr)
    {
        if (ptr.getRefData().getBaseNode() || physics.getActor(ptr))
        {
            Log(Debug::Warning) << "Warning: Tried to add " << ptr.getCellRef().getRefId() << " to the scene twice";
            return;
        }

        VFS::Path::Normalized localModel;
        const auto& model = [&]() -> const VFS::Path::Normalized& {
            Diagnostics::Scope phase("scene-object", "insert", "model");
            Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellModel);
            if (staticModel && ptr.getType() == ESM::REC_STAT)
            {
                setStaticModel(ptr, *staticModel);
                return *staticModel;
            }
            localModel = getModel(ptr);
            return localModel;
        }();
        const auto rotation = makeDirectNodeRotation(ptr);

        {
            Diagnostics::Scope phase("scene-object", "insert", "rendering");
            Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellRendering);
            ESM::RefNum refnum = ptr.getCellRef().getRefNum();
            const bool paged = refnum.hasContentFile() && std::binary_search(pagedRefs.begin(), pagedRefs.end(), refnum);
            {
                const char* stage = "insertObject";
                if (Diagnostics::enabled())
                {
                    if (paged)
                        stage = "insertPaged";
                    else if (ptr.getClass().isActor())
                        stage = "insertActor";
                    else if (ptr.getType() == ESM::REC_STAT || ptr.getType() == ESM::REC_STAT4)
                        stage = "insertStatic";
                    else if (ptr.getType() == ESM::REC_DOOR || ptr.getType() == ESM::REC_DOOR4)
                        stage = "insertDoor";
                }
                Diagnostics::AssetObservation measured(model.value(), stage);
                if (paged)
                    ptr.getRefData().setBaseNode(pagedNode);
                else
                    ptr.getClass().insertObjectRendering(ptr, model, rendering);
            }
            Diagnostics::AssetObservation orientation(model.value(), "setRotation");
            setNodeRotation(ptr, rendering, rotation);
        }

        {
            Diagnostics::Scope phase("scene-object", "insert", "mechanicsAndEffects");
            Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellMechanics);
            if (ptr.getClass().useAnim())
                MWBase::Environment::get().getMechanicsManager()->add(ptr);

            if (ptr.getClass().isActor())
                rendering.addWaterRippleEmitter(ptr);

            // Restore effect particles
            world.applyLoopingParticles(ptr);
        }
        if (!model.empty())
        {
            Diagnostics::Scope phase("scene-object", "insert", "physics");
            Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellPhysics);
            ptr.getClass().insertObject(ptr, model, rotation, physics);
        }
        {
            Diagnostics::Scope phase("scene-object", "insert", "luaNotification");
            Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellLua);
            MWBase::Environment::get().getLuaManager()->objectAddedToScene(ptr);
        }
    }

    void addObject(const MWWorld::Ptr& ptr, const MWWorld::World& world, const MWPhysics::PhysicsSystem& physics,
        float& lowestPoint, bool isInterior, DetourNavigator::Navigator& navigator,
        const DetourNavigator::UpdateGuard* navigatorUpdateGuard = nullptr)
    {
        if (const auto object = physics.getObject(ptr))
        {
            // Find the lowest point of this collision object in world space from its AABB if interior
            // this point is used to determine the infinite fall cutoff from lowest point in the cell
            if (isInterior)
            {
                btVector3 aabbMin;
                btVector3 aabbMax;
                const auto transform = object->getTransform();
                object->getShapeInstance()->mCollisionShape->getAabb(transform, aabbMin, aabbMax);
                lowestPoint = std::min(lowestPoint, static_cast<float>(aabbMin.z()));
            }

            const DetourNavigator::ObjectTransform objectTransform{ ptr.getRefData().getPosition(),
                ptr.getCellRef().getScale() };

            if (ptr.getClass().isDoor() && !ptr.getCellRef().getTeleport())
            {
                btVector3 aabbMin;
                btVector3 aabbMax;
                object->getShapeInstance()->mCollisionShape->getAabb(btTransform::getIdentity(), aabbMin, aabbMax);

                const auto center = (aabbMax + aabbMin) * 0.5f;

                const auto distanceFromDoor = world.getMaxActivationDistance() * 0.5f;
                const auto toPoint = aabbMax.x() - aabbMin.x() < aabbMax.y() - aabbMin.y()
                    ? btVector3(distanceFromDoor, 0, 0)
                    : btVector3(0, distanceFromDoor, 0);

                const auto transform = object->getTransform();
                const btTransform closedDoorTransform(
                    Misc::Convert::makeBulletQuaternion(ptr.getCellRef().getPosition()), transform.getOrigin());

                const auto start = Misc::Convert::makeOsgVec3f(closedDoorTransform(center + toPoint));
                const auto startPoint = physics.castRay(start, start - osg::Vec3f(0, 0, 1000), { ptr }, {},
                    MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
                        | MWPhysics::CollisionType_Water);
                const auto connectionStart = startPoint.mHit ? startPoint.mHitPos : start;

                const auto end = Misc::Convert::makeOsgVec3f(closedDoorTransform(center - toPoint));
                const auto endPoint = physics.castRay(end, end - osg::Vec3f(0, 0, 1000), { ptr }, {},
                    MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
                        | MWPhysics::CollisionType_Water);
                const auto connectionEnd = endPoint.mHit ? endPoint.mHitPos : end;

                navigator.addObject(DetourNavigator::ObjectId(object),
                    DetourNavigator::DoorShapes(
                        object->getShapeInstance(), objectTransform, connectionStart, connectionEnd),
                    transform, navigatorUpdateGuard);
            }
            else if (object->getShapeInstance()->mVisualCollisionType == Resource::VisualCollisionType::None)
            {
                navigator.addObject(DetourNavigator::ObjectId(object),
                    DetourNavigator::ObjectShapes(object->getShapeInstance(), objectTransform), object->getTransform(),
                    navigatorUpdateGuard);
            }
        }
        else if (physics.getActor(ptr))
        {
            const DetourNavigator::AgentBounds agentBounds = world.getPathfindingAgentBounds(ptr);
            if (!navigator.addAgent(agentBounds))
                Log(Debug::Warning) << "Agent bounds are not supported by navigator for " << ptr.toString() << ": "
                                    << agentBounds;
        }
    }

    struct InsertVisitor
    {
        MWWorld::CellStore& mCell;
        Loading::Listener* mLoadingListener;

        std::vector<MWWorld::Ptr> mToInsert;

        InsertVisitor(MWWorld::CellStore& cell, Loading::Listener* loadingListener);

        bool operator()(const MWWorld::Ptr& ptr);

        template <class AddObject>
        void insert(AddObject&& addObject);
    };

    InsertVisitor::InsertVisitor(MWWorld::CellStore& cell, Loading::Listener* loadingListener)
        : mCell(cell)
        , mLoadingListener(loadingListener)
    {
    }

    bool InsertVisitor::operator()(const MWWorld::Ptr& ptr)
    {
        // do not insert directly as we can't modify the cell from within the visitation
        // CreatureLevList::insertObjectRendering may spawn a new creature
        mToInsert.push_back(ptr);
        return true;
    }

    template <class AddObject>
    void InsertVisitor::insert(AddObject&& addObject)
    {
        for (MWWorld::Ptr& ptr : mToInsert)
        {
            if (!ptr.mRef->isDeleted() && ptr.getRefData().isEnabled())
            {
                try
                {
                    addObject(ptr);
                }
                catch (const std::exception& e)
                {
                    Log(Debug::Error) << "failed to render '" << ptr.getCellRef().getRefId() << "': " << e.what();
                }
            }

            if (mLoadingListener != nullptr)
            {
                Diagnostics::Loading::Timer detail(Diagnostics::Loading::Stage::CellProgress);
                mLoadingListener->increaseProgress(1);
            }
        }
    }

    int getCellPositionDistanceToOrigin(const std::pair<int, int>& cellPosition)
    {
        return std::abs(cellPosition.first) + std::abs(cellPosition.second);
    }

    bool isCellInCollection(ESM::ExteriorCellLocation cellIndex, MWWorld::Scene::CellStoreCollection& collection)
    {
        for (auto* cell : collection)
        {
            assert(cell->getCell()->isExterior());
            if (cellIndex == cell->getCell()->getExteriorCellLocation())
                return true;
        }
        return false;
    }

    bool removeFromSorted(ESM::RefNum refNum, std::vector<ESM::RefNum>& pagedRefs)
    {
        const auto it = std::lower_bound(pagedRefs.begin(), pagedRefs.end(), refNum);
        if (it == pagedRefs.end() || *it != refNum)
            return false;
        pagedRefs.erase(it);
        return true;
    }

    template <class Function>
    void iterateOverCellsAround(int cellX, int cellY, int range, Function&& f)
    {
        for (int x = cellX - range, lastX = cellX + range; x <= lastX; ++x)
            for (int y = cellY - range, lastY = cellY + range; y <= lastY; ++y)
                f(x, y);
    }

    void sortCellsToLoad(int centerX, int centerY, std::vector<std::pair<int, int>>& cells)
    {
        const auto getDistanceToPlayerCell = [&](const std::pair<int, int>& cellPosition) {
            return std::abs(cellPosition.first - centerX) + std::abs(cellPosition.second - centerY);
        };

        const auto getCellPositionPriority = [&](const std::pair<int, int>& cellPosition) {
            return std::make_pair(getDistanceToPlayerCell(cellPosition), getCellPositionDistanceToOrigin(cellPosition));
        };

        std::sort(cells.begin(), cells.end(), [&](const std::pair<int, int>& lhs, const std::pair<int, int>& rhs) {
            return getCellPositionPriority(lhs) < getCellPositionPriority(rhs);
        });
    }
}

namespace MWWorld
{
    void Scene::removeFromPagedRefs(const Ptr& ptr)
    {
        ESM::RefNum refnum = ptr.getCellRef().getRefNum();
        if (refnum.hasContentFile() && removeFromSorted(refnum, mPagedRefs))
        {
            if (!ptr.getRefData().getBaseNode())
                return;
            ptr.getClass().insertObjectRendering(ptr, getModel(ptr), mRendering);
            setNodeRotation(ptr, mRendering, makeNodeRotation(ptr, RotationOrder::direct));
            reloadTerrain();
        }
    }

    bool Scene::isPagedRef(const Ptr& ptr) const
    {
        return ptr.getRefData().getBaseNode() == pagedNode.get();
    }

    void Scene::updateObjectRotation(const Ptr& ptr, RotationOrder order)
    {
        const auto rot = makeNodeRotation(ptr, order);
        setNodeRotation(ptr, mRendering, rot);
        mPhysics->updateRotation(ptr, rot);
    }

    void Scene::updateObjectScale(const Ptr& ptr)
    {
        float scale = ptr.getCellRef().getScale();
        osg::Vec3f scaleVec(scale, scale, scale);
        ptr.getClass().adjustScale(ptr, scaleVec, true);
        mRendering.scaleObject(ptr, scaleVec);
        mPhysics->updateScale(ptr);
    }

    void Scene::update(float duration)
    {
        if (Misc::usePreloadPlanCache())
        {
            mPendingMeshes.prune();
            std::erase_if(mWorkItems, [](const auto& item) { return item->isDone(); });
        }
        if (mChangeCellGridRequest.has_value())
        {
            changeCellGrid(mChangeCellGridRequest->mPosition, mChangeCellGridRequest->mCellIndex,
                mChangeCellGridRequest->mChangeEvent);
            mChangeCellGridRequest.reset();
        }

        mPreloader->updateCache(mRendering.getReferenceTime());
        preloadCells(duration);
        if (Diagnostics::ExteriorArrival::active() && mCurrentCell && mCurrentCell->isExterior())
            Diagnostics::ExteriorArrival::observe(mWorld.getPlayerPtr().getRefData().getPosition().asVec3());
    }

    void Scene::unloadCell(CellStore* cell, const DetourNavigator::UpdateGuard* navigatorUpdateGuard)
    {
        mDoorPlans.erase(cell);
        Diagnostics::Scope timing("scene", "cell", "unload");
        if (mActiveCells.find(cell) == mActiveCells.end())
            return;
        Log(Debug::Info) << "Unloading cell " << cell->getCell()->getDescription();

        ListAndResetObjectsVisitor visitor;

        cell->forEach(visitor, true); // Include objects being teleported by Lua
        for (const auto& ptr : visitor.mObjects)
        {
            if (const auto object = mPhysics->getObject(ptr))
            {
                if (object->getShapeInstance()->mVisualCollisionType == Resource::VisualCollisionType::None)
                    mNavigator.removeObject(DetourNavigator::ObjectId(object), navigatorUpdateGuard);
                mPhysics->remove(ptr);
            }
            else if (mPhysics->getActor(ptr))
            {
                mNavigator.removeAgent(mWorld.getPathfindingAgentBounds(ptr));
                mRendering.removeActorPath(ptr);
                mPhysics->remove(ptr);
            }
            else
                ptr.mRef->mData.mPhysicsPostponed = false;
            MWBase::Environment::get().getLuaManager()->objectRemovedFromScene(ptr);
        }

        const auto cellX = cell->getCell()->getGridX();
        const auto cellY = cell->getCell()->getGridY();

        if (cell->getCell()->isExterior())
        {
            mNavigator.removeHeightfield(osg::Vec2i(cellX, cellY), navigatorUpdateGuard);
            mPhysics->removeHeightField(cellX, cellY);
        }

        if (cell->getCell()->hasWater())
            mNavigator.removeWater(osg::Vec2i(cellX, cellY), navigatorUpdateGuard);

        ESM::visit(ESM::VisitOverload{
                       [&](const ESM::Cell& c) {
                           if (const auto pathgrid = mWorld.getStore().get<ESM::Pathgrid>().search(c))
                               mNavigator.removePathgrid(*pathgrid);
                       },
                       [&](const ESM4::Cell& /*c*/) {},
                   },
            *cell->getCell());

        MWBase::Environment::get().getMechanicsManager()->drop(cell);

        mRendering.removeCell(cell);
        MWBase::Environment::get().getWindowManager()->removeCell(cell);

        mWorld.getLocalScripts().clearCell(cell);

        MWBase::Environment::get().getSoundManager()->stopSound(cell);
        mActiveCells.erase(cell);
        // Clean up any effects that may have been spawned while unloading all cells
        if (mActiveCells.empty())
            mRendering.notifyWorldSpaceChanged();
    }

    void Scene::loadCell(CellStore& cell, Loading::Listener* loadingListener, bool respawn, const osg::Vec3f& position,
        const DetourNavigator::UpdateGuard* navigatorUpdateGuard)
    {
        Diagnostics::Scope timing("scene", "cell", "load");
        const auto description = cell.getCell()->getDescription();
        using DetourNavigator::HeightfieldShape;

        assert(mActiveCells.find(&cell) == mActiveCells.end());
        mActiveCells.insert(&cell);

        Log(Debug::Info) << "Loading cell " << cell.getCell()->getDescription();
        mPreloader->reportCellStatus(cell);

        const int cellX = cell.getCell()->getGridX();
        const int cellY = cell.getCell()->getGridY();
        const MWWorld::Cell& cellVariant = *cell.getCell();
        ESM::RefId worldspace = cellVariant.getWorldSpace();
        ESM::ExteriorCellLocation cellIndex(cellX, cellY, worldspace);

        if (cellVariant.isExterior())
        {
            Diagnostics::Scope phase("scene-cell", description, "terrainPhysics");
            std::shared_ptr<const ESMTerrain::LandObject> land = mRendering.getLandManager()->getLand(cellIndex);
            const ESM::LandData* data = land ? land->getData(ESM::Land::DATA_VHGT) : nullptr;
            const int verts = ESM::getLandSize(worldspace);
            const int worldsize = ESM::getCellSize(worldspace);

            if (data)
            {
                mPhysics->addHeightField(data->getHeights().data(), cellX, cellY, worldsize, verts,
                    data->getMinHeight(), data->getMaxHeight(), std::move(land));
            }
            else if (!ESM::isEsm4Ext(worldspace))
            {
                static const std::vector<float> defaultHeight(verts * verts, ESM::Land::DEFAULT_HEIGHT);
                mPhysics->addHeightField(defaultHeight.data(), cellX, cellY, worldsize, verts,
                    ESM::Land::DEFAULT_HEIGHT, ESM::Land::DEFAULT_HEIGHT, std::move(land));
            }
            if (mPhysics->getHeightField(cellX, cellY))
            {
                const osg::Vec2i cellPosition(cellX, cellY);
                const HeightfieldShape shape = [&]() -> HeightfieldShape {
                    if (data == nullptr)
                    {
                        return DetourNavigator::HeightfieldPlane{ static_cast<float>(ESM::Land::DEFAULT_HEIGHT) };
                    }
                    else
                    {
                        DetourNavigator::HeightfieldSurface heights;
                        heights.mHeights = data->getHeights().data();
                        heights.mSize = static_cast<std::size_t>(data->getLandSize());
                        heights.mMinHeight = data->getMinHeight();
                        heights.mMaxHeight = data->getMaxHeight();
                        return heights;
                    }
                }();
                mNavigator.addHeightfield(cellPosition, worldsize, shape, navigatorUpdateGuard);
            }
        }

        {
            Diagnostics::Scope phase("scene-cell", description, "pathgrid");
            ESM::visit(ESM::VisitOverload{
                           [&](const ESM::Cell& c) {
                               if (const auto pathgrid = mWorld.getStore().get<ESM::Pathgrid>().search(c))
                                   mNavigator.addPathgrid(c, *pathgrid);
                           },
                           [&](const ESM4::Cell& /*c*/) {},
                       },
                *cell.getCell());
        }

        // register local scripts
        // do this before insertCell, to make sure we don't add scripts from levelled creature spawning twice
        {
            Diagnostics::Scope phase("scene-cell", description, "localScripts");
            mWorld.getLocalScripts().addCell(&cell);
        }

        if (respawn)
        {
            Diagnostics::Scope phase("scene-cell", description, "respawn");
            cell.respawn();
        }

        {
            Diagnostics::Scope phase("scene-cell", description, "insertObjects");
            insertCell(cell, loadingListener, navigatorUpdateGuard);
        }

        {
            Diagnostics::Scope phase("scene-cell", description, "renderingCell");
            mRendering.addCell(&cell);
        }

        {
            Diagnostics::Scope phase("scene-cell", description, "windowCell");
            MWBase::Environment::get().getWindowManager()->addCell(&cell);
        }
        {
            Diagnostics::Scope phase("scene-cell", description, "waterAndAmbient");
            bool waterEnabled = cellVariant.hasWater() || cell.isExterior();
            float waterLevel = cell.getWaterLevel();
            mRendering.setWaterEnabled(waterEnabled);
            if (waterEnabled)
            {
                mPhysics->enableWater(waterLevel);
                mRendering.setWaterHeight(waterLevel);

                if (cellVariant.isExterior())
                {
                    if (mPhysics->getHeightField(cellX, cellY))
                        mNavigator.addWater(
                            osg::Vec2i(cellX, cellY), ESM::Land::REAL_SIZE, waterLevel, navigatorUpdateGuard);
                }
                else
                {
                    mNavigator.addWater(
                        osg::Vec2i(cellX, cellY), std::numeric_limits<int>::max(), waterLevel, navigatorUpdateGuard);
                }
            }
            else
                mPhysics->disableWater();

            if (!cell.isExterior() && !cellVariant.isQuasiExterior())
                mRendering.configureAmbient(cellVariant);
        }

        {
            Diagnostics::Scope phase("scene-cell", description, "notifyPreloader");
            mPreloader->notifyLoaded(&cell);
        }
    }

    void Scene::clear()
    {
        mDoorPlans.clear();
        mDestinationPlans.clear();
        mBorderPlans.clear();
        mPendingMeshes.clear();
        Diagnostics::ExteriorArrival::clear();
        mNextExitPrediction = 0;
        mLastStaticPrediction = -1;
        auto navigatorUpdateGuard = mNavigator.makeUpdateGuard();
        for (auto iter = mActiveCells.begin(); iter != mActiveCells.end();)
        {
            auto* cell = *iter++;
            unloadCell(cell, navigatorUpdateGuard.get());
        }
        navigatorUpdateGuard.reset();
        assert(mActiveCells.empty());
        mCurrentCell = nullptr;
        mRendering.updateLocationRenderingProfile(nullptr);
        mLowestPoint = std::numeric_limits<float>::max();

        mPreloader->clear();
    }

    osg::Vec4i Scene::gridCenterToBounds(const osg::Vec2i& centerCell) const
    {
        return osg::Vec4i(centerCell.x() - mHalfGridSize, centerCell.y() - mHalfGridSize,
            centerCell.x() + mHalfGridSize + 1, centerCell.y() + mHalfGridSize + 1);
    }

    osg::Vec2i Scene::getNewGridCenter(const osg::Vec3f& pos, const osg::Vec2i* currentGridCenter) const
    {
        ESM::RefId worldspace
            = mCurrentCell ? mCurrentCell->getCell()->getWorldSpace() : ESM::Cell::sDefaultWorldspaceId;
        if (currentGridCenter)
        {
            const osg::Vec2f center = ESM::indexToPosition(
                ESM::ExteriorCellLocation(currentGridCenter->x(), currentGridCenter->y(), worldspace), true);
            float distance = std::max(std::abs(center.x() - pos.x()), std::abs(center.y() - pos.y()));
            int cellSize = ESM::getCellSize(worldspace);
            const float maxDistance = cellSize / 2 + mCellLoadingThreshold; // 1/2 cell size + threshold
            if (distance <= maxDistance)
                return *currentGridCenter;
        }
        ESM::ExteriorCellLocation cellPos = ESM::positionToExteriorCellLocation(pos.x(), pos.y(), worldspace);
        return { cellPos.mX, cellPos.mY };
    }

    void Scene::playerMoved(const osg::Vec3f& pos)
    {
        if (!mCurrentCell)
            return;

        // The player is reset when z is 90 units below the lowest reference bound z.
        constexpr float lowestPointAdjustment = -90.0f;
        if (mCurrentCell->isExterior())
        {
            osg::Vec2i newCell = getNewGridCenter(pos, &mCurrentGridCenter);
            if (newCell != mCurrentGridCenter)
                requestChangeCellGrid(pos, newCell);
        }
        else if (pos.z() < mLowestPoint + lowestPointAdjustment)
        {
            // Player has fallen into the void, reset to interior marker/coc (#1415)
            const std::string_view cellNameId = mCurrentCell->getCell()->getNameId();
            MWBase::World* world = MWBase::Environment::get().getWorld();
            MWWorld::Ptr playerPtr = world->getPlayerPtr();

            // Check that collision is enabled, which is opposite to Vanilla
            // this change was decided in MR #4100 as the behaviour is preferable
            if (world->isActorCollisionEnabled(playerPtr))
            {
                ESM::Position newPos;
                const ESM::RefId refId = world->findInteriorPosition(cellNameId, newPos);

                // Only teleport if that teleport point is > the lowest point, rare edge case
                if (!refId.empty() && newPos.pos[2] >= mLowestPoint - lowestPointAdjustment)
                {
                    MWWorld::ActionTeleport(refId, newPos, false).execute(playerPtr);
                    Log(Debug::Warning) << "Player position has been reset due to falling into the void";
                }
            }
        }
    }

    void Scene::requestChangeCellGrid(const osg::Vec3f& position, const osg::Vec2i& cell, bool changeEvent)
    {
        mChangeCellGridRequest = ChangeCellGridRequest{ position,
            ESM::ExteriorCellLocation(cell.x(), cell.y(), mCurrentCell->getCell()->getWorldSpace()), changeEvent };
    }

    void Scene::changeCellGrid(const osg::Vec3f& pos, ESM::ExteriorCellLocation playerCellIndex, bool changeEvent)
    {
        Diagnostics::Scope timing("scene", "exterior", "changeGrid");
        TransitionTimer transition("exterior grid");
        const int halfGridSize
            = isEsm4Ext(playerCellIndex.mWorldspace) ? Constants::ESM4CellGridRadius : Constants::CellGridRadius;
        auto navigatorUpdateGuard = mNavigator.makeUpdateGuard();
        const int playerCellX = playerCellIndex.mX;
        const int playerCellY = playerCellIndex.mY;

        for (auto iter = mActiveCells.begin(); iter != mActiveCells.end();)
        {
            auto* cell = *iter++;
            if (cell->getCell()->isExterior() && cell->getCell()->getWorldSpace() == playerCellIndex.mWorldspace)
            {
                const auto dx = std::abs(playerCellX - cell->getCell()->getGridX());
                const auto dy = std::abs(playerCellY - cell->getCell()->getGridY());
                if (dx > halfGridSize || dy > halfGridSize)
                    unloadCell(cell, navigatorUpdateGuard.get());
            }
            else
                unloadCell(cell, navigatorUpdateGuard.get());
        }

        transition.phase("unload old cells");
        const DetourNavigator::CellGridBounds cellGridBounds{
            .mCenter = osg::Vec2i(playerCellX, playerCellY),
            .mHalfSize = halfGridSize,
        };

        mNavigator.updateBounds(playerCellIndex.mWorldspace, cellGridBounds, pos, navigatorUpdateGuard.get());

        mHalfGridSize = halfGridSize;
        mCurrentGridCenter = osg::Vec2i(playerCellX, playerCellY);
        osg::Vec4i newGrid = gridCenterToBounds(mCurrentGridCenter);

        // NOTE: setActiveGrid must be after enableTerrain, otherwise we set the grid in the old exterior worldspace
        mRendering.enableTerrain(true, playerCellIndex.mWorldspace);
        mRendering.setActiveGrid(newGrid);

        mPreloader->setTerrain(mRendering.getTerrain());
        mPreloader->updateArrivalGrid(mRendering.getTerrain(), newGrid);
        if (mRendering.pagingUnlockCache())
            mPreloader->abortTerrainPreloadExcept(nullptr);
        // Walking grid shifts retain ordinary look-ahead. Cold arrivals finish
        // their initial scenery preparation under the loading screen.
        const bool landing = !mCurrentCell || !mCurrentCell->isExterior()
            || mCurrentCell->getCell()->getWorldSpace() != playerCellIndex.mWorldspace
            || !isCellInCollection(playerCellIndex, mActiveCells);
        const bool needsTerrainLoad
            = !mPreloader->isTerrainLoaded(PositionCellGrid{ pos, newGrid }, mRendering.getReferenceTime());
        if (needsTerrainLoad && !landing)
            preloadTerrain(pos, playerCellIndex.mWorldspace, false);

        transition.phase("terrain setup and scheduling");
        std::size_t refsToLoad = 0;
        std::vector<std::pair<int, int>> cellsPositionsToLoad;
        iterateOverCellsAround(playerCellX, playerCellY, mHalfGridSize, [&](int x, int y) {
            const ESM::ExteriorCellLocation location(x, y, playerCellIndex.mWorldspace);
            if (isCellInCollection(location, mActiveCells))
                return;
            refsToLoad += mWorld.getWorldModel().getExterior(location).count();
            cellsPositionsToLoad.emplace_back(x, y);
        });

        transition.phase("destination cell records");
        sortCellsToLoad(playerCellX, playerCellY, cellsPositionsToLoad);
        // Queue resource preparation before the terrain wait and scene insertion.
        // This also covers direct teleports which had no nearby door to predict.
        // Use the existing bounded preloader; all CellStore access remains on the
        // main thread and workers only prepare the existing resource snapshots.
        std::shared_ptr<MWBase::SoundManager::CellSoundPreparation> cellSound;
        auto* soundManager = MWBase::Environment::get().getSoundManager();
        const bool prepareSound = landing && mPreloadEnabled && Misc::useInsertion() && soundManager
            && soundManager->isEnabled() && Misc::enabledUnlessZero("OPENMW_CELL_SOUND_PREPARATION");
        unsigned int soundCellsLeft = 25;
        if (mPreloadEnabled)
        {
            // Admit nearest cells first if cache capacity is tight.
            for (const auto& [x, y] : cellsPositionsToLoad)
            {
                CellStore& cell = mWorld.getWorldModel().getExterior(
                    ESM::ExteriorCellLocation(x, y, playerCellIndex.mWorldspace));
                if (prepareSound && !cellSound && soundCellsLeft > 0)
                {
                    --soundCellsLeft;
                    cellSound = soundManager->prepareCellSound(cell);
                }
                mPreloader->preload(cell, mRendering.getReferenceTime(), SceneUtil::PreloadPriority::Required);
            }
            // Front promotions are performed farthest first. Activation order is unchanged.
            for (auto it = cellsPositionsToLoad.rbegin(); it != cellsPositionsToLoad.rend(); ++it)
                mPreloader->prioritize(mWorld.getWorldModel().getExterior(
                    ESM::ExteriorCellLocation(it->first, it->second, playerCellIndex.mWorldspace)), true);
        }
        transition.phase("destination resource scheduling");
        Loading::Listener* loadingListener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        Loading::ScopedLoad load(loadingListener);
        if (needsTerrainLoad)
        {
            Diagnostics::Scope terrainWait("scene", "exterior", "waitTerrain");
            loadingListener->setLabel("#{OMWEngine:InitializingData}");
            if (!landing || !mPreloader->ensureArrival(mRendering.getTerrain(), { pos, newGrid }, *loadingListener,
                                 mRendering.getReferenceTime()))
            {
                if (landing)
                    preloadTerrain(pos, playerCellIndex.mWorldspace, false);
                mPreloader->syncTerrainLoad(*loadingListener);
            }
        }
        transition.phase("terrain wait");
        mPagedRefs.clear();
        mRendering.getPagedRefnums(newGrid, mPagedRefs);
        addPostponedPhysicsObjects();

        loadingListener->setLabel("#{OMWEngine:LoadingExterior}");
        loadingListener->setProgressRange(refsToLoad);

        transition.phase("paged objects and postponed physics");

        // ScopedLoad retains the original listener. Door/saved arrivals,
        // tests and direct teleports keep their existing progress path.
        GridInsertionProgress progress(*loadingListener);
        if (!landing && mChangeCellGridRequest.has_value() && Misc::useCombinedPerformance())
            loadingListener = &progress;

        for (const auto& [x, y] : cellsPositionsToLoad)
        {
            ESM::ExteriorCellLocation indexToLoad = { x, y, playerCellIndex.mWorldspace };
            if (!isCellInCollection(indexToLoad, mActiveCells))
            {
                CellStore& cell = mWorld.getWorldModel().getExterior(indexToLoad);
                loadCell(cell, loadingListener, changeEvent, pos, navigatorUpdateGuard.get());
            }
        }

        // Join an unused job here, including its cost in the insertion measurement.
        cellSound.reset();
        // Include the final delivery in the grid timer before navigation.
        progress.flush();
        transition.phase("insert destination cells");
        mNavigator.update(pos, navigatorUpdateGuard.get());

        navigatorUpdateGuard.reset();
        transition.phase("navigation update");

        CellStore& current = mWorld.getWorldModel().getExterior(playerCellIndex);
        MWBase::Environment::get().getWindowManager()->changeCell(&current);

        if (changeEvent)
            mCellChanged = true;

        mCellLoaded = true;
    }

    void Scene::addPostponedPhysicsObjects()
    {
        updatePostponedPhysics(mWorld.getWorldModel(), mActiveCells, [&](const MWWorld::Ptr& ptr) {
            const VFS::Path::Normalized model = getModel(ptr);
            if (!model.empty())
            {
                const auto rotation = makeNodeRotation(ptr, RotationOrder::direct);
                ptr.getClass().insertObjectPhysics(ptr, model, rotation, *mPhysics);
            }
        });
    }

    void Scene::testExteriorCells()
    {
        // Note: temporary disable ICO to decrease memory usage
        mRendering.getResourceSystem()->getSceneManager()->setIncrementalCompileOperation(nullptr);

        mRendering.getResourceSystem()->setExpiryDelay(1.f);

        const MWWorld::Store<ESM::Cell>& cells = mWorld.getStore().get<ESM::Cell>();

        Loading::Listener* loadingListener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        Loading::ScopedLoad load(loadingListener);
        loadingListener->setProgressRange(cells.getExtSize());

        MWWorld::Store<ESM::Cell>::iterator it = cells.extBegin();
        int i = 1;
        auto navigatorUpdateGuard = mNavigator.makeUpdateGuard();
        for (; it != cells.extEnd(); ++it)
        {
            loadingListener->setLabel("#{OMWEngine:TestingExteriorCells} (" + std::to_string(i) + "/"
                + std::to_string(cells.getExtSize()) + ")...");

            CellStore& cell = mWorld.getWorldModel().getExterior(
                ESM::ExteriorCellLocation(it->mData.mX, it->mData.mY, ESM::Cell::sDefaultWorldspaceId));
            const osg::Vec3f position
                = osg::Vec3f(it->mData.mX + 0.5f, it->mData.mY + 0.5f, 0) * Constants::CellSizeInUnits;
            const osg::Vec2i cellPosition(it->mData.mX, it->mData.mY);

            const DetourNavigator::CellGridBounds cellGridBounds{
                .mCenter = osg::Vec2i(it->mData.mX, it->mData.mY),
                .mHalfSize = Constants::CellGridRadius,
            };

            mNavigator.updateBounds(
                ESM::Cell::sDefaultWorldspaceId, cellGridBounds, position, navigatorUpdateGuard.get());

            loadCell(cell, nullptr, false, position, navigatorUpdateGuard.get());

            mNavigator.update(position, navigatorUpdateGuard.get());
            navigatorUpdateGuard.reset();
            mNavigator.wait(DetourNavigator::WaitConditionType::requiredTilesPresent, nullptr);
            navigatorUpdateGuard = mNavigator.makeUpdateGuard();

            auto iter = mActiveCells.begin();
            while (iter != mActiveCells.end())
            {
                if (it->isExterior() && it->mData.mX == (*iter)->getCell()->getGridX()
                    && it->mData.mY == (*iter)->getCell()->getGridY())
                {
                    unloadCell(*iter, navigatorUpdateGuard.get());
                    break;
                }

                ++iter;
            }

            mRendering.getResourceSystem()->updateCache(mRendering.getReferenceTime());

            loadingListener->increaseProgress(1);
            i++;
        }

        mRendering.getResourceSystem()->getSceneManager()->setIncrementalCompileOperation(
            mRendering.getIncrementalCompileOperation());
        mRendering.getResourceSystem()->setExpiryDelay(Settings::cells().mCacheExpiryDelay);
    }

    void Scene::testInteriorCells()
    {
        // Note: temporary disable ICO to decrease memory usage
        mRendering.getResourceSystem()->getSceneManager()->setIncrementalCompileOperation(nullptr);

        mRendering.getResourceSystem()->setExpiryDelay(1.f);

        const MWWorld::Store<ESM::Cell>& cells = mWorld.getStore().get<ESM::Cell>();

        Loading::Listener* loadingListener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        Loading::ScopedLoad load(loadingListener);
        loadingListener->setProgressRange(cells.getIntSize());

        int i = 1;
        MWWorld::Store<ESM::Cell>::iterator it = cells.intBegin();
        auto navigatorUpdateGuard = mNavigator.makeUpdateGuard();
        for (; it != cells.intEnd(); ++it)
        {
            loadingListener->setLabel("#{OMWEngine:TestingInteriorCells} (" + std::to_string(i) + "/"
                + std::to_string(cells.getIntSize()) + ")...");

            CellStore& cell = mWorld.getWorldModel().getInterior(it->mName);
            ESM::Position position;
            mWorld.findInteriorPosition(it->mName, position);
            mNavigator.updateBounds(
                cell.getCell()->getWorldSpace(), std::nullopt, position.asVec3(), navigatorUpdateGuard.get());
            loadCell(cell, nullptr, false, position.asVec3(), navigatorUpdateGuard.get());

            mNavigator.update(position.asVec3(), navigatorUpdateGuard.get());
            navigatorUpdateGuard.reset();
            mNavigator.wait(DetourNavigator::WaitConditionType::requiredTilesPresent, nullptr);
            navigatorUpdateGuard = mNavigator.makeUpdateGuard();

            auto iter = mActiveCells.begin();
            while (iter != mActiveCells.end())
            {
                assert(!(*iter)->getCell()->isExterior());

                if (it->mName == (*iter)->getCell()->getNameId())
                {
                    unloadCell(*iter, navigatorUpdateGuard.get());
                    break;
                }

                ++iter;
            }

            mRendering.getResourceSystem()->updateCache(mRendering.getReferenceTime());

            loadingListener->increaseProgress(1);
            i++;
        }

        mRendering.getResourceSystem()->getSceneManager()->setIncrementalCompileOperation(
            mRendering.getIncrementalCompileOperation());
        mRendering.getResourceSystem()->setExpiryDelay(Settings::cells().mCacheExpiryDelay);
    }

    void Scene::changePlayerCell(CellStore& cell, const ESM::Position& pos, bool adjustPlayerPos)
    {
        mHalfGridSize = cell.getCell()->isEsm4() ? Constants::ESM4CellGridRadius : Constants::CellGridRadius;
        mCurrentCell = &cell;

        // Covers doors, COC/teleports and direct save loads before the scene is
        // shown. Exterior grid neighbours do not select a world profile.
        mRendering.updateLocationRenderingProfile(cell.getCell());

        mRendering.enableTerrain(cell.isExterior(), cell.getCell()->getWorldSpace());

        MWWorld::Ptr old = mWorld.getPlayerPtr();
        mWorld.getPlayer().setCell(&cell);

        MWWorld::Ptr player = mWorld.getPlayerPtr();
        mRendering.updatePlayerPtr(player);

        // The player is loaded before the scene and by default it is grounded, with the scene fully loaded,
        // we validate and correct this. Only run once, during initial cell load.
        if (old.mCell == &cell)
            mPhysics->traceDown(player, player.getRefData().getPosition().asVec3(), 10.f);

        if (adjustPlayerPos)
        {
            mWorld.moveObject(player, pos.asVec3());
            mWorld.rotateObject(player, pos.asRotationVec3());

            player.getClass().adjustPosition(player, true);
        }

        MWBase::Environment::get().getMechanicsManager()->updateCell(old, player);
        MWBase::Environment::get().getWindowManager()->watchActor(player);

        mPhysics->updatePtr(old, player);

        mWorld.adjustSky();

        mLastPlayerPos = player.getRefData().getPosition().asVec3();

        // Grid recentering is a different event: an already-active neighboring
        // exterior cell still needs player-cell UI rules, without re-rendering
        // the map or reloading any scenery here.
        MWBase::Environment::get().getWindowManager()->playerCellChanged(&cell);
    }

    Scene::Scene(MWWorld::World& world, MWRender::RenderingManager& rendering, MWPhysics::PhysicsSystem* physics,
        DetourNavigator::Navigator& navigator)
        : mCurrentCell(nullptr)
        , mCellChanged(false)
        , mWorld(world)
        , mPhysics(physics)
        , mRendering(rendering)
        , mNavigator(navigator)
        , mCellLoadingThreshold(1024.f)
        , mPreloadDistance(Settings::cells().mPreloadDistance)
        , mPreloadEnabled(Settings::cells().mPreloadEnabled)
        , mPreloadExteriorGrid(Settings::cells().mPreloadExteriorGrid)
        , mPreloadDoors(Settings::cells().mPreloadDoors)
        , mPreloadFastTravel(Settings::cells().mPreloadFastTravel)
        , mPredictionTime(Settings::cells().mPredictionTime)
        , mLowestPoint(std::numeric_limits<float>::max())
    {
        mPreloader = std::make_unique<CellPreloader>(rendering.getResourceSystem(), physics->getShapeManager(),
            rendering.getTerrain(), rendering.getLandManager());
        mPreloader->setWorkQueue(mRendering.getWorkQueue());
        mPreloader->setExpiryDelay(Settings::cells().mPreloadCellExpiryDelay);
        mPreloader->setMinCacheSize(Settings::cells().mPreloadCellCacheMin);
        mPreloader->setMaxCacheSize(Settings::cells().mPreloadCellCacheMax);
        mPreloader->setPreloadInstances(Settings::cells().mPreloadInstances);
    }

    Scene::~Scene()
    {
        for (const std::shared_ptr<SceneUtil::WorkItem>& v : mWorkItems)
            v->abort();

        for (const std::shared_ptr<SceneUtil::WorkItem>& v : mWorkItems)
            v->waitTillDone();
    }

    bool Scene::hasCellChanged() const
    {
        return mCellChanged;
    }

    const Scene::CellStoreCollection& Scene::getActiveCells() const
    {
        return mActiveCells;
    }

    void Scene::changeToInteriorCell(
        std::string_view cellName, const ESM::Position& position, bool adjustPlayerPos, bool changeEvent)
    {
        TransitionTimer transition("interior");
        CellStore& cell = mWorld.getWorldModel().getInterior(cellName);
        transition.phase("resolve destination");
        bool useFading = (mCurrentCell != nullptr);
        if (useFading)
            MWBase::Environment::get().getWindowManager()->fadeScreenOut(0.5);

        Loading::Listener* loadingListener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        loadingListener->setLabel("#{OMWEngine:LoadingInterior}");
        Loading::ScopedLoad load(loadingListener);

        if (mCurrentCell == &cell)
        {
            mWorld.moveObject(mWorld.getPlayerPtr(), position.asVec3());
            mWorld.rotateObject(mWorld.getPlayerPtr(), position.asRotationVec3());

            if (adjustPlayerPos)
                mWorld.getPlayerPtr().getClass().adjustPosition(mWorld.getPlayerPtr(), true);
            MWBase::Environment::get().getWindowManager()->fadeScreenIn(0.5);
            return;
        }

        Log(Debug::Info) << "Changing to interior";
        Diagnostics::ExteriorArrival::clear();
        mNextExitPrediction = 0;
        mLastStaticPrediction = -1;
        if (mCurrentCell && mCurrentCell->isExterior())
            mPreloader->leaveExterior(mRendering.getTerrain(),
                { mWorld.getPlayerPtr().getRefData().getPosition().asVec3(), gridCenterToBounds(mCurrentGridCenter) },
                mRendering.getReferenceTime());

        auto navigatorUpdateGuard = mNavigator.makeUpdateGuard();

        // unload
        for (auto iter = mActiveCells.begin(); iter != mActiveCells.end();)
        {
            auto* cellToUnload = *iter++;
            unloadCell(cellToUnload, navigatorUpdateGuard.get());
        }
        assert(mActiveCells.empty());
        transition.phase("fade and unload");

        loadingListener->setProgressRange(cell.count());

        mNavigator.updateBounds(
            cell.getCell()->getWorldSpace(), std::nullopt, position.asVec3(), navigatorUpdateGuard.get());

        // Load cell.
        mPagedRefs.clear();
        loadCell(cell, loadingListener, changeEvent, position.asVec3(), navigatorUpdateGuard.get());
        transition.phase("insert destination cell");

        navigatorUpdateGuard.reset();

        changePlayerCell(cell, position, adjustPlayerPos);

        // adjust fog
        mRendering.configureFog(*mCurrentCell->getCell());

        // Sky system
        mWorld.adjustSky();

        if (changeEvent)
            mCellChanged = true;

        mCellLoaded = true;

        if (useFading)
            MWBase::Environment::get().getWindowManager()->fadeScreenIn(0.5);

        MWBase::Environment::get().getMechanicsManager()->updateDungeonStatus(mCurrentCell);
        MWBase::Environment::get().getWindowManager()->changeCell(mCurrentCell);

        MWBase::Environment::get().getWorld()->getPostProcessor()->setExteriorFlag(cell.getCell()->isQuasiExterior());
    }

    void Scene::changeToExteriorCell(
        const ESM::RefId& extCellId, const ESM::Position& position, bool adjustPlayerPos, bool changeEvent)
    {

        TransitionTimer transition("exterior");
        if (!Diagnostics::ExteriorArrival::active() || Diagnostics::ExteriorArrival::landed)
            Diagnostics::ExteriorArrival::begin();
        if (changeEvent)
            MWBase::Environment::get().getWindowManager()->fadeScreenOut(0.5);
        CellStore& current = mWorld.getWorldModel().getCell(extCellId);

        const osg::Vec2i cellIndex(current.getCell()->getGridX(), current.getCell()->getGridY());

        changeCellGrid(position.asVec3(),
            ESM::ExteriorCellLocation(cellIndex.x(), cellIndex.y(), current.getCell()->getWorldSpace()), changeEvent);

        transition.phase("fade, resolve and grid");
        changePlayerCell(current, position, adjustPlayerPos);
        transition.phase("player and mechanics");

        if (changeEvent)
            MWBase::Environment::get().getWindowManager()->fadeScreenIn(0.5);

        MWBase::Environment::get().getWorld()->getPostProcessor()->setExteriorFlag(true);
        Diagnostics::ExteriorArrival::ready(mWorld.getPlayerPtr().getRefData().getPosition().asVec3());
    }

    CellStore* Scene::getCurrentCell()
    {
        return mCurrentCell;
    }

    void Scene::markCellAsUnchanged()
    {
        mCellChanged = false;
    }

    void Scene::insertCell(
        CellStore& cell, Loading::Listener* loadingListener, const DetourNavigator::UpdateGuard* navigatorUpdateGuard)
    {
        TransitionTimer transition("object insertion");
        Diagnostics::Loading::Metrics metrics;
        Diagnostics::Loading::Session capture(metrics);
        const auto started = Diagnostics::Loading::Clock::now();
        std::array<std::pair<double, ESM::RefId>, 3> slowest;
        const bool isInterior = !cell.isExterior();
        const auto description = cell.getCell()->getDescription();
        const bool reuse = Misc::useInsertion();
        InsertVisitor insertVisitor(cell, loadingListener);
        {
            Diagnostics::Scope phase("scene-cell", description, "collectObjects");
            if (reuse)
                insertVisitor.mToInsert.reserve(cell.count());
            cell.forEach(insertVisitor);
        }
        transition.phase("collect objects");
        {
            Diagnostics::Scope phase("scene-cell", description, "renderAndPhysicsObjects");
            VFS::Path::Normalized staticModel;
            insertVisitor.insert([&](const MWWorld::Ptr& ptr) {
                const auto begin = Diagnostics::Loading::Clock::now();
                addObject(ptr, mWorld, mPagedRefs, *mPhysics, mRendering, reuse ? &staticModel : nullptr);
                const double elapsed = Diagnostics::Loading::milliseconds(Diagnostics::Loading::Clock::now() - begin);
                if (elapsed > slowest.back().first)
                {
                    slowest.back() = { elapsed, ptr.getCellRef().getRefId() };
                    std::sort(
                        slowest.begin(), slowest.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                }
            });
        }
        transition.phase("rendering and physics");
        {
            Diagnostics::Scope phase("scene-cell", description, "navigationObjects");
            insertVisitor.insert([&](const MWWorld::Ptr& ptr) {
                addObject(ptr, mWorld, *mPhysics, mLowestPoint, isInterior, mNavigator, navigatorUpdateGuard);
            });
        }
        transition.phase("navigation objects");
        const double total = Diagnostics::Loading::milliseconds(Diagnostics::Loading::Clock::now() - started);
        if (total >= 50)
        {
            Log(Debug::Info) << "Cell resource timing: " << description << " totalMs=" << total << metrics;
            for (const auto& [elapsed, id] : slowest)
                if (elapsed >= 25)
                    Log(Debug::Info) << "Cell slow object: " << id << " totalMs=" << elapsed;
        }
    }

    void Scene::addObjectToScene(const Ptr& ptr)
    {
        const bool isInterior = mCurrentCell && !mCurrentCell->isExterior();
        try
        {
            addObject(ptr, mWorld, mPagedRefs, *mPhysics, mRendering);
            addObject(ptr, mWorld, *mPhysics, mLowestPoint, isInterior, mNavigator);
            mWorld.scaleObject(ptr, ptr.getCellRef().getScale());
        }
        catch (std::exception& e)
        {
            Log(Debug::Error) << "failed to render '" << ptr.getCellRef().getRefId() << "': " << e.what();
        }
    }

    void Scene::removeObjectFromScene(const Ptr& ptr, bool keepActive)
    {
        MWBase::Environment::get().getMechanicsManager()->remove(ptr, keepActive);
        // You'd expect the sounds attached to the object to be stopped here
        // because the object is nowhere to be heard, but in Morrowind, they're not.
        // They're still stopped when the cell is unloaded
        // or if the player moves away far from the object's position.
        // Todd Howard, Who art in Bethesda, hallowed be Thy name.
        MWBase::Environment::get().getLuaManager()->objectRemovedFromScene(ptr);
        if (const auto object = mPhysics->getObject(ptr))
        {
            if (object->getShapeInstance()->mVisualCollisionType == Resource::VisualCollisionType::None)
                mNavigator.removeObject(DetourNavigator::ObjectId(object), nullptr);
        }
        else if (mPhysics->getActor(ptr))
        {
            mNavigator.removeAgent(mWorld.getPathfindingAgentBounds(ptr));
        }
        mPhysics->remove(ptr);
        mRendering.removeObject(ptr);
        if (ptr.getClass().isActor())
            mRendering.removeWaterRippleEmitter(ptr);
        ptr.getRefData().setBaseNode(nullptr);
    }

    bool Scene::isCellActive(const CellStore& cell)
    {
        return mActiveCells.contains(&cell);
    }

    class PreloadMeshItem : public SceneUtil::WorkItem
    {
    public:
        explicit PreloadMeshItem(VFS::Path::NormalizedView mesh, Resource::SceneManager* sceneManager)
            : mMesh(mesh)
            , mSceneManager(sceneManager)
        {
        }

        void doWork() override
        {
            if (mAborted)
                return;

            try
            {
                mSceneManager->getTemplate(mMesh);
            }
            catch (const std::exception& e)
            {
                Log(Debug::Warning) << "Failed to get mesh template \"" << mMesh << "\" to preload: " << e.what();
            }
        }

        void abort() override { mAborted = true; }

    private:
        VFS::Path::Normalized mMesh;
        Resource::SceneManager* mSceneManager;
        std::atomic_bool mAborted{ false };
    };

    void Scene::preload(const std::string& mesh, bool useAnim)
    {
        Diagnostics::Scope measured("preload-plan", "mesh", "request");
        const VFS::Path::Normalized meshPath = useAnim
            ? Misc::ResourceHelpers::correctActorModelPath(
                  VFS::Path::toNormalized(mesh), mRendering.getResourceSystem()->getVFS())
            : VFS::Path::toNormalized(mesh);

        if (mRendering.getResourceSystem()->getSceneManager()->checkLoaded(meshPath, mRendering.getReferenceTime()))
            return;

        auto* sceneManager = mRendering.getResourceSystem()->getSceneManager();
        const auto generation
            = std::pair(sceneManager->modelSettingsRevision(), sceneManager->getVFS()->getIndexRevision());
        if (Misc::usePreloadPlanCache())
        {
            if (mPendingMeshes.contains(meshPath, generation))
            {
                ++mMeshRequestsCoalesced;
                return;
            }
        }

        auto item = std::make_shared<PreloadMeshItem>(meshPath, mRendering.getResourceSystem()->getSceneManager());
        mRendering.getWorkQueue()->addWorkItem(item);
        const auto isDone = [](const std::shared_ptr<SceneUtil::WorkItem>& v) { return v->isDone(); };
        mWorkItems.erase(std::remove_if(mWorkItems.begin(), mWorkItems.end(), isDone), mWorkItems.end());
        if (Misc::usePreloadPlanCache())
            mPendingMeshes.insert(meshPath, generation, item);
        mWorkItems.emplace_back(std::move(item));
    }

    void Scene::preloadCells(float dt)
    {
        if (dt <= 1e-06)
            return;
        std::vector<PositionCellGrid> exteriorPositions;

        const MWWorld::ConstPtr player = mWorld.getPlayerPtr();
        osg::Vec3f playerPos = player.getRefData().getPosition().asVec3();
        osg::Vec3f moved = playerPos - mLastPlayerPos;
        osg::Vec3f predictedPos = playerPos + moved / dt * mPredictionTime;

        mStaticPredictionInterval = 0.25;
        if (mCurrentCell->isExterior() && Misc::useCostAwarePreload())
        {
            const auto prediction = Terrain::predictPreload(moved.x(), moved.y(), dt,
                mPreloader->preparationLeadTime(mPredictionTime),
                static_cast<float>(ESM::getCellSize(mCurrentCell->getCell()->getWorldSpace())));
            predictedPos = playerPos + osg::Vec3f(prediction.mX, prediction.mY, 0.f);
            mStaticPredictionInterval = prediction.mInterval;
        }

        if (mCurrentCell->isExterior())
        {
            const MWRender::Camera& camera = *mRendering.getCamera();
            exteriorPositions = terrainPreloadPositions(predictedPos, playerPos, camera.getPosition(),
                camera.getMode() == MWRender::Camera::Mode::Static,
                gridCenterToBounds(getNewGridCenter(predictedPos, nullptr)), mCurrentCell->getCell()->getWorldSpace());
        }

        mLastPlayerPos = playerPos;

        if (mPreloadEnabled)
        {
            if (mPreloadExteriorGrid)
                preloadExteriorGrid(playerPos, predictedPos);
            if (mPreloadDoors)
                preloadTeleportDoorDestinations(playerPos, predictedPos);
            if (mPreloadFastTravel)
                preloadFastTravelDestinations(playerPos, exteriorPositions);
        }

        if (!mCurrentCell->isExterior() && mPreloadEnabled && Settings::cells().mPredictExteriorExits
            && mRendering.getReferenceTime() >= mNextExitPrediction)
        {
            mNextExitPrediction = mRendering.getReferenceTime() + 0.2;
            predictExteriorExit(playerPos, predictedPos);
        }
        if (!mPreloader->keepStreamingArrival(exteriorPositions))
            mPreloader->setTerrainPreloadPositions(exteriorPositions);
    }

    void Scene::predictExteriorExit(const osg::Vec3f& position, const osg::Vec3f& predicted)
    {
        const float yaw = mWorld.getPlayerPtr().getRefData().getPosition().rot[2];
        const osg::Vec3f forward(std::sin(yaw), std::cos(yaw), 0.f);
        std::optional<ESM::ExteriorCellLocation> best;
        osg::Vec3f target;
        float bestScore = std::numeric_limits<float>::max();
        const auto consider = [&](const MWWorld::ConstPtr& door) {
            if (!door.getCellRef().getTeleport() || !door.getRefData().isEnabled() || door.mRef->isDeleted())
                return true;
            const auto delta = door.getRefData().getPosition().asVec3() - position;
            const float current = delta.length2();
            const float next = (door.getRefData().getPosition().asVec3() - predicted).length2();
            if (current > mPreloadDistance * mPreloadDistance || (delta * forward <= 0 && next >= current))
                return true;
            const float facing = (delta * forward) / std::max(1.f, std::sqrt(current));
            const float score = std::min(current, next) * (1.f - 0.6f * std::clamp(facing, 0.f, 1.f));
            if (score < bestScore)
            {
                const auto id = door.getCellRef().getDestCell();
                // Speculation must not create runtime cells or send exteriorCreated events.
                std::optional<ESM::ExteriorCellLocation> location;
                if (const auto* ext = id.getIf<ESM::ESM3ExteriorCellRefId>())
                    location.emplace(ext->getX(), ext->getY(), ESM::Cell::sDefaultWorldspaceId);
                else if (id.is<ESM::FormId>())
                {
                    const auto* cell = mWorld.getStore().get<ESM4::Cell>().searchStatic(id);
                    if (cell && cell->isExterior())
                        location = cell->getExteriorCellLocation();
                }
                if (location)
                {
                    bestScore = score;
                    best = location;
                    target = door.getCellRef().getDoorDest().asVec3();
                }
            }
            return true;
        };
        mCurrentCell->forEachTypeConst<ESM::Door>(consider);
        mCurrentCell->forEachTypeConst<ESM4::Door>(consider);
        if (!best)
        {
            mPreloader->cancelPrediction();
            return;
        }
        const auto worldspace = best->mWorldspace;
        const int radius = isEsm4Ext(worldspace) ? Constants::ESM4CellGridRadius : Constants::CellGridRadius;
        const int x = best->mX, y = best->mY;
        mPreloader->predictArrival(mRendering.getTerrainForPreload(worldspace),
            { target, { x-radius, y-radius, x+radius+1, y+radius+1 } });
    }

    void Scene::preloadTeleportDoorDestinations(const osg::Vec3f& playerPos, const osg::Vec3f& predictedPos)
    {
        Diagnostics::Scope measured("preload-plan", "doors", "request");
        std::vector<MWWorld::ConstPtr> teleportDoors;
        std::set<ESM::RefId> destinations;
        const auto collect = [](const CellStore* cellStore) {
            std::vector<ConstPtr> doors;
            for (const auto& door : cellStore->getReadOnlyDoors().mList)
                doors.emplace_back(&door, cellStore);
            return doors;
        };
        for (const MWWorld::CellStore* cellStore : mActiveCells)
        {
            if (!Misc::usePreloadPlanCache())
                teleportDoors = collect(cellStore);
            const auto& doors = Misc::usePreloadPlanCache()
                ? mDoorPlans.get(cellStore, { cellStore->getReferenceListRevision(), getReferenceQueryRevision() },
                      [&] { return collect(cellStore); })
                : teleportDoors;
            for (const MWWorld::ConstPtr& door : doors)
            {
                // Only topology is cached. Door state, destination and position can change.
                if (!door.getCellRef().getTeleport())
                    continue;
                float sqrDistToPlayer = (playerPos - door.getRefData().getPosition().asVec3()).length2();
                sqrDistToPlayer
                    = std::min(sqrDistToPlayer, (predictedPos - door.getRefData().getPosition().asVec3()).length2());

                if (sqrDistToPlayer < mPreloadDistance * mPreloadDistance)
                {
                    const auto destination = door.getCellRef().getDestCell();
                    if (!Misc::usePreloadPlanCache() || destinations.insert(destination).second)
                        if (CellStore* dest = mWorld.getWorldModel().findCell(destination))
                            preloadCellWithSurroundings(*dest);
                }
            }
        }
    }

    void Scene::preloadExteriorGrid(const osg::Vec3f& playerPos, const osg::Vec3f& predictedPos)
    {
        Diagnostics::Scope measured("preload-plan", "exterior-border", "request");
        if (!mWorld.isCellExterior())
            return;

        int halfGridSizePlusOne = mHalfGridSize + 1;

        int cellX, cellY;
        cellX = mCurrentGridCenter.x();
        cellY = mCurrentGridCenter.y();
        ESM::RefId extWorldspace = mWorld.getCurrentWorldspace();

        int cellSize = ESM::getCellSize(extWorldspace);

        struct Candidate
        {
            float mDistance;
            ESM::ExteriorCellLocation mLocation;
            CellStore* mCell = nullptr;
        };
        std::vector<Candidate> candidates;
        const auto buildBorder = [&] {
            std::vector<BorderCell> border;
            for (int dx = -halfGridSizePlusOne; dx <= halfGridSizePlusOne; ++dx)
            {
                for (int dy = -halfGridSizePlusOne; dy <= halfGridSizePlusOne; ++dy)
                {
                    if (dy != halfGridSizePlusOne && dy != -halfGridSizePlusOne && dx != halfGridSizePlusOne
                        && dx != -halfGridSizePlusOne)
                        continue; // only care about the outer (not yet loaded) part of the grid
                    ESM::ExteriorCellLocation cellIndex(cellX + dx, cellY + dy, extWorldspace);
                    border.emplace_back(cellIndex, ESM::indexToPosition(cellIndex, true));
                }
            }
            return border;
        };
        const auto uncached = Misc::usePreloadPlanCache() ? std::vector<BorderCell>{} : buildBorder();
        const auto& border = Misc::usePreloadPlanCache()
            ? mBorderPlans.get({ { cellX, cellY, extWorldspace }, mHalfGridSize, 0 }, 0, buildBorder)
            : uncached;
        for (const auto& [cellIndex, thisCellCenter] : border)
        {
            float dist
                = std::max(std::abs(thisCellCenter.x() - playerPos.x()), std::abs(thisCellCenter.y() - playerPos.y()));
            dist = std::min(dist,
                std::max(
                    std::abs(thisCellCenter.x() - predictedPos.x()), std::abs(thisCellCenter.y() - predictedPos.y())));
            float loadDist = cellSize / 2 + cellSize - mCellLoadingThreshold + mPreloadDistance;

            if (dist < loadDist)
                candidates.push_back({ dist, cellIndex });
        }
        std::stable_sort(
            candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.mDistance < b.mDistance; });
        const auto motion = predictedPos - playerPos;
        const bool prepare = Misc::useTravelPreparation();
        for (auto& candidate : candidates)
        {
            const bool projected = extWorldspace == ESM::Cell::sDefaultWorldspaceId
                && Terrain::isLeadingBorder(candidate.mLocation.mX - cellX, candidate.mLocation.mY - cellY,
                    halfGridSizePlusOne, motion.x(), motion.y(), static_cast<float>(cellSize));
            candidate.mCell = &mWorld.getWorldModel().getExterior(candidate.mLocation);
            mPreloader->preload(*candidate.mCell, mRendering.getReferenceTime(),
                SceneUtil::PreloadPriority::ExteriorBorder, prepare && projected,
                projected && Misc::useRouteGraphics());
        }
        // Promote in reverse order because WorkQueue promotions insert at the front.
        // Repeated predictions refresh retention for the cells still on the likely route.
        for (auto it = candidates.rbegin(); it != candidates.rend(); ++it)
            mPreloader->prioritize(prepare ? *it->mCell : mWorld.getWorldModel().getExterior(it->mLocation));

        const double time = mRendering.getReferenceTime();
        if (Misc::useCellRenderPreparation()
            && (time < mLastStaticPrediction || time >= mLastStaticPrediction + mStaticPredictionInterval))
        {
            mLastStaticPrediction = time;
            for (const auto& [x, y] : Terrain::nextGridCells(cellX, cellY, mHalfGridSize,
                     motion.x(), motion.y(), static_cast<float>(cellSize)))
                mPreloader->preloadStaticExterior({ x, y, extWorldspace }, time);
        }
    }

    void Scene::prepareSavedArrival(const Ptr& player)
    {
        if (!mPreloadEnabled || !player.isInCell())
            return;
        // Called after dynamic records have been validated. Workers receive
        // resource snapshots, while player setup continues on the scene owner.
        CellStore& cell = *player.getCell();
        if (cell.isExterior())
        {
            const auto location = cell.getCell()->getExteriorCellLocation();
            auto* terrain = mRendering.getTerrainForPreload(location.mWorldspace);
            mPreloader->setTerrain(terrain);
            const int radius
                = isEsm4Ext(location.mWorldspace) ? Constants::ESM4CellGridRadius : Constants::CellGridRadius;
            const osg::Vec4i grid(
                location.mX - radius, location.mY - radius, location.mX + radius + 1, location.mY + radius + 1);
            mPreloader->predictArrival(terrain, { player.getRefData().getPosition().asVec3(), grid });
        }
        preloadCellWithSurroundings(cell);
    }

    void Scene::preloadCellWithSurroundings(CellStore& cell)
    {
        Diagnostics::Scope measured("preload-plan", "destination", "request");
        if (!cell.isExterior())
        {
            mPreloader->preload(cell, mRendering.getReferenceTime());
            return;
        }

        const int cellX = cell.getCell()->getGridX();
        const int cellY = cell.getCell()->getGridY();
        const ESM::RefId worldspace = cell.getCell()->getWorldSpace();
        const int halfGridSize = isEsm4Ext(worldspace) ? Constants::ESM4CellGridRadius : Constants::CellGridRadius;
        const auto makePlan = [&] {
            std::vector<std::pair<int, int>> cells;
            const std::size_t gridSize = static_cast<std::size_t>(2 * halfGridSize + 1);
            cells.reserve(gridSize * gridSize);

            iterateOverCellsAround(cellX, cellY, halfGridSize, [&](int x, int y) { cells.emplace_back(x, y); });

            sortCellsToLoad(cellX, cellY, cells);

            // Always submit the desired cells, including cache hits. Truncating this
            // list to unused capacity prevented timestamp refreshes when the cache
            // was full and could discard useful door destinations as expired.
            // CellPreloader already bounds new jobs and evicts only old entries.
            // Limit speculative CellStore loading to the configured total capacity.
            if (cells.size() > mPreloader->getMaxCacheSize())
                cells.resize(mPreloader->getMaxCacheSize());
            std::vector<CellStore*> plan;
            plan.reserve(cells.size());
            for (const auto& [x, y] : cells)
                plan.push_back(&mWorld.getWorldModel().getExterior(ESM::ExteriorCellLocation(x, y, worldspace)));
            return plan;
        };
        const auto uncached = Misc::usePreloadPlanCache() ? std::vector<CellStore*>{} : makePlan();
        const auto& plan = Misc::usePreloadPlanCache()
            ? mDestinationPlans.get(
                  { { cellX, cellY, worldspace }, halfGridSize, mPreloader->getMaxCacheSize() }, 0, makePlan)
            : uncached;
        for (CellStore* target : plan)
            mPreloader->preload(*target, mRendering.getReferenceTime());
    }

    void Scene::preloadCell(CellStore& cell)
    {
        mPreloader->preload(cell, mRendering.getReferenceTime());
    }

    void Scene::preloadTerrain(const osg::Vec3f& pos, ESM::RefId worldspace, bool sync)
    {
        if (mRendering.getTerrain()->getWorldspace() != worldspace)
            throw std::runtime_error("preloadTerrain can only work with the current exterior worldspace");

        ESM::ExteriorCellLocation cellPos = ESM::positionToExteriorCellLocation(pos.x(), pos.y(), worldspace);
        // Teleports preload their destination alone.
        const std::vector<PositionCellGrid> positions = terrainPreloadPositions(
            pos, pos, osg::Vec3f(), false, gridCenterToBounds({ cellPos.mX, cellPos.mY }), worldspace);
        mPreloader->abortTerrainPreloadExcept(&positions.front());
        mPreloader->setTerrainPreloadPositions(positions);
        if (!sync)
            return;

        Loading::Listener* loadingListener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        Loading::ScopedLoad load(loadingListener);

        loadingListener->setLabel("#{OMWEngine:InitializingData}");

        mPreloader->syncTerrainLoad(*loadingListener);
    }

    void Scene::reloadTerrain()
    {
        mPreloader->setTerrainPreloadPositions({});
    }

    struct ListFastTravelDestinationsVisitor
    {
        ListFastTravelDestinationsVisitor(float preloadDist, const osg::Vec3f& playerPos)
            : mPreloadDist(preloadDist)
            , mPlayerPos(playerPos)
        {
        }

        bool operator()(const MWWorld::Ptr& ptr)
        {
            if ((ptr.getRefData().getPosition().asVec3() - mPlayerPos).length2() > mPreloadDist * mPreloadDist)
                return true;

            if (ptr.getClass().isNpc())
            {
                const std::vector<ESM::Transport::Dest>& transport = ptr.get<ESM::NPC>()->mBase->mTransport.mList;
                mList.insert(mList.begin(), transport.begin(), transport.end());
            }
            else
            {
                const std::vector<ESM::Transport::Dest>& transport = ptr.get<ESM::Creature>()->mBase->mTransport.mList;
                mList.insert(mList.begin(), transport.begin(), transport.end());
            }
            return true;
        }
        float mPreloadDist;
        osg::Vec3f mPlayerPos;
        std::vector<ESM::Transport::Dest> mList;
    };

    void Scene::preloadFastTravelDestinations(
        const osg::Vec3f& playerPos, std::vector<PositionCellGrid>& exteriorPositions)
    {
        ListFastTravelDestinationsVisitor listVisitor(mPreloadDistance, playerPos);
        ESM::RefId extWorldspace = mWorld.getCurrentWorldspace();
        for (MWWorld::CellStore* cellStore : mActiveCells)
        {
            cellStore->forEachType<ESM::NPC>(listVisitor);
            cellStore->forEachType<ESM::Creature>(listVisitor);
        }

        for (ESM::Transport::Dest& dest : listVisitor.mList)
        {
            if (!dest.mCellName.empty())
                preloadCell(mWorld.getWorldModel().getInterior(dest.mCellName));
            else
            {
                osg::Vec3f pos = dest.mPos.asVec3();
                const ESM::ExteriorCellLocation cellIndex
                    = ESM::positionToExteriorCellLocation(pos.x(), pos.y(), extWorldspace);
                preloadCellWithSurroundings(mWorld.getWorldModel().getExterior(cellIndex));
                exteriorPositions.push_back(PositionCellGrid{ pos, gridCenterToBounds(getNewGridCenter(pos)) });
            }
        }
    }

    void Scene::reportStats(unsigned int frameNumber, Misc::FrameStats& stats) const
    {
        mPreloader->reportStats(frameNumber, stats);
        stats.setAttribute(frameNumber, "Preload Plan Builds",
            static_cast<double>(mDoorPlans.builds() + mDestinationPlans.builds() + mBorderPlans.builds()));
        stats.setAttribute(frameNumber, "Preload Plan Reuses",
            static_cast<double>(mDoorPlans.hits() + mDestinationPlans.hits() + mBorderPlans.hits()));
        stats.setAttribute(frameNumber, "Preload Mesh Requests Coalesced", static_cast<double>(mMeshRequestsCoalesced));
    }
}
