#include "mapwindow.hpp"

#include <chrono>
#include <cstdlib>
#include "mapimagemarker.hpp"

#include <osg/Texture2D>

#include <MyGUI_Button.h>
#include <MyGUI_FactoryManager.h>
#include <MyGUI_Gui.h>
#include <MyGUI_ImageBox.h>
#include <MyGUI_InputManager.h>
#include <MyGUI_LanguageManager.h>
#include <MyGUI_RenderManager.h>
#include <MyGUI_RotatingSkin.h>
#include <MyGUI_ScrollView.h>
#include <MyGUI_TextIterator.h>
#include <MyGUI_Window.h>

#include <components/diagnostics/timing.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/globalmap.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadregn.hpp>
#include <components/esm4/loaddoor.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/myguiplatform/myguitexture.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/worldmodel.hpp"

#include "../mwrender/globalmap.hpp"
#include "../mwrender/localmap.hpp"

#include "../mwmechanics/creaturestats.hpp"

#include "confirmationdialog.hpp"

#include <limits>

namespace
{

    constexpr int cellSize = Constants::CellSizeInUnits;
    constexpr float speed = 1.08f; // the zoom speed, it should be greater than 1

    bool validLocationPosition(float x, float y)
    {
        const double limit = static_cast<double>(std::numeric_limits<int>::max()) - 1;
        return std::isfinite(x) && std::isfinite(y) && std::abs(static_cast<double>(x) / cellSize) < limit
            && std::abs(static_cast<double>(y) / cellSize) < limit;
    }

    std::pair<int, int> locationBucket(float x, float y)
    {
        return { static_cast<int>(std::floor(static_cast<double>(x) / cellSize)),
            static_cast<int>(std::floor(static_cast<double>(y) / cellSize)) };
    }

    std::string readableLocationName(std::string_view name, const ESM::RefId& regionId)
    {
        if (!name.empty() && !MWGui::SmartMap::isInternalLocationName(name))
            return std::string(name);
        if (!regionId.empty())
        {
            const auto* region = MWBase::Environment::get().getESMStore()->get<ESM::Region>().search(regionId);
            if (region && !region->mName.empty() && !MWGui::SmartMap::isInternalLocationName(region->mName))
                return region->mName;
        }
        return {};
    }

    enum LocalMapWidgetDepth
    {
        Local_MarkerAboveFogLayer = 0,
        Local_CompassLayer = 1,
        Local_FogLayer = 2,
        Local_MarkerLayer = 3,
        Local_MapLayer = 4
    };

    enum GlobalMapWidgetDepth
    {
        Global_CompassLayer = 0,
        Global_MarkerLayer = 1,
        Global_ExploreOverlayLayer = 2,
        Global_MapLayer = 3
    };
}

namespace MWGui
{
    /// @brief A widget that changes its color when hovered.
    class MarkerWidget final : public MyGUI::Widget
    {
        MYGUI_RTTI_DERIVED(MarkerWidget)

    public:
        void setNormalColour(const MyGUI::Colour& colour)
        {
            mNormalColour = colour;
            setColour(colour);
        }

        void setHoverColour(const MyGUI::Colour& colour) { mHoverColour = colour; }

    private:
        MyGUI::Colour mNormalColour;
        MyGUI::Colour mHoverColour;

        void onMouseLostFocus(MyGUI::Widget* /*newWidget*/) override { setColour(mNormalColour); }

        void onMouseSetFocus(MyGUI::Widget* /*oldWidget*/) override { setColour(mHoverColour); }
    };

    MyGUI::IntRect createRect(const MyGUI::IntPoint& center, int radius)
    {
        return { center.left - radius, center.top - radius, center.left + radius, center.top + radius };
    }

    int getLocalViewingDistance()
    {
        if (!Settings::map().mAllowZooming)
            return Constants::CellGridRadius;
        if (!Settings::terrain().mDistantTerrain)
            return Constants::CellGridRadius;
        const int viewingDistanceInCells
            = static_cast<int>(Settings::camera().mViewingDistance / Constants::CellSizeInUnits);
        return std::clamp(
            viewingDistanceInCells, Constants::CellGridRadius, Settings::map().mMaxLocalViewingDistance.get());
    }

    ESM::RefId getCellIdInWorldSpace(const MWWorld::Cell& cell, int x, int y)
    {
        if (cell.isExterior())
            return ESM::Cell::generateIdForCell(true, {}, x, y);
        return cell.getId();
    }

    void setCanvasSize(MyGUI::ScrollView* scrollView, const MyGUI::IntRect& grid, int widgetSize)
    {
        scrollView->setCanvasSize(widgetSize * (grid.width() + 1), widgetSize * (grid.height() + 1));
    }

    void CustomMarkerCollection::addMarker(const ESM::CustomMarker& marker, bool triggerEvent)
    {
        mMarkers.insert(std::make_pair(marker.mCell, marker));
        if (triggerEvent)
            eventMarkersChanged();
    }

    void CustomMarkerCollection::deleteMarker(const ESM::CustomMarker& marker)
    {
        std::pair<ContainerType::iterator, ContainerType::iterator> range = mMarkers.equal_range(marker.mCell);

        for (ContainerType::iterator it = range.first; it != range.second; ++it)
        {
            if (it->second == marker)
            {
                mMarkers.erase(it);
                eventMarkersChanged();
                return;
            }
        }
        throw std::runtime_error("can't find marker to delete");
    }

    void CustomMarkerCollection::updateMarker(const ESM::CustomMarker& marker, const std::string& newNote)
    {
        std::pair<ContainerType::iterator, ContainerType::iterator> range = mMarkers.equal_range(marker.mCell);

        for (ContainerType::iterator it = range.first; it != range.second; ++it)
        {
            if (it->second == marker)
            {
                it->second.mNote = newNote;
                eventMarkersChanged();
                return;
            }
        }
        throw std::runtime_error("can't find marker to update");
    }

    void CustomMarkerCollection::clear()
    {
        mMarkers.clear();
        eventMarkersChanged();
    }

    CustomMarkerCollection::ContainerType::const_iterator CustomMarkerCollection::begin() const
    {
        return mMarkers.begin();
    }

    CustomMarkerCollection::ContainerType::const_iterator CustomMarkerCollection::end() const
    {
        return mMarkers.end();
    }

    CustomMarkerCollection::RangeType CustomMarkerCollection::getMarkers(const ESM::RefId& cellId) const
    {
        return mMarkers.equal_range(cellId);
    }

    size_t CustomMarkerCollection::size() const
    {
        return mMarkers.size();
    }

    // ------------------------------------------------------

    LocalMapBase::LocalMapBase(
        CustomMarkerCollection& markers, MWRender::LocalMap* localMapRender, bool fogOfWarEnabled)
        : mLocalMapRender(localMapRender)
        , mFogOfWarEnabled(fogOfWarEnabled)
        , mCustomMarkers(markers)
    {
        const auto* vfs = MWBase::Environment::get().getResourceSystem()->getVFS();
        const VFS::Path::Normalized skin("mapicons/markers.tsv");
        if (vfs->exists(skin))
        {
            auto stream = vfs->get(skin);
            mIconSet = MapMarkers::IconSet::read(*stream, [vfs](std::string_view path) {
                return vfs->exists(VFS::Path::Normalized(path));
            });
        }
        mCustomMarkers.eventMarkersChanged += MyGUI::newDelegate(this, &LocalMapBase::updateCustomMarkers);
    }

    LocalMapBase::~LocalMapBase()
    {
        mCustomMarkers.eventMarkersChanged -= MyGUI::newDelegate(this, &LocalMapBase::updateCustomMarkers);
    }

    MWGui::LocalMapBase::MapEntry& LocalMapBase::addMapEntry()
    {
        const int mapWidgetSize = static_cast<int>(getWidgetSize());
        MyGUI::ImageBox* map = mLocalMap->createWidget<MyGUI::ImageBox>(
            "ImageBox", MyGUI::IntCoord(0, 0, mapWidgetSize, mapWidgetSize), MyGUI::Align::Top | MyGUI::Align::Left);
        map->setDepth(Local_MapLayer);

        MyGUI::ImageBox* fog = mLocalMap->createWidget<MyGUI::ImageBox>(
            "ImageBox", MyGUI::IntCoord(0, 0, mapWidgetSize, mapWidgetSize), MyGUI::Align::Top | MyGUI::Align::Left);
        fog->setDepth(Local_FogLayer);
        fog->setColour(MyGUI::Colour(0, 0, 0));

        map->setNeedMouseFocus(false);
        fog->setNeedMouseFocus(false);

        return mMaps.emplace_back(map, fog);
    }

    void LocalMapBase::init(MyGUI::ScrollView* widget, MyGUI::ImageBox* compass, int cellDistance)
    {
        mLocalMap = widget;
        mCompass = compass;
        mGrid = createRect({ 0, 0 }, cellDistance);

        const int mapWidgetSize = static_cast<int>(getWidgetSize());
        setCanvasSize(mLocalMap, mGrid, mapWidgetSize);

        mCompass->setDepth(Local_CompassLayer);
        mCompass->setNeedMouseFocus(false);

        int numCells = (mGrid.width() + 1) * (mGrid.height() + 1);
        for (int i = 0; i < numCells; ++i)
            addMapEntry();
    }

    bool LocalMapBase::toggleFogOfWar()
    {
        mFogOfWarToggled = !mFogOfWarToggled;
        applyFogOfWar();
        return mFogOfWarToggled;
    }

    void LocalMapBase::applyFogOfWar()
    {
        if (!mFogOfWarToggled || !mFogOfWarEnabled)
        {
            for (auto& entry : mMaps)
            {
                entry.mFogWidget->setImageTexture({});
                entry.mFogTexture.reset();
            }
        }

        redraw();
    }

    MyGUI::IntPoint LocalMapBase::getPosition(int cellX, int cellY, float nX, float nY) const
    {
        // normalized cell coordinates
        auto mapWidgetSize = getWidgetSize();
        return MyGUI::IntPoint(static_cast<int>(std::round((nX + cellX - mGrid.left) * mapWidgetSize)),
            static_cast<int>(std::round((nY - cellY + mGrid.bottom) * mapWidgetSize)));
    }

    MyGUI::IntPoint LocalMapBase::getMarkerPosition(float worldX, float worldY, MarkerUserData& markerPos) const
    {
        osg::Vec2i cellIndex;
        // normalized cell coordinates
        float nX, nY;

        if (mActiveCell->isExterior())
        {
            ESM::ExteriorCellLocation cellPos = ESM::positionToExteriorCellLocation(worldX, worldY);
            cellIndex.x() = cellPos.mX;
            cellIndex.y() = cellPos.mY;

            nX = (worldX - cellSize * cellIndex.x()) / cellSize;
            // Image space is -Y up, cells are Y up
            nY = 1 - (worldY - cellSize * cellIndex.y()) / cellSize;
        }
        else
            mLocalMapRender->worldToInteriorMapPosition({ worldX, worldY }, nX, nY, cellIndex.x(), cellIndex.y());

        markerPos.cellX = cellIndex.x();
        markerPos.cellY = cellIndex.y();
        markerPos.nX = nX;
        markerPos.nY = nY;
        return getPosition(markerPos.cellX, markerPos.cellY, markerPos.nX, markerPos.nY);
    }

    MyGUI::IntCoord LocalMapBase::getMarkerCoordinates(
        float worldX, float worldY, MarkerUserData& markerPos, unsigned short markerSize) const
    {
        int halfMarkerSize = markerSize / 2;
        auto position = getMarkerPosition(worldX, worldY, markerPos);
        return MyGUI::IntCoord(position.left - halfMarkerSize, position.top - halfMarkerSize, markerSize, markerSize);
    }

    MapImageMarker* LocalMapBase::createDoorMarker() const
    {
        auto* widget = mLocalMap->createWidget<MapImageMarker>("ImageBox", {}, MyGUI::Align::Default);
        widget->setDepth(Local_MarkerLayer);
        widget->setNeedMouseFocus(true);
        widget->setUserString("ToolTipType", "MapMarker");
        widget->setUserData(MarkerUserData(mLocalMapRender));
        return widget;
    }

    int LocalMapBase::doorMarkerSize(const MarkerUserData& data) const
    {
        if (!Settings::map().mLocalDoorIcons || data.doorIcon == 0)
            return 8;
        return MapMarkers::localIconExtent(Settings::map().mLocalDoorIconSize.get(), mLocalMapZoom,
            Settings::map().mLocationIconMaximumSize.get());
    }

    void LocalMapBase::styleDoorMarker(MapImageMarker* widget) const
    {
        auto& data = *widget->getUserData<MarkerUserData>();
        const bool icon = Settings::map().mLocalDoorIcons && data.doorIcon != 0;
        const auto& art = mIconSet.door(data.doorIcon);
        widget->setMarkerImage(icon ? art.select(Settings::map().mLocationIconColours == 2) : "textures/door_icon.dds",
            icon ? 32 : 8);
        auto& language = MyGUI::LanguageManager::getInstance();
        widget->setMarkerColours(icon ? MyGUI::Colour::White : MyGUI::Colour::parse(language.replaceTags("#{fontcolour=normal}")),
            icon ? MyGUI::Colour(0.85f, 0.85f, 0.85f) : MyGUI::Colour::parse(language.replaceTags("#{fontcolour=normal_over}")));
        updateMarkerCoordinates(widget, doorMarkerSize(data));
    }

    void LocalMapBase::refreshDoorIcons()
    {
        if (!mActiveCell) return;
        for (auto* widget : currentDoorMarkersWidgets())
            styleDoorMarker(widget);
        redraw();
    }

    void LocalMapBase::centerView()
    {
        MyGUI::IntPoint pos = mCompass->getPosition() + MyGUI::IntPoint{ 16, 16 };
        MyGUI::IntSize viewsize = mLocalMap->getSize();
        MyGUI::IntPoint viewOffset((viewsize.width / 2) - pos.left, (viewsize.height / 2) - pos.top);
        mLocalMap->setViewOffset(viewOffset);
    }

    void LocalMapBase::updateMarkerCoordinates(MyGUI::Widget* widget, unsigned short markerSize) const
    {
        MarkerUserData& markerPos(*widget->getUserData<MarkerUserData>());
        auto position = getPosition(markerPos.cellX, markerPos.cellY, markerPos.nX, markerPos.nY);
        MyGUI::IntCoord coord(position.left - markerSize / 2, position.top - markerSize / 2, markerSize, markerSize);
        widget->setCoord(coord);
    }

    std::vector<MapImageMarker*>& LocalMapBase::currentDoorMarkersWidgets()
    {
        return mActiveCell->isExterior() ? mExteriorDoorMarkerWidgets : mInteriorDoorMarkerWidgets;
    }

    void LocalMapBase::updateCustomMarkers()
    {
        for (MyGUI::Widget* widget : mCustomMarkerWidgets)
            MyGUI::Gui::getInstance().destroyWidget(widget);
        mCustomMarkerWidgets.clear();
        if (!mActiveCell)
            return;
        auto updateMarkers = [this](CustomMarkerCollection::RangeType markers) {
            for (auto it = markers.first; it != markers.second; ++it)
            {
                const ESM::CustomMarker& marker = it->second;
                MarkerUserData markerPos(mLocalMapRender);
                MarkerWidget* markerWidget = mLocalMap->createWidget<MarkerWidget>("CustomMarkerButton",
                    getMarkerCoordinates(marker.mWorldX, marker.mWorldY, markerPos, 16), MyGUI::Align::Default);
                markerWidget->setDepth(Local_MarkerAboveFogLayer);
                markerWidget->setUserString("ToolTipType", "Layout");
                markerWidget->setUserString("ToolTipLayout", "TextToolTipOneLine");
                markerWidget->setUserString("Caption_TextOneLine", MyGUI::TextIterator::toTagsString(marker.mNote));
                markerWidget->setNormalColour(MyGUI::Colour(0.6f, 0.6f, 0.6f));
                markerWidget->setHoverColour(MyGUI::Colour(1.0f, 1.0f, 1.0f));
                markerWidget->setUserData(marker);
                markerWidget->setNeedMouseFocus(true);
                customMarkerCreated(markerWidget);
                mCustomMarkerWidgets.push_back(markerWidget);
            }
        };
        if (mActiveCell->isExterior())
        {
            for (int x = mGrid.left; x <= mGrid.right; ++x)
            {
                for (int y = mGrid.top; y <= mGrid.bottom; ++y)
                {
                    ESM::RefId cellRefId = getCellIdInWorldSpace(*mActiveCell, x, y);
                    updateMarkers(mCustomMarkers.getMarkers(cellRefId));
                }
            }
        }
        else
            updateMarkers(mCustomMarkers.getMarkers(mActiveCell->getId()));

        redraw();
    }

    void LocalMapBase::setActiveCell(const MWWorld::Cell& cell)
    {
        if (&cell == mActiveCell)
            return; // don't do anything if we're still in the same cell

        mInteriorDoorMarkersReady = false;

        // Remove all interior door markers
        mDoorMarkersToRecycle.insert(
            mDoorMarkersToRecycle.end(), mInteriorDoorMarkerWidgets.begin(), mInteriorDoorMarkerWidgets.end());
        for (MapImageMarker* widget : mInteriorDoorMarkerWidgets)
            widget->setVisible(false);
        mInteriorDoorMarkerWidgets.clear();

        const int x = cell.getGridX();
        const int y = cell.getGridY();

        const MyGUI::IntRect prevGrid = mGrid;

        if (cell.isExterior())
        {
            std::optional<MyGUI::IntRect> previousActiveGrid;
            if (mActiveCell && mActiveCell->isExterior())
                previousActiveGrid
                    = createRect({ mActiveCell->getGridX(), mActiveCell->getGridY() }, Constants::CellGridRadius);
            mGrid = createRect({ x, y }, getLocalViewingDistance());
            const MyGUI::IntRect activeGrid = createRect({ x, y }, Constants::CellGridRadius);

            mExteriorDoorMarkerWidgets.clear();
            for (auto it = mExteriorDoorsByCell.begin(); it != mExteriorDoorsByCell.end();)
            {
                const auto& [coord, doors] = *it;
                const MyGUI::IntPoint pos(coord.first, coord.second);
                // Remove markers that fall outside the rendered map and ones that are new to the active grid.
                // Scripts can enable/disable doors, requiring us to update the markers. Morrowind.exe only updates
                // markers when a cell is added to the active grid.
                if (!mGrid.inside(pos)
                    || (previousActiveGrid && !previousActiveGrid->inside(pos) && activeGrid.inside(pos)))
                {
                    mDoorMarkersToRecycle.insert(mDoorMarkersToRecycle.end(), doors.begin(), doors.end());
                    for (MapImageMarker* widget : doors)
                        widget->setVisible(false);
                    it = mExteriorDoorsByCell.erase(it);
                }
                else
                {
                    mExteriorDoorMarkerWidgets.insert(mExteriorDoorMarkerWidgets.end(), doors.begin(), doors.end());
                    ++it;
                }
            }

            if (mActiveCell && mActiveCell->isExterior())
            {
                for (int cx = prevGrid.left; cx <= prevGrid.right; ++cx)
                {
                    for (int cy = prevGrid.top; cy <= prevGrid.bottom; ++cy)
                    {
                        if (!mGrid.inside({ cx, cy }))
                            mLocalMapRender->removeExteriorCell(cx, cy);
                    }
                }
            }
        }
        else
        {
            mGrid = mLocalMapRender->getInteriorGrid();
            // Remove all exterior door markers
            mDoorMarkersToRecycle.insert(
                mDoorMarkersToRecycle.end(), mExteriorDoorMarkerWidgets.begin(), mExteriorDoorMarkerWidgets.end());
            for (MapImageMarker* widget : mExteriorDoorMarkerWidgets)
                widget->setVisible(false);
            mExteriorDoorMarkerWidgets.clear();
            mExteriorDoorsByCell.clear();
        }

        mActiveCell = &cell;

        constexpr auto resetEntry = [](MapEntry& entry, bool visible, const MyGUI::IntPoint* position) {
            entry.mMapWidget->setVisible(visible);
            entry.mFogWidget->setVisible(visible);
            if (position)
            {
                entry.mMapWidget->setPosition(*position);
                entry.mFogWidget->setPosition(*position);
            }
            entry.mMapWidget->setRenderItemTexture(nullptr);
            entry.mFogWidget->setRenderItemTexture(nullptr);
            entry.mMapTexture.reset();
            entry.mFogTexture.reset();
            entry.mDeferredMap = false;
        };

        std::size_t usedEntries = 0;
        for (int cx = mGrid.left; cx <= mGrid.right; ++cx)
        {
            for (int cy = mGrid.top; cy <= mGrid.bottom; ++cy)
            {
                MapEntry& entry = usedEntries < mMaps.size() ? mMaps[usedEntries] : addMapEntry();
                entry.mCellX = cx;
                entry.mCellY = cy;
                MyGUI::IntPoint position = getPosition(cx, cy, 0, 0);
                resetEntry(entry, true, &position);
                ++usedEntries;
            }
        }
        for (std::size_t i = usedEntries; i < mMaps.size(); ++i)
        {
            resetEntry(mMaps[i], false, nullptr);
        }

        if (prevGrid.width() != mGrid.width() || prevGrid.height() != mGrid.height())
            updateLocalMap();

        // Delay the door markers update until scripts have been given a chance to run.
        // If we don't do this, door markers that should be disabled will still appear on the map.
        mNeedDoorMarkersUpdate = true;

        for (auto* widget : currentDoorMarkersWidgets())
            updateMarkerCoordinates(widget, doorMarkerSize(*widget->getUserData<MarkerUserData>()));

        updateMagicMarkers();
        updateCustomMarkers();
    }

    void LocalMapBase::requestMapRender(const MWWorld::CellStore* cell)
    {
        mLocalMapRender->requestMap(cell);
    }

    void LocalMapBase::redraw()
    {
        // Redraw children in proper order
        mLocalMap->getParent()->_updateChilds();
    }

    float LocalMapBase::getWidgetSize() const
    {
        return mLocalMapZoom * Settings::map().mLocalMapWidgetSize;
    }

    void LocalMapBase::setPlayerPos(int cellX, int cellY, const float nx, const float ny)
    {
        MyGUI::IntPoint pos = getPosition(cellX, cellY, nx, ny) - MyGUI::IntPoint{ 16, 16 };

        if (pos != mCompass->getPosition())
        {
            notifyPlayerUpdate();

            mCompass->setPosition(pos);
        }
        osg::Vec2f curPos((cellX + nx) * cellSize, (cellY + 1 - ny) * cellSize);
        if ((curPos - mCurPos).length2() > 0.001)
        {
            mCurPos = curPos;
            centerView();
        }
    }

    void LocalMapBase::setPlayerDir(const float x, const float y)
    {
        if (x == mLastDirectionX && y == mLastDirectionY)
            return;

        notifyPlayerUpdate();

        MyGUI::ISubWidget* main = mCompass->getSubWidgetMain();
        MyGUI::RotatingSkin* rotatingSubskin = main->castType<MyGUI::RotatingSkin>();
        rotatingSubskin->setCenter(MyGUI::IntPoint(16, 16));
        float angle = std::atan2(x, y);
        rotatingSubskin->setAngle(angle);

        mLastDirectionX = x;
        mLastDirectionY = y;
    }

    void LocalMapBase::addDetectionMarkers(int type)
    {
        std::vector<MWWorld::Ptr> markers;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        world->listDetectedReferences(world->getPlayerPtr(), markers, MWBase::World::DetectionType(type));
        if (markers.empty())
            return;

        std::string_view markerTexture;
        if (type == MWBase::World::Detect_Creature)
        {
            markerTexture = "textures\\detect_animal_icon.dds";
        }
        if (type == MWBase::World::Detect_Key)
        {
            markerTexture = "textures\\detect_key_icon.dds";
        }
        if (type == MWBase::World::Detect_Enchantment)
        {
            markerTexture = "textures\\detect_enchantment_icon.dds";
        }

        for (const MWWorld::Ptr& ptr : markers)
        {
            const ESM::Position& worldPos = ptr.getRefData().getPosition();
            MarkerUserData markerPos(mLocalMapRender);
            MyGUI::ImageBox* markerWidget = mLocalMap->createWidget<MyGUI::ImageBox>("ImageBox",
                getMarkerCoordinates(worldPos.pos[0], worldPos.pos[1], markerPos, 8), MyGUI::Align::Default);
            markerWidget->setDepth(Local_MarkerAboveFogLayer);
            markerWidget->setImageTexture(markerTexture);
            markerWidget->setImageCoord(MyGUI::IntCoord(0, 0, 8, 8));
            markerWidget->setNeedMouseFocus(false);
            markerWidget->setUserData(markerPos);
            mMagicMarkerWidgets.push_back(markerWidget);
        }
    }

    void LocalMapBase::onFrame(float dt)
    {
        if (mNeedDoorMarkersUpdate)
        {
            updateDoorMarkers();
            mNeedDoorMarkersUpdate = false;
        }

        mMarkerUpdateTimer += dt;

        if (mMarkerUpdateTimer >= 0.25)
        {
            mMarkerUpdateTimer = 0;
            updateMagicMarkers();
        }

        updateRequiredMaps();
    }

    bool widgetCropped(MyGUI::Widget* widget, MyGUI::Widget* cropTo)
    {
        MyGUI::IntRect coord = widget->getAbsoluteRect();
        MyGUI::IntRect croppedCoord = cropTo->getAbsoluteRect();
        return !coord.intersect(croppedCoord);
    }

    void LocalMapBase::updateRequiredMaps()
    {
        if (!mActiveCell)
            return;

        // A HUD layout can hide the parent while its minimap and tiles still
        // report visible. A closed map window and the world-map tab also have
        // no use for neighbour cameras. Leave explicit cell exploration alone.
        bool defer = false;
        // Preserve the current tile for exploration. Neighbour colour
        // textures have no consumer while the map or its parent is hidden.
        // Keep explicit travel-render overrides and the combined off switch.
        static const bool deferNeighbours
            = Misc::useRouteGraphics() && std::getenv("OPENMW_TRAVEL_RENDER") == nullptr;
        const bool allHiddenTiles = Misc::useTravelRender();
        if ((allHiddenTiles || deferNeighbours) && mActiveCell->isExterior())
        {
            for (MyGUI::Widget* w = mLocalMap; w; w = w->getParent())
            {
                if (!w->getVisible())
                {
                    defer = true;
                    break;
                }
            }
        }

        bool needRedraw = false;
        for (MapEntry& entry : mMaps)
        {
            if (!entry.mMapWidget->getVisible() || widgetCropped(entry.mMapWidget, mLocalMap))
                continue;

            if (!entry.mMapTexture && defer
                && (allHiddenTiles || entry.mCellX != mActiveCell->getGridX() || entry.mCellY != mActiveCell->getGridY()))
            {
                // The normal update below still attaches fog and schedules
                // marker work. Keep the map optional disengaged to retry on
                // the first visible frame, even if the player has stopped.
                if (!entry.mDeferredMap)
                {
                    Diagnostics::Scope timing("graphics", "localMap", "hiddenFog");
                    mLocalMapRender->requestExteriorFog(&MWBase::Environment::get().getWorldModel()->getExterior(
                        ESM::ExteriorCellLocation(entry.mCellX, entry.mCellY, ESM::Cell::sDefaultWorldspaceId)));
                    entry.mDeferredMap = true;
                }
            }
            else if (!entry.mMapTexture)
            {
                if (mActiveCell->isExterior())
                {
                    Diagnostics::Scope timing("graphics", "localMap", entry.mDeferredMap ? "resume" : "request");
                    requestMapRender(&MWBase::Environment::get().getWorldModel()->getExterior(
                        ESM::ExteriorCellLocation(entry.mCellX, entry.mCellY, ESM::Cell::sDefaultWorldspaceId)));
                    entry.mDeferredMap = false;
                }

                entry.mMapTexture = mLocalMapRender->makeMapGuiTexture(entry.mCellX, entry.mCellY);
                if (*entry.mMapTexture)
                {
                    entry.mMapWidget->setRenderItemTexture(entry.mMapTexture->get());
                    // The widget is Y-down, the RTT image is Y-up, so this UV is inverted
                    entry.mMapWidget->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 1.f, 1.f, 0.f));
                    needRedraw = true;
                }
            }
            if (!entry.mFogTexture && mFogOfWarToggled && mFogOfWarEnabled)
            {
                entry.mFogTexture = mLocalMapRender->makeFogOfWarGuiTexture(entry.mCellX, entry.mCellY);
                if (*entry.mFogTexture)
                {
                    entry.mFogWidget->setRenderItemTexture(entry.mFogTexture->get());
                    // For inexplicable historical reasons the fog texture is Y-down so this UV is *not* inverted
                    entry.mFogWidget->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 0.f, 1.f, 1.f));
                }
                else
                    entry.mFogWidget->setImageTexture("black");
                needRedraw = true;
                // Newly uncovered chunk, make sure to draw door markers right away instead of waiting for a cell
                // transition
                mNeedDoorMarkersUpdate = true;
            }
        }
        if (needRedraw)
            redraw();
    }

    void LocalMapBase::updateDoorMarkers()
    {
        // Interior markers cover the whole cell on their first deferred update.
        // Panning, zooming and loading another map tile must keep those widgets:
        // appending duplicates leaks icons above the fog, while hiding/recycling
        // a pressed marker would release its mouse capture during a drag.
        if (!mActiveCell->isExterior() && mInteriorDoorMarkersReady)
            return;

        std::vector<MWBase::World::DoorMarker> doors;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        MWWorld::WorldModel* worldModel = MWBase::Environment::get().getWorldModel();

        if (!mActiveCell->isExterior())
        {
            MWWorld::CellStore& cell = worldModel->getInterior(mActiveCell->getNameId());
            world->getDoorMarkers(cell, doors);
        }
        else
        {
            for (MapEntry& entry : mMaps)
            {
                if (!entry.mMapWidget->getVisible() || widgetCropped(entry.mMapWidget, mLocalMap))
                    continue;
                if (mExteriorDoorsByCell.contains({ entry.mCellX, entry.mCellY }))
                    continue;
                ESM::ExteriorCellLocation id(entry.mCellX, entry.mCellY, ESM::Cell::sDefaultWorldspaceId);
                world->getDoorMarkers(worldModel->getExterior(id), doors);
            }
        }

        // Create a widget for each marker
        for (MWBase::World::DoorMarker& marker : doors)
        {
            std::vector<std::string> destNotes;
            CustomMarkerCollection::RangeType markers = mCustomMarkers.getMarkers(marker.dest);
            for (auto iter = markers.first; iter != markers.second; ++iter)
                destNotes.push_back(iter->second.mNote);

            MapImageMarker* markerWidget;
            const bool fresh = mDoorMarkersToRecycle.empty();
            if (fresh)
                markerWidget = createDoorMarker();
            else
            {
                markerWidget = mDoorMarkersToRecycle.back();
                mDoorMarkersToRecycle.pop_back();
            }
            auto* data = markerWidget->getUserData<MarkerUserData>();
            data->notes = std::move(destNotes);
            data->caption = marker.name;
            const std::string_view dest = marker.dest.is<ESM::StringRefId>() ? std::string_view(marker.dest.getRefIdString())
                                                                            : std::string_view(marker.name);
            const std::string_view door = marker.doorId.is<ESM::StringRefId>() ? std::string_view(marker.doorId.getRefIdString())
                                                                              : std::string_view();
            data->doorIcon = mIconSet.classifyDoor(dest, door, mActiveCell->isExterior() || mActiveCell->isQuasiExterior());
            getMarkerPosition(marker.x, marker.y, *data);
            styleDoorMarker(markerWidget);
            if (fresh) doorMarkerCreated(markerWidget);
            markerWidget->setVisible(true);

            currentDoorMarkersWidgets().push_back(markerWidget);
            if (mActiveCell->isExterior())
                mExteriorDoorsByCell[{ data->cellX, data->cellY }].push_back(markerWidget);
        }

        for (auto* widget : currentDoorMarkersWidgets())
            updateMarkerCoordinates(widget, doorMarkerSize(*widget->getUserData<MarkerUserData>()));

        if (!mActiveCell->isExterior())
            mInteriorDoorMarkersReady = true;

        // ImageBox texture changes can append render items after the fog. Apply
        // widget depths now, before a frame can expose an unexplored door.
        if (!doors.empty())
            redraw();
    }

    void LocalMapBase::updateMagicMarkers()
    {
        // clear all previous markers
        for (MyGUI::Widget* widget : mMagicMarkerWidgets)
            MyGUI::Gui::getInstance().destroyWidget(widget);
        mMagicMarkerWidgets.clear();

        addDetectionMarkers(MWBase::World::Detect_Creature);
        addDetectionMarkers(MWBase::World::Detect_Key);
        addDetectionMarkers(MWBase::World::Detect_Enchantment);

        // Add marker for the spot marked with Mark magic effect
        MWWorld::CellStore* markedCell = nullptr;
        ESM::Position markedPosition;
        MWBase::Environment::get().getWorld()->getPlayer().getMarkedPosition(markedCell, markedPosition);
        if (markedCell && markedCell->getCell()->getWorldSpace() == mActiveCell->getWorldSpace())
        {
            MarkerUserData markerPos(mLocalMapRender);
            MyGUI::ImageBox* markerWidget = mLocalMap->createWidget<MyGUI::ImageBox>("ImageBox",
                getMarkerCoordinates(markedPosition.pos[0], markedPosition.pos[1], markerPos, 8),
                MyGUI::Align::Default);
            markerWidget->setDepth(Local_MarkerAboveFogLayer);
            markerWidget->setImageTexture("textures\\menu_map_smark.dds");
            markerWidget->setNeedMouseFocus(false);
            markerWidget->setUserData(markerPos);
            mMagicMarkerWidgets.push_back(markerWidget);
        }

        redraw();
    }

    void LocalMapBase::updateLocalMap()
    {
        auto mapWidgetSize = getWidgetSize();
        setCanvasSize(mLocalMap, mGrid, static_cast<int>(getWidgetSize()));

        const auto size
            = MyGUI::IntSize(static_cast<int>(std::ceil(mapWidgetSize)), static_cast<int>(std::ceil(mapWidgetSize)));
        for (auto& entry : mMaps)
        {
            if (!entry.mMapWidget->getVisible())
                continue;
            const auto position = getPosition(entry.mCellX, entry.mCellY, 0, 0);
            entry.mMapWidget->setCoord({ position, size });
            entry.mFogWidget->setCoord({ position, size });
        }

        MarkerUserData markerPos(mLocalMapRender);
        for (auto* widget : currentDoorMarkersWidgets())
            updateMarkerCoordinates(widget, doorMarkerSize(*widget->getUserData<MarkerUserData>()));

        for (MyGUI::Widget* widget : mCustomMarkerWidgets)
        {
            const auto& marker = *widget->getUserData<ESM::CustomMarker>();
            widget->setCoord(getMarkerCoordinates(marker.mWorldX, marker.mWorldY, markerPos, 16));
        }

        for (MyGUI::Widget* widget : mMagicMarkerWidgets)
            updateMarkerCoordinates(widget, 8);
    }

    // ------------------------------------------------------------------------------------------
    MapWindow::MapWindow(CustomMarkerCollection& customMarkers, DragAndDrop* drag, MWRender::LocalMap* localMapRender,
        const std::shared_ptr<SceneUtil::WorkQueue>& workQueue)
#ifdef USE_OPENXR
        : WindowPinnableBase("openmw_map_window_vr.layout")
#else
        : WindowPinnableBase("openmw_map_window.layout")
#endif
        , LocalMapBase(customMarkers, localMapRender, true)
        , NoDrop(drag, mMainWidget)
        , mGlobalMap(nullptr)
        , mGlobalMapImage(nullptr)
        , mGlobalMapOverlay(nullptr)
        , mEventBoxGlobal(nullptr)
        , mEventBoxLocal(nullptr)
        , mGlobalMapRender(std::make_unique<MWRender::GlobalMap>(localMapRender->getRoot(), workQueue))
        , mEditNoteDialog()
    {
        [[maybe_unused]] static const bool registered = [] {
            MyGUI::FactoryManager::getInstance().registerFactory<MarkerWidget>("Widget");
            MyGUI::FactoryManager::getInstance().registerFactory<MapImageMarker>("Widget");
            return true;
        }();

        const auto* vfs = MWBase::Environment::get().getResourceSystem()->getVFS();
        for (std::size_t i = 0; i < MapMarkers::categoryCount; ++i)
            mLocationIconTextures[i] = vfs->exists(
                VFS::Path::Normalized(MapMarkers::definition(static_cast<MapMarkers::Category>(i)).texturePath));

        mEditNoteDialog.setVisible(false);
        mEditNoteDialog.eventOkClicked += MyGUI::newDelegate(this, &MapWindow::onNoteEditOk);
        mEditNoteDialog.eventDeleteClicked += MyGUI::newDelegate(this, &MapWindow::onNoteEditDelete);

        setCoord(500, 0, 320, 300);

        getWidget(mLocalMap, "LocalMap");
        getWidget(mGlobalMap, "GlobalMap");
        getWidget(mGlobalMapImage, "GlobalMapImage");
        getWidget(mGlobalMapOverlay, "GlobalMapOverlay");
        getWidget(mPlayerArrowLocal, "CompassLocal");
        getWidget(mPlayerArrowGlobal, "CompassGlobal");

        mPlayerArrowGlobal->setDepth(Global_CompassLayer);
        mPlayerArrowGlobal->setNeedMouseFocus(false);
        mGlobalMapImage->setDepth(Global_MapLayer);
        mGlobalMapOverlay->setDepth(Global_ExploreOverlayLayer);

        mLastScrollWindowCoordinates = mLocalMap->getCoord();
        mLocalMap->eventChangeCoord += MyGUI::newDelegate(this, &MapWindow::onChangeScrollWindowCoord);

        mGlobalMap->setVisible(false);

        getWidget(mButton, "WorldButton");
        mButton->eventMouseButtonClick += MyGUI::newDelegate(this, &MapWindow::onWorldButtonClicked);

        const bool global = Settings::map().mGlobal;

        mButton->setCaptionWithReplacing(global ? "#{sLocal}" : "#{sWorld}");

        getWidget(mEventBoxGlobal, "EventBoxGlobal");
        mEventBoxGlobal->eventMouseDrag += MyGUI::newDelegate(this, &MapWindow::onMouseDrag);
        mEventBoxGlobal->eventMouseButtonPressed += MyGUI::newDelegate(this, &MapWindow::onDragStart);

        const bool allowZooming = Settings::map().mAllowZooming;

        if (allowZooming)
            mEventBoxGlobal->eventMouseWheel += MyGUI::newDelegate(this, &MapWindow::onMapZoomed);
        mEventBoxGlobal->setDepth(Global_ExploreOverlayLayer);

        getWidget(mEventBoxLocal, "EventBoxLocal");
        mEventBoxLocal->eventMouseDrag += MyGUI::newDelegate(this, &MapWindow::onMouseDrag);
        mEventBoxLocal->eventMouseButtonPressed += MyGUI::newDelegate(this, &MapWindow::onDragStart);
        mEventBoxLocal->eventMouseButtonDoubleClick += MyGUI::newDelegate(this, &MapWindow::onMapDoubleClicked);
        if (allowZooming)
            mEventBoxLocal->eventMouseWheel += MyGUI::newDelegate(this, &MapWindow::onMapZoomed);

        LocalMapBase::init(mLocalMap, mPlayerArrowLocal, getLocalViewingDistance());

        mGlobalMap->setVisible(global);
        mLocalMap->setVisible(!global);

        if (Settings::gui().mControllerMenus)
        {
            mControllerButtons.mB = "#{Interface:Back}";
            mControllerButtons.mX = global ? "#{Interface:Local}" : "#{Interface:World}";
            mControllerButtons.mY = "#{Interface:Center}";
            if (!Settings::map().mAllowZooming)
                mControllerButtons.mDpad = "#{Interface:Move}";
        }
    }

    void MapWindow::onNoteEditOk()
    {
        if (mEditNoteDialog.getDeleteButtonShown())
            mCustomMarkers.updateMarker(mEditingMarker, mEditNoteDialog.getText());
        else
        {
            mEditingMarker.mNote = mEditNoteDialog.getText();
            mCustomMarkers.addMarker(mEditingMarker);
        }

        mEditNoteDialog.setVisible(false);
    }

    void MapWindow::onNoteEditDelete()
    {
        ConfirmationDialog* confirmation = MWBase::Environment::get().getWindowManager()->getConfirmationDialog();
        confirmation->askForConfirmation("#{sDeleteNote}");
        confirmation->eventCancelClicked.clear();
        confirmation->eventOkClicked.clear();
        confirmation->eventOkClicked += MyGUI::newDelegate(this, &MapWindow::onNoteEditDeleteConfirm);
    }

    void MapWindow::onNoteEditDeleteConfirm()
    {
        mCustomMarkers.deleteMarker(mEditingMarker);

        mEditNoteDialog.setVisible(false);
    }

    void MapWindow::onCustomMarkerDoubleClicked(MyGUI::Widget* sender)
    {
        mEditingMarker = *sender->getUserData<ESM::CustomMarker>();
        mEditNoteDialog.setText(mEditingMarker.mNote);
        mEditNoteDialog.showDeleteButton(true);
        mEditNoteDialog.setVisible(true);
    }

    void MapWindow::onMapDoubleClicked(MyGUI::Widget* /*sender*/)
    {
        MyGUI::IntPoint clickedPos = MyGUI::InputManager::getInstance().getMousePosition();

        MyGUI::IntPoint widgetPos = clickedPos - mEventBoxLocal->getAbsolutePosition();
        auto mapWidgetSize = getWidgetSize();
        int x = int(widgetPos.left / float(mapWidgetSize)) + mGrid.left;
        int y = mGrid.bottom - int(widgetPos.top / float(mapWidgetSize));
        float nX = widgetPos.left / float(mapWidgetSize) - int(widgetPos.left / float(mapWidgetSize));
        float nY = widgetPos.top / float(mapWidgetSize) - int(widgetPos.top / float(mapWidgetSize));

        osg::Vec2f worldPos;
        if (!mActiveCell->isExterior())
        {
            worldPos = mLocalMapRender->interiorMapToWorldPosition(nX, nY, x, y);
        }
        else
        {
            worldPos.x() = (x + nX) * cellSize;
            worldPos.y() = (y + (1.0f - nY)) * cellSize;
        }

        mEditingMarker.mWorldX = worldPos.x();
        mEditingMarker.mWorldY = worldPos.y();
        ESM::RefId clickedId = getCellIdInWorldSpace(*mActiveCell, x, y);

        mEditingMarker.mCell = clickedId;

        mEditNoteDialog.setVisible(true);
        mEditNoteDialog.showDeleteButton(false);
        mEditNoteDialog.setText({});
    }

    void MapWindow::onMapZoomed(MyGUI::Widget* /*sender*/, int rel)
    {
        const int localWidgetSize = Settings::map().mLocalMapWidgetSize;
        const bool zoomOut = rel < 0;
        const bool zoomIn = !zoomOut;
        const float speedDiff = zoomOut ? 1.f / speed : speed;

        const float currentMinLocalMapZoom
            = std::max({ (float(Settings::map().mGlobalMapCellSize) * 4.f) / float(localWidgetSize),
                float(mLocalMap->getWidth()) / (localWidgetSize * (mGrid.width() + 1)),
                float(mLocalMap->getHeight()) / (localWidgetSize * (mGrid.height() + 1)) });

        if (Settings::map().mGlobal)
        {
            const float currentGlobalZoom = mGlobalMapZoom;
            const float currentMinGlobalMapZoom
                = std::min(float(mGlobalMap->getWidth()) / float(mGlobalMapRender->getWidth()),
                    float(mGlobalMap->getHeight()) / float(mGlobalMapRender->getHeight()));

            mGlobalMapZoom *= speedDiff;

            if (zoomIn && mGlobalMapZoom > 4.f)
            {
                mGlobalMapZoom = currentGlobalZoom;
                return;
            }

            if (zoomOut && mGlobalMapZoom < currentMinGlobalMapZoom)
            {
                mGlobalMapZoom = currentGlobalZoom;
                return;
            }
        }
        else
        {
            auto const currentLocalZoom = mLocalMapZoom;
            mLocalMapZoom *= speedDiff;

            if (zoomIn && mLocalMapZoom > 4.0f)
            {
                mLocalMapZoom = currentLocalZoom;
                return;
            }

            if (zoomOut && mLocalMapZoom < currentMinLocalMapZoom)
            {
                mLocalMapZoom = currentLocalZoom;
                return;
            }

            if (zoomOut)
                mNeedDoorMarkersUpdate = true;
        }
        zoomOnCursor(speedDiff);
    }

    void MapWindow::zoomOnCursor(float speedDiff)
    {
        auto map = Settings::map().mGlobal ? mGlobalMap : mLocalMap;
        auto cursor = MyGUI::InputManager::getInstance().getMousePosition() - map->getAbsolutePosition();
        auto centerView = map->getViewOffset() - cursor;

        Settings::map().mGlobal ? updateGlobalMap() : updateLocalMap();

        map->setViewOffset(MyGUI::IntPoint(static_cast<int>(std::round(centerView.left * speedDiff) + cursor.left),
            static_cast<int>(std::round(centerView.top * speedDiff) + cursor.top)));
        if (Settings::map().mGlobal)
            refreshEntranceWidgets();
    }

    void MapWindow::updateGlobalMap()
    {
        resizeGlobalMap();

        float x = mCurPos.x(), y = mCurPos.y();
        if (!mActiveCell->isExterior())
        {
            auto pos = MWBase::Environment::get().getWorld()->getPlayer().getLastKnownExteriorPosition();
            x = pos.x();
            y = pos.y();
        }
        setGlobalMapPlayerPosition(x, y);

        for (auto& [marker, col] : mGlobalMapMarkers)
        {
            marker.widget->setCoord(createMarkerCoords(marker, col.size()));
            marker.widget->setVisible(marker.widget->getHeight() >= 6);
        }
    }

    void MapWindow::onChangeScrollWindowCoord(MyGUI::Widget* sender)
    {
        MyGUI::IntCoord currentCoordinates = sender->getCoord();

        MyGUI::IntPoint currentViewPortCenter
            = MyGUI::IntPoint(currentCoordinates.width / 2, currentCoordinates.height / 2);
        MyGUI::IntPoint lastViewPortCenter
            = MyGUI::IntPoint(mLastScrollWindowCoordinates.width / 2, mLastScrollWindowCoordinates.height / 2);
        MyGUI::IntPoint viewPortCenterDiff = currentViewPortCenter - lastViewPortCenter;

        mLocalMap->setViewOffset(mLocalMap->getViewOffset() + viewPortCenterDiff);
        mGlobalMap->setViewOffset(mGlobalMap->getViewOffset() + viewPortCenterDiff);

        mLastScrollWindowCoordinates = currentCoordinates;
        refreshEntranceWidgets();
    }

    void MapWindow::setVisible(bool visible)
    {
        WindowBase::setVisible(visible);
        if (!isVisible())
            clearEntranceWidgets();
        MWGui::GuiMode mode = MWBase::Environment::get().getWindowManager()->getMode();
        mButton->setVisible(visible && mode != MWGui::GM_None);

        if (Settings::gui().mControllerMenus && mode == MWGui::GM_None && pinned() && visible)
        {
            // Restore the window to pinned size.
            MyGUI::Window* window = mMainWidget->castType<MyGUI::Window>();
            MyGUI::IntSize viewSize = MyGUI::RenderManager::getInstance().getViewSize();
            const int x = static_cast<int>(Settings::windows().mMapX * viewSize.width);
            const int y = static_cast<int>(Settings::windows().mMapY * viewSize.height);
            const int w = static_cast<int>(Settings::windows().mMapW * viewSize.width);
            const int h = static_cast<int>(Settings::windows().mMapH * viewSize.height);
            window->setCoord(x, y, w, h);
        }
    }

    void MapWindow::renderGlobalMap()
    {
        mGlobalMapRender->render();
        resizeGlobalMap();
    }

    MapWindow::~MapWindow() = default;

    void MapWindow::setCellName(const std::string& cellName, const ESM::RefId& interiorCellId)
    {
        mCellName = cellName;
        // Exterior transitions announce the new title before changing the
        // player's cell pointer; use the announced cell's identity directly.
        mCellNameId = interiorCellId;
        refreshDungeonTitle(true);
    }

    void MapWindow::notifyCellChanged(const MWWorld::CellStore& cell, bool teleported)
    {
        if (mSmartMapCell == &cell)
            return;
        mSmartMapCell = &cell;
        mSmartMapTeleported = teleported;
        mSmartMapUpdate.queue();
        refreshSmartMapLocationName();
        refreshDungeonTitle(true);
    }

    void MapWindow::refreshSmartMapLocationName()
    {
        mSmartMapLocationName.clear();
        mSmartMapInteriorSuffix = false;
        if (!mSmartMapCell)
            return;
        const MWWorld::Cell& cell = *mSmartMapCell->getCell();
        if (cell.isExterior())
            mSmartMapExteriorName = readableLocationName(mCellName, cell.getRegion());
        else if (mSmartMapExteriorName.empty() && !cell.isEsm4())
        {
            // An interior save has no earlier cell event in this session.
            // Read only exterior metadata at the player's saved world position;
            // never load a cell's references just to format the map title.
            const osg::Vec3f pos = MWBase::Environment::get().getWorld()->getPlayer().getLastKnownExteriorPosition();
            if (validLocationPosition(pos.x(), pos.y()))
            {
                const auto [x, y] = locationBucket(pos.x(), pos.y());
                const auto* exterior = MWBase::Environment::get().getESMStore()->get<ESM::Cell>().search(x, y);
                if (exterior)
                    mSmartMapExteriorName = readableLocationName(exterior->mName, exterior->mRegion);
            }
        }
        if (SmartMap::isInternalLocationName(mCellName) && !mSmartMapExteriorName.empty())
        {
            mSmartMapLocationName = mSmartMapExteriorName;
            mSmartMapInteriorSuffix = !cell.isExterior() && !cell.isQuasiExterior();
        }
    }

    void MapWindow::refreshSmartMapSettings()
    {
        refreshDungeonTitle(true);
        if (mSmartMapCell)
        {
            // An explicit Options change should apply where the player is now.
            // It is not a fast-travel cell crossing.
            mSmartMapTeleported = true;
            mSmartMapUpdate.queue();
        }
    }

    void MapWindow::updateSmartMap()
    {
        if (!mSmartMapUpdate.nextFrame())
            return;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Ptr player = world->getPlayerPtr();
        if (!mSmartMapCell || player.isEmpty() || !player.isInCell() || player.getCell() != mSmartMapCell)
            return;

        const auto& settings = Settings::map();
        const SmartMap::Options options{ settings.mSmartMap, settings.mSmartMapInteriors, settings.mSmartMapExteriors,
            settings.mSmartMapDoorThreshold, settings.mSmartMapHostiles };
        const MWWorld::Cell& cell = *mSmartMapCell->getCell();
        const float speedSquared = options.mEnabled && options.mExteriors && cell.isExterior() && !mSmartMapTeleported
            ? world->getActorVelocity(player).length2()
            : 0.f;
        const SmartMap::Entry entry{ cell.isExterior(), mSmartMapTeleported, speedSquared, cell.noSleep() };
        const SmartMap::View view = SmartMap::chooseView(options, entry,
            [&](int threshold) {
                int doors = 0;
                const auto visit = [&](const MWWorld::ConstPtr& ptr) {
                    if (ptr.getRefData().isEnabled() && !ptr.getBase()->isDeleted() && ptr.getCellRef().getTeleport())
                        ++doors;
                    return doors < threshold;
                };
                // The live const lists include moved references, do not mark
                // cells changed, and stop as soon as enough doors are found.
                mSmartMapCell->forEachTypeConst<ESM::Door>(visit);
                if (doors < threshold)
                    mSmartMapCell->forEachTypeConst<ESM4::Door>(visit);
                return doors;
            },
            [&] {
                const osg::Vec3f position = player.getRefData().getPosition().asVec3();
                const int distance = settings.mSmartMapHostileDistance;
                std::vector<MWWorld::Ptr> actors;
                MWBase::Environment::get().getMechanicsManager()->getActorsInRange(position, distance, actors);
                for (const auto& actor : actors)
                {
                    if (actor == player || !actor.isInCell() || !actor.getRefData().isEnabled()
                        || actor.getBase()->isDeleted() || !actor.getCell()->isExterior()
                        || actor.getCell()->getCell()->getWorldSpace() != cell.getWorldSpace())
                        continue;
                    const auto& stats = actor.getClass().getCreatureStats(actor);
                    if (!stats.isDead()
                        && SmartMap::withinHostileThreshold(stats.getAiSetting(MWMechanics::AiSetting::Fight).getModified(),
                            settings.mSmartMapFightThreshold,
                            (actor.getRefData().getPosition().asVec3() - position).length2(), distance))
                        return true;
                }
                return false;
            });
        if (view != SmartMap::View::Unchanged)
            setGlobalMapVisible(view == SmartMap::View::World);
    }

    void MapWindow::refreshDungeonTitle(bool force)
    {
        if (mCellName.empty())
            return;
        const MWBase::MechanicsManager* mechanics = MWBase::Environment::get().getMechanicsManager();
        const bool enabled = Settings::gui().mClearedDungeonMapTitle;
        const std::uint64_t revision = mechanics->getDungeonStatusRevision();
        if (!force && enabled == mDungeonTitleEnabled && revision == mDungeonStatusRevision)
            return;
        mDungeonTitleEnabled = enabled;
        mDungeonStatusRevision = revision;
        const bool readableName
            = Settings::map().mSmartMap && Settings::map().mSmartMapLocationNames && !mSmartMapLocationName.empty();
        std::string title = "#{sCell=" + (readableName ? mSmartMapLocationName : mCellName) + "}";
        if (readableName && mSmartMapInteriorSuffix)
            title += " #{OMWEngine:SmartMapInteriorSuffix}";
        if (enabled && !mCellNameId.empty() && mechanics->isDungeonCleared(mCellNameId))
            title += " #{OMWEngine:ClearedDungeonSuffix}";
        setTitle(title);
    }

    MyGUI::IntCoord MapWindow::createMarkerCoords(const MapMarkerType& marker, size_t aggregatedWeight) const
    {
        float worldX, worldY;
        worldPosToGlobalMapImageSpace(
            marker.entrance ? marker.position.x() : (marker.position.x() + 0.5f) * Constants::CellSizeInUnits,
            marker.entrance ? marker.position.y() : (marker.position.y() + 0.5f) * Constants::CellSizeInUnits, worldX,
            worldY);

        const float markerSize = getMarkerSize(marker, aggregatedWeight);
        const float halfMarkerSize = markerSize / 2.0f;
        return MyGUI::IntCoord(static_cast<int>(worldX - halfMarkerSize), static_cast<int>(worldY - halfMarkerSize),
            static_cast<int>(markerSize), static_cast<int>(markerSize));
    }

    MapWindow::MapMarkerType MapWindow::createMarker(const std::string& name, const osg::Vec2f& position,
        size_t aggregatedWeight, MapMarkers::Category category, CellId sourceCell, bool entrance)
    {
        MapMarkerType marker{ position, nullptr, name, category, sourceCell, entrance };
        auto* markerWidget = mGlobalMap->createWidget<MapImageMarker>(
            "ImageBox", createMarkerCoords(marker, aggregatedWeight), MyGUI::Align::Default);
        marker.widget = markerWidget;
        markerWidget->setUserString("ToolTipLayout", "TextToolTipOneLine");
        markerWidget->setNeedMouseFocus(true);
        markerWidget->setDepth(Global_MarkerLayer);
        markerWidget->eventMouseDrag += MyGUI::newDelegate(this, &MapWindow::onMouseDrag);
        if (Settings::map().mAllowZooming)
            markerWidget->eventMouseWheel += MyGUI::newDelegate(this, &MapWindow::onMapZoomed);
        markerWidget->eventMouseButtonPressed += MyGUI::newDelegate(this, &MapWindow::onDragStart);

        styleMarker(marker, aggregatedWeight);
        return marker;
    }

    bool MapWindow::usesLocationIcon(const MapMarkerType& marker) const
    {
        return Settings::map().mLocationIcons && MapMarkers::isValid(marker.category)
            && (Settings::map().mLocationIconCategories.get() & MapMarkers::bit(marker.category)) != 0
            && (!mIconSet.world(marker.category).vanilla.empty() || mLocationIconTextures[static_cast<std::size_t>(marker.category)]);
    }

    void MapWindow::styleMarker(const MapMarkerType& marker, size_t aggregatedWeight)
    {
        auto* widget = marker.widget->castType<MapImageMarker>();
        const bool icon = usesLocationIcon(marker);
        const auto& definition = MapMarkers::definition(marker.category);
        const auto& texture = mIconSet.world(marker.category);
        const bool skinned = icon && !texture.vanilla.empty();
        const bool typed = Settings::map().mLocationIconColours == 2;
        if (skinned)
            widget->setMarkerImage(texture.select(typed), 32);
        else if (icon)
            widget->setMarkerImage(std::string(definition.texturePath), 64);
        else
            widget->setMarkerImage("textures/door_icon.dds", 8);
        auto& language = MyGUI::LanguageManager::getInstance();
        MyGUI::Colour normal = MyGUI::Colour::parse(language.replaceTags("#{fontcolour=normal}"));
        MyGUI::Colour hover = MyGUI::Colour::parse(language.replaceTags("#{fontcolour=normal_over}"));
        if (skinned)
        {
            normal = MyGUI::Colour::White;
            hover = MyGUI::Colour(0.85f, 0.85f, 0.85f);
        }
        else if (icon && typed)
        {
            normal = MyGUI::Colour(definition.color[0], definition.color[1], definition.color[2]);
            hover = MyGUI::Colour::White;
        }
        widget->setMarkerColours(normal, hover);
        std::string caption = "#{sCell=" + marker.name + "}";
        if (icon && Settings::map().mLocationIconTooltips)
            caption += " (" + std::string(definition.label) + ")";
        widget->setUserString("Caption_TextOneLine", caption);
        setGlobalMapMarkerTooltip(widget, marker.sourceCell.first, marker.sourceCell.second);
        widget->setCoord(createMarkerCoords(marker, aggregatedWeight));
        widget->setVisible(widget->getHeight() >= 6);
    }

    void MapWindow::refreshLocationIcons()
    {
        refreshDoorIcons();
        mLocationIconsDirty = true;
        mEntranceWidgetsDirty = true;
        if (isVisible())
        {
            updateLocationIconStyles();
            refreshEntranceWidgets();
        }
    }

    void MapWindow::updateLocationIconStyles()
    {
        if (!mLocationIconsDirty)
            return;
        for (const auto& [marker, group] : mGlobalMapMarkers)
            styleMarker(marker, group.size());
        mLocationIconsDirty = false;
    }

    void MapWindow::addVisitedLocation(const std::string& name, int x, int y)
    {
        const CellId cell{ x, y };
        if (!mMarkers.insert(cell).second)
            return;
        const ESM::Cell* metadata = MWBase::Environment::get().getESMStore()->get<ESM::Cell>().search(x, y);
        VisitedLocation location{ cell, name, MapMarkers::classify(metadata ? metadata->mName : name, name, {}, true) };
        if (mRestoringWorldMap)
            mRestoringLocations.push_back(std::move(location));
        else
            createVisitedWidgets(location);
    }

    void MapWindow::createVisitedWidgets(const VisitedLocation& location)
    {
        const auto& [cell, name, category] = location;
        const osg::Vec2f pos(static_cast<float>(cell.first), static_cast<float>(cell.second));
        const auto individual = createMarker(name, pos, 0, category, cell);
        mGlobalMapMarkers.emplace(individual, std::vector<MapMarkerType>());

        const std::string groupName = name.substr(0, name.find(','));
        auto& group = mGlobalMapMarkersByName[groupName];
        group.sum += pos;
        if (!group.marker.widget)
        {
            group.marker = createMarker(groupName, pos, 1, MapMarkers::classify(groupName, {}, {}, true), cell);
            mGlobalMapMarkers.emplace(group.marker, std::vector<MapMarkerType>{ individual });
        }
        else
        {
            auto it = mGlobalMapMarkers.find(group.marker);
            const auto& marker = it->first;
            auto& members = it->second;
            members.push_back(individual);
            marker.position = group.sum / static_cast<float>(members.size());
            marker.sourceCell = { static_cast<int>(marker.position.x()), static_cast<int>(marker.position.y()) };
            marker.widget->setCoord(createMarkerCoords(marker, members.size()));
            marker.widget->setVisible(marker.widget->getHeight() >= 6);
        }
    }

    void MapWindow::advanceSaveMapRestore(bool finish)
    {
        mGlobalMapRender->update();
        if (!mRestoringWorldMap)
            return;
        using Clock = std::chrono::steady_clock;
        if (mNextRestoringLocation < mRestoringLocations.size())
        {
            const auto start = Clock::now();
            std::size_t count = 0;
            do
            {
                createVisitedWidgets(mRestoringLocations[mNextRestoringLocation]);
                ++mNextRestoringLocation;
                ++count;
            } while (mNextRestoringLocation < mRestoringLocations.size()
                && (finish || (count < 32 && Clock::now() - start < std::chrono::milliseconds(1))));
            mRestoreMarkerMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            ++mRestoreMarkerBatches;
        }
        if (finish)
        {
            mGlobalMapRender->finishRestore();
            Log(Debug::Info) << "Save load world map markers: widgetsForLocations=" << mRestoringLocations.size()
                             << " batches=" << mRestoreMarkerBatches << " widgetMs=" << mRestoreMarkerMs;
            mRestoringLocations.clear();
            mNextRestoringLocation = 0;
            mRestoreMarkerMs = 0;
            mRestoreMarkerBatches = 0;
            mRestoringWorldMap = false;
            if (isVisible())
                ensureGlobalMapLoaded();
        }
    }

    void MapWindow::insertEntrance(LocationEntrance entrance)
    {
        const auto& saved = entrance.saved;
        const ESM::RefId destination = saved.mDestination;
        mEntrancesBySource[{ saved.mSourceX, saved.mSourceY }].insert(destination);
        const auto [x, y] = locationBucket(saved.mWorldX, saved.mWorldY);
        mEntranceSpatialIndex.insert(x, y, destination);
        mDiscoveredEntrances.emplace(destination, std::move(entrance));
        mEntranceWidgetsDirty = true;
    }

    void MapWindow::eraseEntrance(const ESM::RefId& destination)
    {
        const auto found = mDiscoveredEntrances.find(destination);
        if (found == mDiscoveredEntrances.end())
            return;
        const auto& saved = found->second.saved;
        const CellId source{ saved.mSourceX, saved.mSourceY };
        auto sourceIt = mEntrancesBySource.find(source);
        if (sourceIt != mEntrancesBySource.end())
        {
            sourceIt->second.erase(destination);
            if (sourceIt->second.empty())
                mEntrancesBySource.erase(sourceIt);
        }
        const auto [x, y] = locationBucket(saved.mWorldX, saved.mWorldY);
        mEntranceSpatialIndex.erase(x, y, destination);
        const auto widget = mEntranceWidgets.find(destination);
        if (widget != mEntranceWidgets.end())
        {
            MyGUI::Gui::getInstance().destroyWidget(widget->second.widget);
            mEntranceWidgets.erase(widget);
        }
        mDiscoveredEntrances.erase(found);
        mEntranceWidgetsDirty = true;
    }

    void MapWindow::discoverLocationEntrances(const MWWorld::CellStore& cell)
    {
        if (!Settings::map().mLocationIcons || !Settings::map().mLocationEntranceIcons
            || cell.getState() != MWWorld::CellStore::State_Loaded || !cell.isExterior()
            || cell.getCell()->getWorldSpace() != ESM::Cell::sDefaultWorldspaceId)
            return;

        const CellId source{ cell.getCell()->getGridX(), cell.getCell()->getGridY() };
        const auto& store = *MWBase::Environment::get().getESMStore();
        std::map<ESM::RefId, LocationEntrance> candidates;
        cell.forEachTypeConst<ESM::Door>([&](const MWWorld::ConstPtr& ptr) {
            if (!ptr.getRefData().isEnabled() || ptr.getBase()->isDeleted() || !ptr.getCellRef().getTeleport())
                return true;
            const ESM::RefId destination = ptr.getCellRef().getDestCell();
            if (destination.empty() || candidates.contains(destination))
                return true;

            // Store::search reads cell metadata only. Do not call WorldModel's
            // getCell/getInterior here: their default is to load references.
            const ESM::Cell* interior = store.get<ESM::Cell>().search(destination);
            if (!interior || interior->isExterior())
                return true;
            const auto* door = ptr.get<ESM::Door>()->mBase;
            const auto category = MapMarkers::classify(interior->mName, interior->mName, door->mModel.getOriginal());
            if (!MapMarkers::meaningfulEntrance(category))
                return true;
            const auto& pos = ptr.getRefData().getPosition();
            if (!validLocationPosition(pos.pos[0], pos.pos[1]))
                return true;

            ESM::LocationMarker saved;
            saved.mDestination = destination;
            saved.mDoor = door->mId;
            saved.mSourceX = source.first;
            saved.mSourceY = source.second;
            saved.mWorldX = pos.pos[0];
            saved.mWorldY = pos.pos[1];
            candidates.emplace(destination, LocationEntrance{ saved, interior->mName, category });
            return true;
        });

        std::set<ESM::RefId> previous;
        if (const auto it = mEntrancesBySource.find(source); it != mEntrancesBySource.end())
            previous = it->second;
        for (auto& [destination, candidate] : candidates)
        {
            previous.erase(destination);
            const auto existing = mDiscoveredEntrances.find(destination);
            if (existing != mDiscoveredEntrances.end())
            {
                const auto& old = existing->second;
                // Several doors may lead to one interior. Keep its first
                // discovered exterior entrance, not a moving centroid.
                if (CellId{ old.saved.mSourceX, old.saved.mSourceY } != source)
                    continue;
                if (old.saved.mDoor == candidate.saved.mDoor && old.saved.mWorldX == candidate.saved.mWorldX
                    && old.saved.mWorldY == candidate.saved.mWorldY && old.category == candidate.category
                    && old.name == candidate.name)
                    continue;
                eraseEntrance(destination);
            }
            insertEntrance(std::move(candidate));
        }
        // Re-entering a source cell validates its references, including doors
        // deleted, disabled, moved or redirected since the previous discovery.
        for (const auto& destination : previous)
            eraseEntrance(destination);
        refreshEntranceWidgets();
    }

    void MapWindow::clearEntranceWidgets()
    {
        for (const auto& [destination, marker] : mEntranceWidgets)
            MyGUI::Gui::getInstance().destroyWidget(marker.widget);
        mEntranceWidgets.clear();
        mEntranceWidgetsDirty = true;
    }

    void MapWindow::refreshEntranceWidgets()
    {
        if (!isVisible() || !mGlobalMap->getVisible() || !Settings::map().mLocationIcons
            || !Settings::map().mLocationEntranceIcons)
        {
            clearEntranceWidgets();
            return;
        }

        const auto offset = mGlobalMap->getViewOffset();
        const auto size = mGlobalMap->getSize();
        const MyGUI::IntCoord viewport(-offset.left, -offset.top, size.width, size.height);
        if (!mEntranceWidgetsDirty && mEntranceViewport == viewport && mEntranceZoom == mGlobalMapZoom)
            return;
        mEntranceViewport = viewport;
        mEntranceZoom = mGlobalMapZoom;

        const bool restyle = mEntranceWidgetsDirty;
        mEntranceWidgetsDirty = false;
        const float maximumSize = MapMarkers::locationIconExtent(std::max(12, Settings::map().mLocationIconSize.get()),
            mGlobalMapZoom, 0, true, Settings::map().mLocationIconMaximumSize.get());
        if (maximumSize < 6)
        {
            clearEntranceWidgets();
            mEntranceWidgetsDirty = false;
            return;
        }

        // Invert the renderer's linear map transform using two known points.
        // Query only occupied buckets intersecting the viewport, not all saved
        // discoveries or any world/reference data. Icons straddling an edge
        // remain included by the half-icon margin.
        float originX, originY, cellX, cellY;
        worldPosToGlobalMapImageSpace(0, 0, originX, originY);
        worldPosToGlobalMapImageSpace(cellSize, cellSize, cellX, cellY);
        const double stepX = cellX - originX;
        const double stepY = cellY - originY;
        if (stepX <= 0 || stepY >= 0 || !std::isfinite(stepX) || !std::isfinite(stepY))
            return;
        const double margin = maximumSize * 0.5;
        const double left = viewport.left - margin;
        const double right = static_cast<double>(viewport.left) + viewport.width + margin;
        const double top = viewport.top - margin;
        const double bottom = static_cast<double>(viewport.top) + viewport.height + margin;
        const auto bucketBound = [](double value) {
            return static_cast<int>(std::clamp(std::floor(value),
                static_cast<double>(std::numeric_limits<int>::min()),
                static_cast<double>(std::numeric_limits<int>::max())));
        };
        const int minX = bucketBound((left - originX) / stepX);
        const int maxX = bucketBound((right - originX) / stepX);
        const int minY = bucketBound((bottom - originY) / stepY);
        const int maxY = bucketBound((top - originY) / stepY);
        std::set<ESM::RefId> visible;
        mEntranceSpatialIndex.query(minX, minY, maxX, maxY, [&](const ESM::RefId& destination) {
            const auto& entrance = mDiscoveredEntrances.at(destination);
            float imageX, imageY;
            worldPosToGlobalMapImageSpace(entrance.saved.mWorldX, entrance.saved.mWorldY, imageX, imageY);
            if (imageX < left || imageX > right || imageY < top || imageY > bottom)
                return;
            const osg::Vec2f position(entrance.saved.mWorldX, entrance.saved.mWorldY);
            const CellId source{ entrance.saved.mSourceX, entrance.saved.mSourceY };
            const MapMarkerType candidate{ position, nullptr, entrance.name, entrance.category, source, true };
            if (getMarkerSize(candidate, 0) < 6)
                return;
            visible.insert(destination);
            const auto existing = mEntranceWidgets.find(destination);
            if (existing == mEntranceWidgets.end())
                mEntranceWidgets.emplace(destination,
                    createMarker(entrance.name, position, 0, entrance.category, source, true));
            else if (restyle)
                styleMarker(existing->second, 0);
            else
            {
                existing->second.widget->setCoord(createMarkerCoords(existing->second, 0));
                existing->second.widget->setVisible(true);
            }
        });
        for (auto it = mEntranceWidgets.begin(); it != mEntranceWidgets.end();)
        {
            if (visible.contains(it->first))
                ++it;
            else
            {
                MyGUI::Gui::getInstance().destroyWidget(it->second.widget);
                it = mEntranceWidgets.erase(it);
            }
        }
    }

    void MapWindow::cellExplored(int x, int y)
    {
        mGlobalMapRender->cleanupCameras();
        mGlobalMapRender->exploreCell(x, y, *mLocalMapRender);
    }

    void MapWindow::onFrame(float dt)
    {
        LocalMapBase::onFrame(dt);
        NoDrop::onFrame(dt);
        if (!mGlobalMapTexture && isVisible())
            ensureGlobalMapLoaded();
        // Only two scalar comparisons unless the saved status or setting
        // changed. Actor enumeration is driven by lifecycle events elsewhere.
        refreshDungeonTitle();
    }

    void MapWindow::setGlobalMapMarkerTooltip(MyGUI::Widget* markerWidget, int x, int y)
    {
        ESM::RefId cellRefId = ESM::RefId::esm3ExteriorCell(x, y);
        CustomMarkerCollection::RangeType markers = mCustomMarkers.getMarkers(cellRefId);
        std::vector<std::string> destNotes;
        for (CustomMarkerCollection::ContainerType::const_iterator it = markers.first; it != markers.second; ++it)
            destNotes.push_back(it->second.mNote);

        if (!destNotes.empty())
        {
            MarkerUserData data(nullptr);
            std::swap(data.notes, destNotes);
            data.caption = markerWidget->getUserString("Caption_TextOneLine");
            markerWidget->setUserData(data);
            markerWidget->setUserString("ToolTipType", "MapMarker");
        }
        else
        {
            markerWidget->setUserString("ToolTipType", "Layout");
        }
    }

    float MapWindow::getMarkerSize(const MapMarkerType& marker, size_t aggregatedWeight) const
    {
        return MapMarkers::locationIconExtent(usesLocationIcon(marker) ? Settings::map().mLocationIconSize.get() : 12.f,
            mGlobalMapZoom, aggregatedWeight, marker.entrance, Settings::map().mLocationIconMaximumSize.get());
    }

    void MapWindow::resizeGlobalMap()
    {
        int width = static_cast<int>(mGlobalMapRender->getWidth() * mGlobalMapZoom);
        int height = static_cast<int>(mGlobalMapRender->getHeight() * mGlobalMapZoom);
        mGlobalMap->setCanvasSize(width, height);
        mGlobalMapImage->setSize(width, height);
    }

    void MapWindow::worldPosToGlobalMapImageSpace(float x, float y, float& imageX, float& imageY) const
    {
        mGlobalMapRender->worldPosToImageSpace(x, y, imageX, imageY);
        imageX *= mGlobalMapZoom;
        imageY *= mGlobalMapZoom;
    }

    void MapWindow::updateCustomMarkers()
    {
        LocalMapBase::updateCustomMarkers();

        for (auto& [widgetPair, ignore] : mGlobalMapMarkers)
            setGlobalMapMarkerTooltip(widgetPair.widget, widgetPair.sourceCell.first, widgetPair.sourceCell.second);
        for (auto& [destination, marker] : mEntranceWidgets)
            setGlobalMapMarkerTooltip(marker.widget, marker.sourceCell.first, marker.sourceCell.second);
    }

    void MapWindow::onDragStart(MyGUI::Widget* /*sender*/, int left, int top, MyGUI::MouseButton id)
    {
        if (id != MyGUI::MouseButton::Left)
            return;
        mLastDragPos = MyGUI::IntPoint(left, top);
    }

    void MapWindow::onMouseDrag(MyGUI::Widget* /*sender*/, int left, int top, MyGUI::MouseButton id)
    {
        if (id != MyGUI::MouseButton::Left)
            return;

        MyGUI::IntPoint diff = MyGUI::IntPoint(left, top) - mLastDragPos;

        if (!Settings::map().mGlobal)
        {
            mNeedDoorMarkersUpdate = true;
            mLocalMap->setViewOffset(mLocalMap->getViewOffset() + diff);
        }
        else
        {
            mGlobalMap->setViewOffset(mGlobalMap->getViewOffset() + diff);
            refreshEntranceWidgets();
        }

        mLastDragPos = MyGUI::IntPoint(left, top);
    }

    void MapWindow::onWorldButtonClicked(MyGUI::Widget* /*sender*/)
    {
        // A click made during the deferred cell update wins until the next
        // cell change. Automation never continuously fights a manual choice.
        mSmartMapUpdate.cancel();
        setGlobalMapVisible(!Settings::map().mGlobal);
    }

    void MapWindow::setGlobalMapVisible(bool global)
    {
        if (global == Settings::map().mGlobal)
            return;
        Settings::map().mGlobal.set(global);

        mGlobalMap->setVisible(global);
        mLocalMap->setVisible(!global);
        updateLocationIconStyles();
        refreshEntranceWidgets();

        mButton->setCaptionWithReplacing(global ? "#{sLocal}" : "#{sWorld}");
        mControllerButtons.mX = global ? "#{Interface:Local}" : "#{Interface:World}";
        MWBase::Environment::get().getWindowManager()->updateControllerButtonsOverlay();
    }

    void MapWindow::onPinToggled()
    {
        Settings::windows().mMapPin.set(mPinned);

        MWBase::Environment::get().getWindowManager()->setMinimapVisibility(!mPinned);
    }

    void MapWindow::onTitleDoubleClicked()
    {
        if (Settings::gui().mControllerMenus)
            return;
        else if (MyGUI::InputManager::getInstance().isShiftPressed())
            MWBase::Environment::get().getWindowManager()->toggleMaximized(this);
        else if (!mPinned)
            MWBase::Environment::get().getWindowManager()->toggleVisible(GW_Map);
    }

    void MapWindow::onOpen()
    {
        refreshDungeonTitle();
        ensureGlobalMapLoaded();

        updateLocationIconStyles();
        refreshEntranceWidgets();
        globalMapUpdatePlayer();
    }

    void MapWindow::globalMapUpdatePlayer()
    {
        // For interiors, position is set by WindowManager via setGlobalMapPlayerPosition
        if (MWBase::Environment::get().getWorld()->isCellExterior())
        {
            osg::Vec3f pos = MWBase::Environment::get().getWorld()->getPlayerPtr().getRefData().getPosition().asVec3();
            setGlobalMapPlayerPosition(pos.x(), pos.y());
        }
    }

    void MapWindow::notifyPlayerUpdate()
    {
        globalMapUpdatePlayer();

        setGlobalMapPlayerDir(mLastDirectionX, mLastDirectionY);
    }

    void MapWindow::centerView()
    {
        LocalMapBase::centerView();
        // set the view offset so that player is in the center
        MyGUI::IntSize viewsize = mGlobalMap->getSize();
        MyGUI::IntPoint pos = mPlayerArrowGlobal->getPosition() + MyGUI::IntPoint{ 16, 16 };
        MyGUI::IntPoint viewoffs(
            static_cast<int>(viewsize.width * 0.5f - pos.left), static_cast<int>(viewsize.height * 0.5f - pos.top));
        mGlobalMap->setViewOffset(viewoffs);
        refreshEntranceWidgets();
    }

    void MapWindow::setGlobalMapPlayerPosition(float worldX, float worldY)
    {
        float x, y;
        worldPosToGlobalMapImageSpace(worldX, worldY, x, y);
        mPlayerArrowGlobal->setPosition(MyGUI::IntPoint(static_cast<int>(x - 16), static_cast<int>(y - 16)));
    }

    void MapWindow::setGlobalMapPlayerDir(const float x, const float y)
    {
        MyGUI::ISubWidget* main = mPlayerArrowGlobal->getSubWidgetMain();
        MyGUI::RotatingSkin* rotatingSubskin = main->castType<MyGUI::RotatingSkin>();
        rotatingSubskin->setCenter(MyGUI::IntPoint(16, 16));
        float angle = std::atan2(x, y);
        rotatingSubskin->setAngle(angle);
    }

    void MapWindow::ensureGlobalMapLoaded()
    {
        if (!mGlobalMapTexture && mGlobalMapRender->readyForDisplay())
        {
            // The generated unexplored map and explored map RTT images are Y-up so the UVs are inverted
            // The unexplored map isn't saved so we *could* consider generating it the "right" way
            // but mixing conventions for map images could make things confusing
            mGlobalMapTexture = mGlobalMapRender->makeBaseGuiTexture();
            mGlobalMapImage->setRenderItemTexture(mGlobalMapTexture.get());
            mGlobalMapImage->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 1.f, 1.f, 0.f));

            mGlobalMapOverlayTexture = mGlobalMapRender->makeOverlayGuiTexture();
            mGlobalMapOverlay->setRenderItemTexture(mGlobalMapOverlayTexture.get());
            mGlobalMapOverlay->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 1.f, 1.f, 0.f));

            // Redraw children in proper order
            mGlobalMap->getParent()->_updateChilds();
        }
    }

    void MapWindow::clear()
    {
        mSmartMapCell = nullptr;
        mSmartMapUpdate.cancel();
        mSmartMapTeleported = false;
        mSmartMapExteriorName.clear();
        mSmartMapLocationName.clear();
        mSmartMapInteriorSuffix = false;
        mCellName.clear();
        mCellNameId = ESM::RefId();
        mDungeonStatusRevision = 0;
        mDungeonTitleEnabled = false;
        clearEntranceWidgets();
        mDiscoveredEntrances.clear();
        mEntrancesBySource.clear();
        mEntranceSpatialIndex.clear();
        mLocationIconsDirty = true;
        mMarkers.clear();
        mRestoringLocations.clear();
        mNextRestoringLocation = 0;
        mRestoreMarkerMs = 0;
        mRestoreMarkerBatches = 0;
        mRestoringWorldMap = false;

        mGlobalMapRender->clear();
        mActiveCell = nullptr;

        for (auto& widgetPair : mGlobalMapMarkers)
            MyGUI::Gui::getInstance().destroyWidget(widgetPair.first.widget);
        mGlobalMapMarkers.clear();
        mGlobalMapMarkersByName.clear();
    }

    void MapWindow::write(ESM::ESMWriter& writer, Loading::Listener& progress)
    {
        ESM::GlobalMap map;
        mGlobalMapRender->write(map);

        map.mMarkers = mMarkers;

        writer.startRecord(ESM::REC_GMAP);
        map.save(writer);
        writer.endRecord(ESM::REC_GMAP);

        if (!mDiscoveredEntrances.empty())
        {
            ESM::LocationMarkers entrances;
            entrances.mMarkers.reserve(mDiscoveredEntrances.size());
            for (const auto& [destination, entrance] : mDiscoveredEntrances)
                entrances.mMarkers.push_back(entrance.saved);
            writer.startRecord(ESM::REC_LMRK);
            entrances.save(writer);
            writer.endRecord(ESM::REC_LMRK);
        }
    }

    size_t MapWindow::countSavedGameRecords() const
    {
        return 1 + (mDiscoveredEntrances.empty() ? 0 : 1);
    }

    void MapWindow::readRecord(ESM::ESMReader& reader, uint32_t type)
    {
        if (type == ESM::REC_GMAP)
        {
            using Clock = std::chrono::steady_clock;
            const auto recordStart = Clock::now();
            ESM::GlobalMap map;
            map.load(reader);
            const auto recordEnd = Clock::now();
            mGlobalMapRender->read(map);
            mRestoringWorldMap = true;
            const auto markersStart = Clock::now();
            const auto& cells = MWBase::Environment::get().getESMStore()->get<ESM::Cell>();
            for (const ESM::GlobalMap::CellId& cellId : map.mMarkers)
            {
                const ESM::Cell* cell = cells.search(cellId.first, cellId.second);
                if (cell && !cell->mName.empty() && mMarkers.insert(cellId).second)
                    mRestoringLocations.push_back({ cellId, cell->mName,
                        MapMarkers::classify(cell->mName, cell->mName, {}, true) });
            }
            Log(Debug::Info) << "Save load world map record: savedMarkers=" << map.mMarkers.size()
                             << " recordReadMs=" << std::chrono::duration<double, std::milli>(recordEnd - recordStart).count()
                             << " markerResolveMs=" << std::chrono::duration<double, std::milli>(Clock::now() - markersStart).count();
        }
        else if (type == ESM::REC_LMRK)
        {
            ESM::LocationMarkers entrances;
            entrances.load(reader);
            clearEntranceWidgets();
            mDiscoveredEntrances.clear();
            mEntrancesBySource.clear();
            mEntranceSpatialIndex.clear();
            const auto& store = *MWBase::Environment::get().getESMStore();
            for (const auto& saved : entrances.mMarkers)
            {
                if (!validLocationPosition(saved.mWorldX, saved.mWorldY)
                    || mDiscoveredEntrances.contains(saved.mDestination))
                    continue;
                const auto* source = store.get<ESM::Cell>().search(saved.mSourceX, saved.mSourceY);
                const auto* interior = store.get<ESM::Cell>().search(saved.mDestination);
                const auto* door = store.get<ESM::Door>().search(saved.mDoor);
                if (!source || !interior || interior->isExterior() || !door)
                    continue;
                const auto category = MapMarkers::classify(interior->mName, interior->mName, door->mModel.getOriginal());
                if (MapMarkers::meaningfulEntrance(category))
                    insertEntrance(LocationEntrance{ saved, interior->mName, category });
            }
            // Reference existence is rechecked only on entry to its loaded
            // source cell. Loading a save never loads destination interiors.
        }
    }

    void MapWindow::setAlpha(float alpha)
    {
        NoDrop::setAlpha(alpha);
        // can't allow showing map with partial transparency, as the fog of war will also go transparent
        // and reveal parts of the map you shouldn't be able to see
        mLocalMap->setVisible(!mGlobalMap->getVisible() && alpha == 1);
    }

    void MapWindow::customMarkerCreated(MyGUI::Widget* marker)
    {
        marker->eventMouseDrag += MyGUI::newDelegate(this, &MapWindow::onMouseDrag);
        marker->eventMouseButtonPressed += MyGUI::newDelegate(this, &MapWindow::onDragStart);
        marker->eventMouseButtonDoubleClick += MyGUI::newDelegate(this, &MapWindow::onCustomMarkerDoubleClicked);
        if (Settings::map().mAllowZooming)
            marker->eventMouseWheel += MyGUI::newDelegate(this, &MapWindow::onMapZoomed);
    }

    void MapWindow::doorMarkerCreated(MyGUI::Widget* marker)
    {
        marker->eventMouseDrag += MyGUI::newDelegate(this, &MapWindow::onMouseDrag);
        marker->eventMouseButtonPressed += MyGUI::newDelegate(this, &MapWindow::onDragStart);
        if (Settings::map().mAllowZooming)
            marker->eventMouseWheel += MyGUI::newDelegate(this, &MapWindow::onMapZoomed);
    }

    void MapWindow::asyncPrepareSaveMap()
    {
        mGlobalMapRender->asyncWritePng();
    }

    bool MapWindow::onControllerButtonEvent(const SDL_ControllerButtonEvent& arg)
    {
        if (arg.button == SDL_CONTROLLER_BUTTON_B)
            MWBase::Environment::get().getWindowManager()->exitCurrentGuiMode();
        else if (arg.button == SDL_CONTROLLER_BUTTON_X)
        {
            onWorldButtonClicked(mButton);
            MWBase::Environment::get().getWindowManager()->playSound(ESM::RefId::stringRefId("Menu Click"));
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_Y)
        {
            centerView();
            MWBase::Environment::get().getWindowManager()->playSound(ESM::RefId::stringRefId("Menu Click"));
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
            shiftMap(0, 100);
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
            shiftMap(0, -100);
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT)
            shiftMap(100, 0);
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
            shiftMap(-100, 0);

        return true;
    }

    void MapWindow::shiftMap(int dx, int dy)
    {
        if (dx == 0 && dy == 0)
            return;

        if (!Settings::map().mGlobal)
        {
            mNeedDoorMarkersUpdate = true;
            mLocalMap->setViewOffset(
                MyGUI::IntPoint(mLocalMap->getViewOffset().left + dx, mLocalMap->getViewOffset().top + dy));
        }
        else
        {
            mGlobalMap->setViewOffset(
                MyGUI::IntPoint(mGlobalMap->getViewOffset().left + dx, mGlobalMap->getViewOffset().top + dy));
            refreshEntranceWidgets();
        }
    }

    void MapWindow::setActiveControllerWindow(bool active)
    {
        MWBase::WindowManager* winMgr = MWBase::Environment::get().getWindowManager();
        if (winMgr->getMode() == MWGui::GM_Inventory)
        {
            // Fill the screen, or limit to a certain size on large screens. Size chosen to
            // show the entire local map without scrolling.
            MyGUI::IntSize viewSize = MyGUI::RenderManager::getInstance().getViewSize();
            MyGUI::IntSize canvasSize = mLocalMap->getCanvasSize();
            MyGUI::IntSize borderSize = mMainWidget->getSize() - mMainWidget->getClientWidget()->getSize();

            int width = std::min(viewSize.width, canvasSize.width + borderSize.width);
            int height = std::min(winMgr->getControllerMenuHeight(), canvasSize.height + borderSize.height);
            int x = (viewSize.width - width) / 2;
            int y = (viewSize.height - height) / 2;

            MyGUI::Window* window = mMainWidget->castType<MyGUI::Window>();
            window->setCoord(x, active ? y : viewSize.height + 1, width, height);
        }

        WindowBase::setActiveControllerWindow(active);
    }

    // -------------------------------------------------------------------

    EditNoteDialog::EditNoteDialog()
        : WindowModal("openmw_edit_note.layout")
    {
        getWidget(mOkButton, "OkButton");
        getWidget(mCancelButton, "CancelButton");
        getWidget(mDeleteButton, "DeleteButton");
        getWidget(mTextEdit, "TextEdit");

        mCancelButton->eventMouseButtonClick += MyGUI::newDelegate(this, &EditNoteDialog::onCancelButtonClicked);
        mOkButton->eventMouseButtonClick += MyGUI::newDelegate(this, &EditNoteDialog::onOkButtonClicked);
        mDeleteButton->eventMouseButtonClick += MyGUI::newDelegate(this, &EditNoteDialog::onDeleteButtonClicked);

        if (Settings::gui().mControllerMenus)
        {
            mControllerButtons.mA = "#{Interface:OK}";
            mControllerButtons.mB = "#{Interface:Cancel}";
        }
    }

    void EditNoteDialog::showDeleteButton(bool show)
    {
        mDeleteButton->setVisible(show);
    }

    bool EditNoteDialog::getDeleteButtonShown()
    {
        return mDeleteButton->getVisible();
    }

    void EditNoteDialog::setText(const std::string& text)
    {
        mTextEdit->setCaption(MyGUI::TextIterator::toTagsString(text));
    }

    std::string EditNoteDialog::getText()
    {
        return MyGUI::TextIterator::getOnlyText(mTextEdit->getCaption());
    }

    void EditNoteDialog::onOpen()
    {
        WindowModal::onOpen();
        center();
        MWBase::Environment::get().getWindowManager()->setKeyFocusWidget(mTextEdit);

        if (Settings::gui().mControllerMenus)
        {
            mControllerFocus = getDeleteButtonShown() ? 1 : 0;
            mOkButton->setStateSelected(true);
            mCancelButton->setStateSelected(false);
        }
    }

    void EditNoteDialog::onCancelButtonClicked(MyGUI::Widget* /*sender*/)
    {
        setVisible(false);
    }

    void EditNoteDialog::onOkButtonClicked(MyGUI::Widget* /*sender*/)
    {
        eventOkClicked();
    }

    void EditNoteDialog::onDeleteButtonClicked(MyGUI::Widget* /*sender*/)
    {
        eventDeleteClicked();
    }

    ControllerButtons* EditNoteDialog::getControllerButtons()
    {
        if (getDeleteButtonShown())
            mControllerButtons.mX = "#{Interface:Delete}";
        else
            mControllerButtons.mX.clear();
        return &mControllerButtons;
    }

    bool EditNoteDialog::onControllerButtonEvent(const SDL_ControllerButtonEvent& arg)
    {
        if (arg.button == SDL_CONTROLLER_BUTTON_A)
        {
            if (getDeleteButtonShown())
            {
                if (mControllerFocus == 0)
                    onDeleteButtonClicked(mDeleteButton);
                else if (mControllerFocus == 1)
                    onOkButtonClicked(mOkButton);
                else
                    onCancelButtonClicked(mCancelButton);
            }
            else
            {
                if (mControllerFocus == 0)
                    onOkButtonClicked(mOkButton);
                else
                    onCancelButtonClicked(mCancelButton);
            }
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_B)
        {
            onCancelButtonClicked(mCancelButton);
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_X)
        {
            if (getDeleteButtonShown())
                onDeleteButtonClicked(mDeleteButton);
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT)
        {
            if (getDeleteButtonShown())
            {
                mControllerFocus = wrap(mControllerFocus, 3, -1);
                mDeleteButton->setStateSelected(mControllerFocus == 0);
                mOkButton->setStateSelected(mControllerFocus == 1);
                mCancelButton->setStateSelected(mControllerFocus == 2);
            }
            else
            {
                mControllerFocus = 0;
                mOkButton->setStateSelected(mControllerFocus == 0);
                mCancelButton->setStateSelected(mControllerFocus == 1);
            }
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
        {
            if (getDeleteButtonShown())
            {
                mControllerFocus = wrap(mControllerFocus, 3, 1);
                mDeleteButton->setStateSelected(mControllerFocus == 0);
                mOkButton->setStateSelected(mControllerFocus == 1);
                mCancelButton->setStateSelected(mControllerFocus == 2);
            }
            else
            {
                mControllerFocus = 1;
                mOkButton->setStateSelected(mControllerFocus == 0);
                mCancelButton->setStateSelected(mControllerFocus == 1);
            }
        }

        return true;
    }

    bool LocalMapBase::MarkerUserData::isPositionExplored() const
    {
        if (!mLocalMapRender)
            return true;
        return mLocalMapRender->isPositionExplored(nX, nY, cellX, cellY);
    }

}
