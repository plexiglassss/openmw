"""Execute production preload admission and door-grid scheduling with counted doubles.
Does not emulate OSG/Bullet concurrency or predict in-game timing.
"""
from pathlib import Path
import subprocess
import tempfile
root=Path(__file__).resolve().parents[2]
def extract(source,signature):
 start=source.index(signature); begin=source.index('{',start); end=begin+1; depth=1
 while depth:
  depth+=(source[end]=='{')-(source[end]=='}'); end+=1
 return source[begin:end]
scene=(root/'apps/openmw/mwworld/scene.cpp').read_text()
preload=(root/'apps/openmw/mwworld/cellpreloader.cpp').read_text()
preload_header=(root/'apps/openmw/mwworld/cellpreloader.hpp').read_text()
grid=extract(scene,'void Scene::changeCellGrid(')
assert grid.index('mPreloader->preload(cell,') < grid.index('mPreloader->syncTerrainLoad') < grid.index('                loadCell(cell,')
assert 'if (mPreloadEnabled)' in grid
assert grid.count('sortCellsToLoad(')==1
assert 'SceneUtil::PreloadPriority::Required' in grid
border = extract(scene, 'void Scene::preloadExteriorGrid(')
assert 'SceneUtil::PreloadPriority::ExteriorBorder' in border
frame = extract(scene, 'void Scene::preloadCells(')
assert frame.index('preloadExteriorGrid(playerPos, predictedPos)') < frame.index('preloadTeleportDoorDestinations(playerPos, predictedPos)')
code=r'''
#include <components/sceneutil/preparationcost.hpp>
#include <components/sceneutil/preloadplancache.hpp>
#include <components/sceneutil/preloadretention.hpp>
#include <components/misc/constants.hpp>
#include <string>
#include <atomic>
#include <tuple>
#include <algorithm>
#include <cassert>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <memory>
#include <vector>
namespace Debug {enum {Error,Warning};}
namespace Diagnostics {struct Scope {template<class... T> Scope(T&&...) {}};}
namespace Misc {bool batch=true;bool useCostAwarePreload(){return true;}bool usePreloadRetention(){return batch;}bool usePreloadPlanCache(){return batch;}}
std::ostream& Log(int) {return std::cerr;}
namespace osg {template<class T> using ref_ptr=std::shared_ptr<T>;}
namespace ESM {using RefId=int; struct ExteriorCellLocation {int x,y,world; ExteriorCellLocation(int a,int b,int c):x(a),y(b),world(c) {}auto operator<=>(const ExteriorCellLocation&)const=default;};}
bool isEsm4Ext(ESM::RefId worldspace){return worldspace != 0;}
struct Cell {int x=0,y=0;int getGridX(){return x;}int getGridY(){return y;}int getWorldSpace(){return 0;}};
struct CellStore {enum State {State_Unloaded,State_Preloaded,State_Loaded};State state=State_Loaded;bool exterior=true;Cell info;
 State getState(){return state;}bool isExterior(){return exterior;}Cell* getCell(){return &info;}};
using PreloadItemCell=CellStore;
namespace MWWorld {using CellStore=::CellStore;}
struct PreloadItem {std::atomic_bool mRouteGraphics{false};std::shared_ptr<SceneUtil::PreparationSample> mTiming;
 bool aborted=false;bool leading=false;
 template<class... Args> explicit PreloadItem(Args&&... args)
   : leading(std::get<sizeof...(Args)-1>(std::forward_as_tuple(args...))) {} void abort(){aborted=true;}};
struct WorkQueue {int jobs=0;void cancelWorkItem(const osg::ref_ptr<PreloadItem>& item){item->abort();}void addWorkItem(const osg::ref_ptr<PreloadItem>&){++jobs;}};
struct Resource {int getSceneManager(){return 0;}int getKeyframeManager(){return 0;}};
struct PreloadEntry {double mTimeStamp;osg::ref_ptr<PreloadItem> mWorkItem;std::shared_ptr<SceneUtil::PreparationSample> mTiming;
 SceneUtil::PreloadPriorityLease mPriority;
 double mPreparationSeconds=0;double preparationSeconds() const PREPARATION_SECONDS_BODY
 PreloadEntry(double t,osg::ref_ptr<PreloadItem> i,std::shared_ptr<SceneUtil::PreparationSample> timing,
 SceneUtil::PreloadPriority priority=SceneUtil::PreloadPriority::Speculative):mTimeStamp(t),mWorkItem(i),mTiming(std::move(timing)),mPriority{priority,t}{}};
struct CellPreloader {
 WorkQueue queue;WorkQueue* mWorkQueue=&queue;Resource resource;Resource* mResourceSystem=&resource;
 int mBulletShapeManager=0,mTerrain=0,mLandManager=0;bool mPreloadInstances=true;
 using PreloadMap=std::map<const CellStore*,PreloadEntry>;PreloadMap mPreloadCells;
 std::size_t mMaxCacheSize=9;int mAdded=0,mEvicted=0,mCostRetentions=0,mPriorityEvictions=0,mAdmissionRejected=0;
 std::size_t getMaxCacheSize(){return mMaxCacheSize;}std::size_t getCacheSize(){return mPreloadCells.size();}
 void preload(CellStore& cell,double timestamp,SceneUtil::PreloadPriority priority=SceneUtil::PreloadPriority::Speculative,bool leading=false,bool routeGraphics=false);
};
struct WorldModel {std::map<std::pair<int,int>,CellStore> cells;int lookups=0;
 CellStore& getExterior(ESM::ExteriorCellLocation p){++lookups;auto& c=cells[{p.x,p.y}];c.info={p.x,p.y};return c;}};
struct World {WorldModel model;WorldModel& getWorldModel(){return model;}};
struct Rendering {double time=10;double getReferenceTime(){return time;}};
struct Scene {World mWorld;Rendering mRendering;CellPreloader* mPreloader;int mHalfGridSize=1;
 using GridPlanKey=std::tuple<ESM::ExteriorCellLocation,int,std::size_t>;
 SceneUtil::PreloadPlanCache<GridPlanKey,int,std::vector<CellStore*>> mDestinationPlans{32};
 void preloadCellWithSurroundings(CellStore& cell);};
template<class F> void iterateOverCellsAround(int x,int y,int r,F f){for(int a=x-r;a<=x+r;++a)for(int b=y-r;b<=y+r;++b)f(a,b);}
void sortCellsToLoad(int x,int y,std::vector<std::pair<int,int>>& cells){
 std::stable_sort(cells.begin(),cells.end(),[=](auto a,auto b){return std::abs(a.first-x)+std::abs(a.second-y)<std::abs(b.first-x)+std::abs(b.second-y);});}
void CellPreloader::preload(CellStore& cell,double timestamp,SceneUtil::PreloadPriority priority,bool leading,bool routeGraphics)
'''
code=code.replace('PREPARATION_SECONDS_BODY',extract(preload_header,'double preparationSeconds() const'))
code+=extract(preload,'void CellPreloader::preload(')
code+='\nvoid Scene::preloadCellWithSurroundings(CellStore& cell)\n'+extract(scene,'void Scene::preloadCellWithSurroundings(')
code+=r'''
int main(int argc,char** argv){
 assert(argc==2);Misc::batch=std::string(argv[1])=="1";
 // Fresh border admissions propagate the hint and cached cells keep their existing work.
 CellPreloader borders; CellStore near, side;
 borders.preload(near,4.,SceneUtil::PreloadPriority::ExteriorBorder,true);
 borders.preload(side,4.,SceneUtil::PreloadPriority::ExteriorBorder);
 assert(borders.mPreloadCells.at(&near).mWorkItem->leading);
 assert(!borders.mPreloadCells.at(&side).mWorkItem->leading);
 borders.preload(near,4.05,SceneUtil::PreloadPriority::ExteriorBorder,false,true);
 assert(borders.mPreloadCells.at(&near).mWorkItem->mRouteGraphics);
 borders.preload(near,4.1,SceneUtil::PreloadPriority::ExteriorBorder,false);
 assert(borders.queue.jobs==2 && borders.mPreloadCells.at(&near).mWorkItem->leading);
 assert(!borders.mPreloadCells.at(&near).mWorkItem->mRouteGraphics);
 CellPreloader p;Scene scene;scene.mPreloader=&p;CellStore center;
 scene.preloadCellWithSurroundings(center);assert(p.queue.jobs==9 && p.getCacheSize()==9);
 for(auto& [cell,e]:p.mPreloadCells){(void)cell;assert(e.mTiming && e.mTiming==e.mWorkItem->mTiming);}
 scene.mRendering.time=11;scene.preloadCellWithSurroundings(center);
 assert(p.queue.jobs==9);for(auto& [cell,e]:p.mPreloadCells){(void)cell;assert(e.mTimeStamp==11);}
 // Full cache still refreshes hits; no duplicate jobs. A recent cache refuses new destinations.
 CellStore another; p.preload(another,11.5);assert(p.queue.jobs==9 && p.getCacheSize()==9);
 // Old entries are evicted only through the established preloader policy.
 p.preload(another,13);assert(p.queue.jobs==10 && p.mEvicted==1 && p.getCacheSize()==9);
 p.preload(another,14);assert(p.queue.jobs==10 && p.mPreloadCells.at(&another).mTimeStamp==14);
 CellPreloader zero;zero.mMaxCacheSize=0;zero.preload(center,10);assert(zero.queue.jobs==0);
 Scene zeroScene;zeroScene.mPreloader=&zero;zeroScene.preloadCellWithSurroundings(center);assert(zeroScene.mWorld.model.lookups==0);
 CellPreloader limited;limited.mMaxCacheSize=2;Scene small;small.mPreloader=&limited;
 small.preloadCellWithSurroundings(center);assert(limited.queue.jobs==2 && small.mWorld.model.lookups==2);
 small.mRendering.time=12;small.preloadCellWithSurroundings(center);assert(limited.queue.jobs==2);
 for(auto& [cell,e]:limited.mPreloadCells){(void)cell;assert(e.mTimeStamp==12);}
 CellStore interior;interior.exterior=false;CellPreloader inside;Scene indoors;indoors.mPreloader=&inside;
 indoors.preloadCellWithSurroundings(interior);assert(inside.queue.jobs==1 && indoors.mWorld.model.lookups==0);
 assert(static_cast<bool>(inside.mPreloadCells.at(&interior).mTiming)==Misc::batch);
 // The former failure: every cached door was refreshed each frame, so a new
 // approaching exterior never passed admission even after seconds of walking.
 using Priority=SceneUtil::PreloadPriority;
 CellPreloader crowded;crowded.mMaxCacheSize=2;CellStore door1,door2,next,next2,arrival;
 door1.exterior=door2.exterior=false;
 crowded.preload(door1,20);crowded.preload(door2,20);
 for(int frame=0;frame<120;++frame){
   const double now=20+frame/60.;crowded.preload(door1,now);crowded.preload(door2,now);
 }
 crowded.preload(next,22,Priority::ExteriorBorder);
 assert(crowded.mPreloadCells.contains(&next) && crowded.mPriorityEvictions==1 && crowded.queue.jobs==3);
 const auto first=crowded.mPreloadCells.at(&next).mWorkItem;
 crowded.preload(next2,22,Priority::ExteriorBorder);
 assert(crowded.mPreloadCells.contains(&next2) && crowded.mPriorityEvictions==2 && crowded.getCacheSize()==2);
 for(int frame=0;frame<120;++frame){
   const double now=22+frame/60.;
   crowded.preload(next,now,Priority::ExteriorBorder);crowded.preload(next2,now,Priority::ExteriorBorder);
   crowded.preload(door1,now);crowded.preload(door2,now);
   assert(crowded.mPreloadCells.contains(&next) && crowded.mPreloadCells.contains(&next2));
 }
 assert(crowded.mPreloadCells.at(&next).mWorkItem==first && !first->aborted && crowded.queue.jobs==4);
 // Actual arrival admission overtakes one border; cancellation never touches
 // an already-required peer and a late ordinary hit cannot extend its lease.
 crowded.preload(arrival,24,Priority::Required);
 assert(crowded.mPreloadCells.contains(&arrival) && crowded.queue.jobs==5 && crowded.getCacheSize()==2);
 crowded.preload(arrival,24.5);assert(crowded.mPreloadCells.at(&arrival).mPriority.mRequested==24);
 crowded.preload(arrival,25.1,Priority::ExteriorBorder);
 assert(crowded.mPreloadCells.at(&arrival).mPriority.at(25.1)==Priority::ExteriorBorder && crowded.queue.jobs==5);
 // An abandoned route releases the small cache to ordinary door prediction.
 crowded.preload(door1,27);crowded.preload(door2,27);
 assert(crowded.mPreloadCells.contains(&door1) && crowded.mPreloadCells.contains(&door2));
 assert(crowded.getCacheSize()==2 && crowded.mEvicted==5);
 zero.preload(next,10,Priority::Required);assert(zero.getCacheSize()==0 && zero.queue.jobs==0);
 std::cout<<"PASS: production door-grid and preload admission: full-cache refresh, no duplicate jobs, eviction, small/zero capacity, interior; crowded-door starvation fixed, stable border/required leases and abandoned-route recovery; transition scheduling precedes terrain wait and insertion.\n";
}
'''
with tempfile.TemporaryDirectory() as d:
 cpp=Path(d)/'test.cpp';exe=Path(d)/'test';cpp.write_text(code)
 subprocess.run(['g++','-std=c++20','-Wall','-Wextra','-Werror','-I',str(root),str(cpp),'-o',str(exe)],check=True)
 for mode in ('1','0'):
  subprocess.run([str(exe),mode],check=True)
