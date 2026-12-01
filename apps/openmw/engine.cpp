#include <components/diagnostics/timing.hpp>
#include <components/diagnostics/postload.hpp>
#include <components/diagnostics/postloadmonitor.hpp>
#include <sstream>
#include "engine.hpp"
#include "startupscreen.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <future>
#include <string_view>
#include <system_error>
#include <utility>

#include <osg/Stats>
#include <osg/Timer>
#include <osg/GLExtensions>
#include <osg/GLObjects>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>
#include <osgViewer/Renderer>
#include <osgViewer/ViewerEventHandlers>

#include <SDL.h>
#include <SDL_opengl_glext.h>
#ifdef OPENMW_USE_VULKAN
#include <SDL_vulkan.h>
#endif

#include <components/debug/debuglog.hpp>
#include <components/debug/gldebug.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/diagnostics/loading.hpp>
#include <components/diagnostics/scope.hpp>

#include <components/misc/framestats.hpp>
#include <components/misc/rng.hpp>

#include <components/vfs/manager.hpp>
#include <components/vfs/registerarchives.hpp>

#include <components/sdlutil/imagetosurface.hpp>
#include <components/sdlutil/sdlgraphicswindow.hpp>
#include <components/sdlutil/sdlinputwrapper.hpp>

#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/resource/stats.hpp>

#include <components/compiler/extensions0.hpp>

#include <components/stereo/stereomanager.hpp>

#include <components/sceneutil/glextensions.hpp>
#include <components/sceneutil/workqueue.hpp>

#include <components/files/configurationmanager.hpp>

#include <components/version/version.hpp>

#include <components/l10n/manager.hpp>

#include <components/loadinglistener/asynclistener.hpp>
#include <components/loadinglistener/loadinglistener.hpp>

#include <components/misc/frameratelimiter.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/misc/nativejobpool.hpp>

#include <components/sceneutil/color.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/screencapture.hpp>
#include <components/sceneutil/unrefqueue.hpp>
#include <components/sceneutil/util.hpp>

#include <components/shader/shadermanager.hpp>

#include <components/settings/shadermanager.hpp>
#include <components/settings/values.hpp>

#include "mwinput/inputmanagerimp.hpp"

#include "mwgui/windowmanagerimp.hpp"

#include "mwlua/luamanagerimp.hpp"
#include "mwlua/worker.hpp"

#include "mwscript/interpretercontext.hpp"
#include "mwscript/scriptmanagerimp.hpp"

#include "mwsound/constants.hpp"
#include "mwsound/soundmanagerimp.hpp"

#include "mwworld/class.hpp"
#include "mwworld/datetimemanager.hpp"
#include "mwworld/worldimp.hpp"

#include "mwrender/capture.hpp"
#include "mwrender/renderingmanager.hpp"
#include "mwrender/vismask.hpp"

#ifdef OPENMW_USE_VULKAN
#include "mwrender/clockwork/device/renderer.hpp"
#include "mwrender/clockwork/frame/preparation.hpp"
#include "mwrender/gpuscene.hpp"
#endif

#include "mwclass/classes.hpp"

#include "mwdialogue/dialoguemanagerimp.hpp"
#include "mwdialogue/journalimp.hpp"
#include "mwdialogue/scripttest.hpp"

#include "mwmechanics/mechanicsmanagerimp.hpp"

#include "mwstate/statemanagerimp.hpp"

#include "profile.hpp"

namespace
{
    std::string postLoadLoopTotals(const std::array<double, Diagnostics::PostLoad::loopPhaseCount>& totals)
    {
        std::ostringstream text;
        for (std::size_t i = 0; i < totals.size(); ++i)
            text << ' ' << Diagnostics::PostLoad::loopPhaseNames[i] << "TotalMs=" << totals[i];
        return text.str();
    }

    void reportPostLoadHeartbeat(const Diagnostics::PostLoad::Snapshot& report)
    {
        using namespace Diagnostics::PostLoad;
        const auto activityName = [](const Activity& activity) -> std::string_view {
            if (!activity.id)
                return "between-scopes";
            return activity.loop ? loopPhaseNames[activity.index] : phaseNames[activity.index];
        };
        Log(Debug::Info) << "Post-load heartbeat: sample=" << report.epoch
                         << " sinceLoadEndMs=" << report.elapsedMs << " frames=" << report.frames
                         << " completed=" << report.completedFrames << " lastFrameAgoMs=" << report.lastFrameAgoMs
                         << " mainScope=" << activityName(report.main) << " mainScopeMs=" << report.mainMs
                         << " luaScope=" << activityName(report.lua) << " luaScopeMs=" << report.luaMs
                         << " windowKnown=" << report.window.known << " visible=" << report.window.visible
                         << " focused=" << report.window.focused << " minimized=" << report.window.minimized
                         << " paused=" << report.window.paused << " windowStateAgeMs=" << report.windowStateAgeMs
                         << " windowExpired=" << report.windowExpired << postLoadLoopTotals(report.loopTotalMs)
                         << " (outstanding engine scopes, not CPU usage or visible responsiveness; window state"
                            " was observed on the main thread; a copied snapshot may precede cancellation)";
    }

    void reportPostLoadFrame(Diagnostics::PostLoad::Stamp stamp, bool completed)
    {
        using namespace Diagnostics::PostLoad;
        if (!capture().active())
            return;
        const auto report = capture().finishFrame(stamp, completed);
        if (!report)
            return;
        const auto metricsText = [](const Metrics& metrics) {
            std::ostringstream text;
            for (std::size_t i = 0; i < phaseCount; ++i)
            {
                if (metrics.phaseMs[i] > 0 || metrics.cellLoads[i] > 0)
                    text << ' ' << phaseNames[i] << "Ms=" << metrics.phaseMs[i]
                         << "/cellCalls=" << metrics.cellLoads[i] << "/outerCellMs=" << metrics.outerCellMs[i];
            }
            return text.str();
        };
        if (report->details)
            Log(Debug::Info) << "Post-load frame: sample=" << report->epoch << " frame=" << report->frames
                             << " partial=" << report->partial << " completed=" << report->completed
                             << " frameMs=" << report->frameMs << " sinceLoadEndMs=" << report->elapsedMs
                             << metricsText(report->frame);
        if (report->firstCompleted)
            Log(Debug::Info) << "Post-load first completed engine frame: sinceLoadEndMs=" << report->elapsedMs
                             << " partial=" << report->partial
                             << " (not a GPU presentation or input-responsiveness measurement)";
        if (report->finished)
            Log(Debug::Info) << "Post-load summary: sample=" << report->epoch << " frames=" << report->frames
                             << " completed=" << report->completedFrames << " elapsedMs=" << report->elapsedMs
                             << " reason=time-window"
                             << " (phases inclusive; Lua execution can overlap rendering; luaFinish includes"
                                " execution when no Lua worker thread is configured)"
                             << metricsText(report->total) << postLoadLoopTotals(report->loopTotalMs);
    }

    struct PostLoadFrameReport
    {
        Diagnostics::PostLoad::Stamp mStart = Diagnostics::PostLoad::capture().begin();
        bool mCompleted = false;
        ~PostLoadFrameReport() { reportPostLoadFrame(mStart, mCompleted); }
    };

    void checkSDLError(int ret)
    {
        if (ret != 0)
            Log(Debug::Error) << "SDL error: " << SDL_GetError();
    }

    void initStatsHandler(Resource::Profiler& profiler)
    {
        const osg::Vec4f textColor(1.f, 1.f, 1.f, 1.f);
        const osg::Vec4f barColor(1.f, 1.f, 1.f, 1.f);
        const float multiplier = 1000;
        const bool average = true;
        const bool averageInInverseSpace = false;
        // GraphUpdateCallback reads raw seconds; the multiplier only formats text.
        // Match OSG's built-in traversal graphs (16 ms at the top of the graph).
        const float maxValue = 0.016f;

        OMW::forEachUserStatsValue([&](const OMW::UserStats& v) {
            profiler.addUserStatsLine(v.mLabel, textColor, barColor, v.mTaken, multiplier, average,
                averageInInverseSpace, v.mBegin, v.mEnd, maxValue);
        });
        // the forEachUserStatsValue loop is "run" at compile time, hence the settings manager is not available.
        // Unconditionnally add the async physics stats, and then remove it at runtime if necessary
        if (Settings::physics().mAsyncNumThreads == 0)
            profiler.removeUserStatsLine(" -Async");
    }

    void pressHandler(osgGA::GUIEventHandler& handler, osgViewer::Viewer& viewer, int key, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            osg::ref_ptr<osgGA::GUIEventAdapter> event = new osgGA::GUIEventAdapter;
            event->setEventType(osgGA::GUIEventAdapter::KEYDOWN);
            event->setKey(key);
            handler.handle(*event, viewer);
        }
    }

    struct ScreenCaptureMessageBox
    {
        void operator()(std::string filePath) const
        {
            if (filePath.empty())
            {
                MWBase::Environment::get().getWindowManager()->scheduleMessageBox(
                    "#{OMWEngine:ScreenshotFailed}", MWGui::ShowInDialogueMode_Never);

                return;
            }

            auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
            std::string message = l10n->formatMessage("ScreenshotMade", { "file" }, { L10n::toUnicode(filePath) });

            MWBase::Environment::get().getWindowManager()->scheduleMessageBox(
                std::move(message), MWGui::ShowInDialogueMode_Never);
        }
    };

    struct IgnoreString
    {
        void operator()(std::string) const {}
    };

    class IdentifyOpenGLOperation : public osg::GraphicsOperation
    {
    public:
        IdentifyOpenGLOperation()
            : GraphicsOperation("IdentifyOpenGLOperation", false)
        {
        }

        void operator()(osg::GraphicsContext* graphicsContext) override
        {
            Log(Debug::Info) << "OpenGL Vendor: " << glGetString(GL_VENDOR);
            Log(Debug::Info) << "OpenGL Renderer: " << glGetString(GL_RENDERER);
            Log(Debug::Info) << "OpenGL Version: " << glGetString(GL_VERSION);
            glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &mMaxTextureImageUnits);

            Diagnostics::Runtime& facts = Diagnostics::runtime();
            facts.mGlVendor = readString(GL_VENDOR);
            facts.mGlRenderer = readString(GL_RENDERER);
            facts.mGlVersion = readString(GL_VERSION);
            facts.mGlShadingLanguage = readString(GL_SHADING_LANGUAGE_VERSION);
            // GL_CONTEXT_FLAGS needs OpenGL 3.0.
            if (osg::getGLVersionNumber() >= 3.f)
                glGetIntegerv(GL_CONTEXT_FLAGS, &facts.mGlContextFlags);

#if OSG_VERSION_LESS_THAN(3, 6, 6)
            // https://github.com/openscenegraph/OpenSceneGraph/issues/1028
            osg::GLExtensions& exts = *graphicsContext->getState()->get<osg::GLExtensions>();
            if (!osg::isGLExtensionSupported(exts.contextID, "NV_framebuffer_multisample_coverage"))
                exts.glRenderbufferStorageMultisampleCoverageNV = nullptr;
#endif
        }

        int getMaxTextureImageUnits() const
        {
            if (mMaxTextureImageUnits == 0)
                throw std::logic_error("mMaxTextureImageUnits is not initialized");
            return mMaxTextureImageUnits;
        }

    private:
        static std::string readString(GLenum name)
        {
            const GLubyte* const text = glGetString(name);
            return text == nullptr ? std::string() : reinterpret_cast<const char*>(text);
        }

        int mMaxTextureImageUnits = 0;
    };

    class OsgFrameStats final : public Misc::FrameStats
    {
    public:
        explicit OsgFrameStats(osg::ref_ptr<osg::Stats> stats)
            : mStats(std::move(stats))
        {
        }

        bool collectStats(const std::string& category) const override { return mStats->collectStats(category); }

        void setAttribute(unsigned int frameNumber, const std::string& name, double value) override
        {
            mStats->setAttribute(frameNumber, name, value);
        }

    private:
        osg::ref_ptr<osg::Stats> mStats;
    };

    void reportStats(unsigned frameNumber, osgViewer::Viewer& viewer, std::ostream& stream)
    {
        viewer.getViewerStats()->report(stream, frameNumber);
        osgViewer::Viewer::Cameras cameras;
        viewer.getCameras(cameras);
        for (osg::Camera* camera : cameras)
            camera->getStats()->report(stream, frameNumber);
    }
}

void OMW::Engine::executeLocalScripts()
{
    MWWorld::LocalScripts& localScripts = mWorld->getLocalScripts();

    localScripts.startIteration();
    std::pair<ESM::RefId, MWWorld::Ptr> script;
    while (localScripts.getNext(script))
    {
        MWScript::InterpreterContext interpreterContext(&script.second.getRefData().getLocals(), script.second);
        mScriptManager->run(script.first, interpreterContext);
    }
}

bool OMW::Engine::frame(unsigned frameNumber, float frametime)
{
    PostLoadFrameReport postLoadFrame;
    using Diagnostics::PostLoad::Phase;
    Diagnostics::setFrame(frameNumber);
    const osg::Timer* const timer = osg::Timer::instance();
    // Viewer stats times are relative to the viewer start tick, so express it on the clock the subsystems use
    const Misc::FrameClock::time_point statsEpoch = Misc::FrameClock::now()
        - std::chrono::duration_cast<Misc::FrameClock::duration>(
            std::chrono::duration<double>(timer->delta_s(mViewer->getStartTick(), timer->tick())));
    osg::Stats* const stats = mViewer->getViewerStats();
    Misc::FrameStats& frameStats = *mFrameStats;

    mEnvironment.setFrameDuration(frametime);

    try
    {
#ifdef OPENMW_USE_VULKAN
        // Input waits here, not after the update.
        if (mRendererEntry != Settings::RendererEntry::OpenGL && mClockwork != nullptr)
            mClockwork->pace();
#endif
        // Stop the background GC started at the previous frame's end.
        // Input handling can run Lua (the menu key does), so the state
        // must not be collected from this point on.
        {
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::GcWait);
            mLuaWorker->finishGc();
        }

#ifdef OPENMW_USE_VULKAN
        // A loaded scene's hidden frames still change the screen.
        if (mRendererEntry != Settings::RendererEntry::OpenGL)
            mWorld->getRenderingManager()->showHidden();
#endif

        if (mRendererSwitches.pending())
        {
            MWRender::CaptureManager& capture = mWorld->getRenderingManager()->getCaptureManager();
            if (!capture.stopTrace() && !capture.hasPending())
                switchRenderer();
        }

        // update input
        {
            ScopedProfile<UserStatsType::Input> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Input);
            mInputManager->update(frametime, false);
        }

        // When the window is minimized, pause the game. Currently this *has* to be here to work around a MyGUI bug.
        // If we are not currently rendering, then RenderItems will not be reused resulting in a memory leak upon
        // changing widget textures (fixed in MyGUI 3.3.2), and destroyed widgets will not be deleted (not fixed yet,
        // https://github.com/MyGUI/mygui/issues/21)
        {
            ScopedProfile<UserStatsType::Sound> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Sound);

            const bool visible = mWindowManager->isWindowVisible();
            if (Diagnostics::PostLoad::capture().active())
            {
                const auto flags = SDL_GetWindowFlags(mWindow);
                Diagnostics::PostLoad::capture().observeWindow({ true, visible,
                    (flags & SDL_WINDOW_INPUT_FOCUS) != 0, (flags & SDL_WINDOW_MINIMIZED) != 0,
                    mWorld->getTimeManager()->isPaused() });
            }
            if (!visible)
            {
                mSoundManager->pausePlayback();
                return false;
            }
            else
                mSoundManager->resumePlayback();

            // sound
            if (mUseSound)
                mSoundManager->update(frametime);
        }

        {
            ScopedProfile<UserStatsType::LuaSyncUpdate> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::LuaSync);
            // Should be called after input manager update and before any change to the game world.
            // It applies to the game world queued changes from the previous frame.
            mLuaManager->synchronizedUpdate();
        }

        // update game state
        {
            ScopedProfile<UserStatsType::State> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::State);
            mStateManager->update(frametime);
        }

        bool paused = mWorld->getTimeManager()->isPaused();

        {
            ScopedProfile<UserStatsType::Script> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::MWScript);

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                if (!mWindowManager->containsMode(MWGui::GM_MainMenu) || !paused)
                {
                    if (mWorld->getScriptsEnabled())
                    {
                        // local scripts
                        executeLocalScripts();

                        // global scripts
                        mScriptManager->getGlobalScripts().run();
                    }

                    mWorld->getWorldScene().markCellAsUnchanged();
                }

                if (!paused)
                {
                    double hours = (frametime * mWorld->getTimeManager()->getGameTimeScale()) / 3600.0;
                    mWorld->advanceTime(hours, true);
                    mWorld->rechargeItems(frametime, true);
                }
            }
        }

        // update mechanics
        {
            ScopedProfile<UserStatsType::Mechanics> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Mechanics);

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                mMechanicsManager->update(frametime, paused);
            }

            if (mStateManager->getState() == MWBase::StateManager::State_Running)
            {
                MWWorld::Ptr player = mWorld->getPlayerPtr();
                if (!paused && player.getClass().getCreatureStats(player).isDead())
                    mStateManager->endGame();
            }
        }

        // update physics
        {
            ScopedProfile<UserStatsType::Physics> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Physics);

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                mWorld->updatePhysics(frametime, paused, statsEpoch, frameNumber, frameStats);
            }
        }

        // update world
        {
            ScopedProfile<UserStatsType::World> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::World);

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                mWorld->update(frametime, paused);
            }
        }

        // update GUI
        {
            ScopedProfile<UserStatsType::Gui> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Gui);
            mWindowManager->update(frametime);
        }
    }
#ifdef OPENMW_USE_VULKAN
    catch (const MWRender::Clockwork::PreparationError& error)
    {
        // An unconfirmed switch returns to the renderer it left.
        if (!mRendererSwitches.failFrame(error))
            throw;
    }
#endif
    catch (const std::exception& e)
    {
        Log(Debug::Error) << "Error in frame: " << e.what();
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Maintenance);
        const bool reportResource = stats->collectStats("resource");

        if (reportResource)
        {
            stats->setAttribute(frameNumber, "UnrefQueue", static_cast<double>(mUnrefQueue->getSize()));
            stats->setAttribute(frameNumber, "UnrefQueue Peak Queued Objects",
                static_cast<double>(mUnrefQueue->getPeakQueuedObjects()));
            stats->setAttribute(
                frameNumber, "UnrefQueue Backpressure Waits", static_cast<double>(mUnrefQueue->getBackpressureWaits()));
        }

        mUnrefQueue->flush(*mWorkQueue);

        mMechanicsManager->reportStats(frameNumber, frameStats);
        mWorld->reportStats(frameNumber, frameStats);
        mLuaManager->reportStats(frameNumber, frameStats);
        if (reportResource)
        {
            stats->setAttribute(frameNumber, "FrameNumber", frameNumber);

            mResourceSystem->reportStats(frameNumber, stats);

            stats->setAttribute(frameNumber, "WorkQueue", static_cast<double>(mWorkQueue->getNumItems()));
            stats->setAttribute(frameNumber, "WorkThread", static_cast<double>(mWorkQueue->getNumActiveThreads()));


            stats->setAttribute(frameNumber, "StringRefId Count", static_cast<double>(ESM::StringRefId::totalCount()));
        }

        mStereoManager->updateSettings(Settings::camera().mNearClip, Settings::camera().mViewingDistance);
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::SceneGraph);
        if (mRendererEntry == Settings::RendererEntry::OpenGL)
            mViewer->eventTraversal();
        else
            refreshVulkanWindow();
        mViewer->updateTraversal();
    }

    // A capture renders and reads the frame.
    mWorld->getRenderingManager()->getCaptureManager().beginFrame(frameNumber);

    // update focus object for GUI
    {
        ScopedProfile<UserStatsType::Focus> profile(statsEpoch, frameNumber, frameStats);
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Focus);
        mWorld->updateFocusObject();
    }

    // if there is a separate Lua thread, it starts the update now
    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::LuaStart);
        mLuaWorker->allowUpdate(statsEpoch, frameNumber, frameStats);
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Render);
        if (mRendererEntry == Settings::RendererEntry::OpenGL)
        {
            mViewer->renderingTraversals();
            if (mRendererStatus.mOutcome != "success")
            {
                mRendererStatus.mOutcome = "success";
                Settings::writeRendererStatus(mCfgMgr.getLogPath() / "renderer.status", mRendererStatus);
            }
            if (mRendererSwitches.presented())
                finishRenderer();
        }
#ifdef OPENMW_USE_VULKAN
        else
        {
            bool hasSurface = true;
            try
            {
                hasSurface = mClockwork->frame(*mViewer);
            }
            catch (const MWRender::Clockwork::PreparationError& error)
            {
                if (!mRendererSwitches.failFrame(error))
                    throw;
            }
            if (!hasSurface)
            {
                if (!mRendererSwitches.lose(RendererSwitch{ mRendererEntry, Settings::video().mVulkanDevice }))
                {
                    Log(Debug::Error) << "The Vulkan surface is gone, quitting";
                    mStateManager->requestQuit();
                }
            }
            // A switch keeps its way back until discovery ends.
            else if (mRendererSwitches.presented() && !mWorld->getRenderingManager()->isLoadedSceneHidden()
                && Settings::readRendererStatus(mCfgMgr.getLogPath() / "renderer.status").mOutcome == "success")
                finishRenderer();
        }
#endif
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::LuaFinish);
        mLuaWorker->finishUpdate(statsEpoch, frameNumber, frameStats);
    }

#ifdef OPENMW_USE_VULKAN
    // The load's probes record beside the Lua update.
    if (mRendererEntry != Settings::RendererEntry::OpenGL)
    {
        try
        {
            mWorld->getRenderingManager()->readProbes();
        }
        catch (const MWRender::Clockwork::PreparationError& error)
        {
            if (!mRendererSwitches.failFrame(error))
                throw;
        }
    }
#endif

    // The Lua state is unused until the next frame starts: the worker collects
    // garbage through the frame tail and the framerate-limiter sleep.
    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::GcStart);
        mLuaWorker->gc();
    }

    postLoadFrame.mCompleted = true;
    mWorld->getRenderingManager()->getCaptureManager().endFrame(frameNumber);

    return true;
}

OMW::Engine::Engine(Files::ConfigurationManager& configurationManager)
    : mWindow(nullptr)
    , mEncoding(ToUTF8::WINDOWS_1252)
    , mScreenCaptureOperation(nullptr)
    , mSelectDepthFormatOperation(new SceneUtil::SelectDepthFormatOperation())
    , mSelectColorFormatOperation(new SceneUtil::Color::SelectColorFormatOperation())
    , mStereoManager(nullptr)
    , mSkipMenu(false)
    , mUseSound(true)
    , mCompileAll(false)
    , mCompileAllDialogue(false)
    , mWarningsMode(1)
    , mScriptConsoleMode(false)
    , mActivationDistanceOverride(-1)
    , mGrab(true)
    , mExportFonts(false)
    , mRandomSeed(0)
    , mNewGame(false)
    , mCfgMgr(configurationManager)
    , mGlMaxTextureImageUnits(0)
{
    SDL_SetHint(SDL_HINT_MAC_OPENGL_ASYNC_DISPATCH, "1");
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0"); // We use only gamepads

    Uint32 flags
        = SDL_INIT_VIDEO | SDL_INIT_NOPARACHUTE | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK | SDL_INIT_SENSOR;
    if (SDL_WasInit(flags) == 0)
    {
        SDL_SetMainReady();
        if (SDL_Init(flags) != 0)
        {
            throw std::runtime_error("Could not initialize SDL! " + std::string(SDL_GetError()));
        }
    }
}

OMW::Engine::~Engine()
{
    auto shutdownStageStart = std::chrono::steady_clock::now();
    const auto reportShutdownStage = [&shutdownStageStart](const char* stage) {
        const auto now = std::chrono::steady_clock::now();
        Log(Debug::Info) << "Shutdown: " << stage << " took "
            << std::chrono::duration_cast<std::chrono::milliseconds>(now - shutdownStageStart).count() << " ms";
        shutdownStageStart = now;
    };
    if (mScreenCaptureOperation != nullptr)
    {
        mScreenCaptureOperation->stop();
        mScreenCaptureOperation = nullptr;
    }
    mScreenCaptureHandler = nullptr;
    reportShutdownStage("mScreenCaptureHandler");

#ifdef OPENMW_USE_VULKAN
    if (mClockwork != nullptr)
        mClockwork->stop(false);
#endif

    mMechanicsManager = nullptr;
    reportShutdownStage("mMechanicsManager");
    mDialogueManager = nullptr;
    reportShutdownStage("mDialogueManager");
    mJournal = nullptr;
    reportShutdownStage("mJournal");
    mLuaWorker.reset();
    reportShutdownStage("mLuaWorker");
    mWindowManager.reset();
    reportShutdownStage("mWindowManager");
    mScriptManager = nullptr;
    reportShutdownStage("mScriptManager");
    mWorld = nullptr;
    reportShutdownStage("mWorld");
    mStereoManager = nullptr;
    reportShutdownStage("mStereoManager");
    mSoundManager = nullptr;
    reportShutdownStage("mSoundManager");
    mInputManager = nullptr;
    reportShutdownStage("mInputManager");
    mStateManager = nullptr;
    reportShutdownStage("mStateManager");
    mLuaManager = nullptr;
    reportShutdownStage("mLuaManager");
    mL10nManager = nullptr;
    reportShutdownStage("mL10nManager");

    mScriptContext = nullptr;
    reportShutdownStage("mScriptContext");

    mUnrefQueue = nullptr;
    reportShutdownStage("mUnrefQueue");
    mWorkQueue = nullptr;
    reportShutdownStage("mWorkQueue");

    if (mNativeJobPool)
    {
        const Misc::NativeJobPool::Statistics stats = mNativeJobPool->statistics();
        Log(Debug::Info) << "Native gameplay jobs: " << stats.mParallelCalls << " parallel calls, "
                         << stats.mSerialCalls << " serial calls, " << stats.mItems << " items, " << stats.mTasks
                         << " tasks";
    }
    mNativeJobPool = nullptr;
    reportShutdownStage("mNativeJobPool");
    mViewer = nullptr;
    reportShutdownStage("mViewer");

    mResourceSystem.reset();
    reportShutdownStage("resource system");

#ifdef OPENMW_USE_VULKAN
    mClockwork.reset();
#endif

    mEncoder = nullptr;
    reportShutdownStage("mEncoder");

    if (mWindow)
    {
        SDL_DestroyWindow(mWindow);
        mWindow = nullptr;
    }

    SDL_Quit();
    reportShutdownStage("window and SDL");

    Log(Debug::Info) << "Quitting peacefully.";
}

// Set data dir

void OMW::Engine::setDataDirs(const Files::PathContainer& dataDirs)
{
    mDataDirs = dataDirs;
    mDataDirs.insert(mDataDirs.begin(), mResDir / "vfs");
    mFileCollections = Files::Collections(mDataDirs);
}

// Add BSA archive
void OMW::Engine::addArchive(const std::string& archive)
{
    mArchives.push_back(archive);
}

// Set resource dir
void OMW::Engine::setResourceDir(const std::filesystem::path& parResDir)
{
    mResDir = parResDir;
    if (!Version::checkResourcesVersion(mResDir))
        Log(Debug::Error) << "Resources dir " << mResDir
                          << " doesn't match OpenMW binary, the game may work incorrectly.";
}

// Set start cell name
void OMW::Engine::setCell(const std::string& cellName)
{
    mCellName = cellName;
}

void OMW::Engine::addContentFile(const std::string& file)
{
    mContentFiles.push_back(file);
}

void OMW::Engine::addGroundcoverFile(const std::string& file)
{
    mGroundcoverFiles.emplace_back(file);
}

void OMW::Engine::setSkipMenu(bool skipMenu, bool newGame)
{
    mSkipMenu = skipMenu;
    mNewGame = newGame;
}

void OMW::Engine::createWindow(bool hidden)
{
    const int screen = Settings::video().mScreen;
    const int width = Settings::video().mResolutionX;
    const int height = Settings::video().mResolutionY;
    const Settings::WindowMode windowMode = Settings::video().mWindowMode;
    const bool windowBorder = Settings::video().mWindowBorder;
    const SDLUtil::VSyncMode vsync = Settings::video().mVsyncMode;
    unsigned antialiasing = static_cast<unsigned>(Settings::video().mAntialiasing);

    int posX = SDL_WINDOWPOS_CENTERED_DISPLAY(screen);
    int posY = SDL_WINDOWPOS_CENTERED_DISPLAY(screen);

    if (windowMode == Settings::WindowMode::Fullscreen || windowMode == Settings::WindowMode::WindowedFullscreen)
    {
        posX = SDL_WINDOWPOS_UNDEFINED_DISPLAY(screen);
        posY = SDL_WINDOWPOS_UNDEFINED_DISPLAY(screen);
    }

    Uint32 flags = (hidden ? SDL_WINDOW_HIDDEN : SDL_WINDOW_SHOWN) | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (!hidden && windowMode == Settings::WindowMode::Fullscreen)
        flags |= SDL_WINDOW_FULLSCREEN;
    else if (!hidden && windowMode == Settings::WindowMode::WindowedFullscreen)
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    // Allows for Windows snapping features to properly work in borderless window
    SDL_SetHint("SDL_BORDERLESS_WINDOWED_STYLE", "1");
    SDL_SetHint("SDL_BORDERLESS_RESIZABLE_STYLE", "1");

    if (!windowBorder)
        flags |= SDL_WINDOW_BORDERLESS;

    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, Settings::video().mMinimizeOnFocusLoss ? "1" : "0");

    auto& runtime = Diagnostics::runtime();
    runtime.mRendererRequested = Settings::rendererEntryName(mRendererRequest.mEntry);
    const auto statusPath = mCfgMgr.getLogPath() / "renderer.status";
    const auto previous = hidden ? Settings::RendererStatus{} : Settings::readRendererStatus(statusPath);
    mRendererStatus.mRequested = runtime.mRendererRequested;
    // Only a launch's own start can skip an entry later.
    mRendererStatus.mOutcome = hidden ? "switching" : "starting";
    for (const auto& entry : Settings::rendererEntries())
        if (!hidden && Settings::skipRenderer(previous, entry.mEntry))
            mRendererStatus.mBlocked.emplace_back(Settings::rendererEntryName(entry.mEntry));
    bool requested = false;
    for (const auto& entry : Settings::rendererEntries())
    {
        requested = requested || entry.mEntry == mRendererRequest.mEntry;
        if (!requested)
            continue;
        if (entry.mEntry == Settings::RendererEntry::OpenGL)
            break;
        if (!hidden && Settings::skipRenderer(previous, entry.mEntry))
        {
            runtime.mRendererReason
                = std::string(Settings::rendererLabel(entry.mEntry)) + " did not finish starting; new builds retry it";
            Log(Debug::Warning) << runtime.mRendererReason;
            mVulkanSkipped = true;
            continue;
        }
        if (createVulkanWindow(flags | SDL_WINDOW_VULKAN, posX, posY, entry.mEntry))
            return;
    }
    if (mRendererRequest.mEntry != Settings::RendererEntry::OpenGL)
        Log(Debug::Warning) << "Using OpenGL: " << runtime.mRendererReason;
    runtime.mFallbackChain.emplace_back("opengl");
    mRendererStatus.mActual = "opengl";
    mRendererStatus.mReason = runtime.mRendererReason;
    Settings::writeRendererStatus(statusPath, mRendererStatus);
    if (mRendererRequest.mHeadless)
        Log(Debug::Warning) << "No Vulkan entry started, so the session opens a window";
    flags |= SDL_WINDOW_OPENGL;
    mViewer->setThreadingModel(mOpenGLThreadingModel);

    checkSDLError(SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8));
    checkSDLError(SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8));
    checkSDLError(SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8));
    checkSDLError(SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0));
    checkSDLError(SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24));
    if (Debug::shouldDebugOpenGL())
        checkSDLError(SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG));

    if (antialiasing > 0)
    {
        checkSDLError(SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 1));
        checkSDLError(SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, antialiasing));
    }

    osg::ref_ptr<SDLUtil::GraphicsWindowSDL2> graphicsWindow;
    while (!graphicsWindow || !graphicsWindow->valid())
    {
        while (!mWindow)
        {
            mWindow = SDL_CreateWindow("OpenMW", posX, posY, width, height, flags);
            if (!mWindow)
            {
                // Try with a lower AA
                if (antialiasing > 0)
                {
                    Log(Debug::Warning) << "Warning: " << antialiasing << "x antialiasing not supported, trying "
                                        << antialiasing / 2;
                    antialiasing /= 2;
                    Settings::video().mAntialiasing.set(antialiasing);
                    checkSDLError(SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, antialiasing));
                    continue;
                }
                else
                {
                    std::stringstream error;
                    error << "Failed to create SDL window: " << SDL_GetError();
                    throw std::runtime_error(error.str());
                }
            }
        }

        // Since we use physical resolution internally, we have to create the window with scaled resolution,
        // but we can't get the scale before the window exists, so instead we have to resize aftewards.
        int w, h;
        SDL_GetWindowSize(mWindow, &w, &h);
        int dw, dh;
        SDL_GL_GetDrawableSize(mWindow, &dw, &dh);
        if (dw != w || dh != h)
        {
            SDL_SetWindowSize(mWindow, width / (dw / w), height / (dh / h));
        }

        setWindowIcon();

        osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
        SDL_GetWindowPosition(mWindow, &traits->x, &traits->y);
        SDL_GL_GetDrawableSize(mWindow, &traits->width, &traits->height);
        traits->windowName = SDL_GetWindowTitle(mWindow);
        traits->windowDecoration = !(SDL_GetWindowFlags(mWindow) & SDL_WINDOW_BORDERLESS);
        traits->screenNum = SDL_GetWindowDisplayIndex(mWindow);
        traits->vsync = 0;
        traits->inheritedWindowData = new SDLUtil::GraphicsWindowSDL2::WindowData(mWindow);

        graphicsWindow = new SDLUtil::GraphicsWindowSDL2(traits, vsync);
        if (!graphicsWindow->valid())
            throw std::runtime_error("Failed to create GraphicsContext");

        if (traits->samples < antialiasing)
        {
            Log(Debug::Warning) << "Warning: Framebuffer MSAA level is only " << traits->samples << "x instead of "
                                << antialiasing << "x. Trying " << antialiasing / 2 << "x instead.";
            graphicsWindow->closeImplementation();
            SDL_DestroyWindow(mWindow);
            mWindow = nullptr;
            antialiasing /= 2;
            Settings::video().mAntialiasing.set(antialiasing);
            checkSDLError(SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, antialiasing));
            continue;
        }

        if (traits->red < 8)
            Log(Debug::Warning) << "Warning: Framebuffer only has a " << traits->red << " bit red channel.";
        if (traits->green < 8)
            Log(Debug::Warning) << "Warning: Framebuffer only has a " << traits->green << " bit green channel.";
        if (traits->blue < 8)
            Log(Debug::Warning) << "Warning: Framebuffer only has a " << traits->blue << " bit blue channel.";
        if (traits->depth < 24)
            Log(Debug::Warning) << "Warning: Framebuffer only has " << traits->depth << " bits of depth precision.";

        traits->alpha = 0; // set to 0 to stop ScreenCaptureHandler reading the alpha channel
    }

    osg::ref_ptr<osg::Camera> camera = mViewer->getCamera();
    camera->setGraphicsContext(graphicsWindow);
    camera->setViewport(0, 0, graphicsWindow->getTraits()->width, graphicsWindow->getTraits()->height);

    osg::ref_ptr<SceneUtil::OperationSequence> realizeOperations = new SceneUtil::OperationSequence(false);
    mViewer->setRealizeOperation(realizeOperations);
    osg::ref_ptr<IdentifyOpenGLOperation> identifyOp = new IdentifyOpenGLOperation();
    realizeOperations->add(identifyOp);
    realizeOperations->add(new SceneUtil::GetGLExtensionsOperation());

    if (Debug::shouldDebugOpenGL())
        realizeOperations->add(new Debug::EnableGLDebugOperation());

    realizeOperations->add(mSelectDepthFormatOperation);
    realizeOperations->add(mSelectColorFormatOperation);

    if (Stereo::getStereo())
    {
        Stereo::Settings settings;

        settings.mMultiview = Settings::stereo().mMultiview;
        settings.mAllowDisplayListsForMultiview = Settings::stereo().mAllowDisplayListsForMultiview;
        settings.mSharedShadowMaps = Settings::stereo().mSharedShadowMaps;

        if (Settings::stereo().mUseCustomView)
        {
            const osg::Vec3 leftEyeOffset(Settings::stereoView().mLeftEyeOffsetX,
                Settings::stereoView().mLeftEyeOffsetY, Settings::stereoView().mLeftEyeOffsetZ);

            const osg::Quat leftEyeOrientation(Settings::stereoView().mLeftEyeOrientationX,
                Settings::stereoView().mLeftEyeOrientationY, Settings::stereoView().mLeftEyeOrientationZ,
                Settings::stereoView().mLeftEyeOrientationW);

            const osg::Vec3 rightEyeOffset(Settings::stereoView().mRightEyeOffsetX,
                Settings::stereoView().mRightEyeOffsetY, Settings::stereoView().mRightEyeOffsetZ);

            const osg::Quat rightEyeOrientation(Settings::stereoView().mRightEyeOrientationX,
                Settings::stereoView().mRightEyeOrientationY, Settings::stereoView().mRightEyeOrientationZ,
                Settings::stereoView().mRightEyeOrientationW);

            settings.mCustomView = Stereo::CustomView{
                .mLeft = Stereo::View{
                    .pose = Stereo::Pose{
                        .position = leftEyeOffset,
                        .orientation = leftEyeOrientation,
                    },
                    .fov = Stereo::FieldOfView{
                        .angleLeft = Settings::stereoView().mLeftEyeFovLeft,
                        .angleRight = Settings::stereoView().mLeftEyeFovRight,
                        .angleUp = Settings::stereoView().mLeftEyeFovUp,
                        .angleDown = Settings::stereoView().mLeftEyeFovDown,
                    },
                },
                .mRight = Stereo::View{
                    .pose = Stereo::Pose{
                        .position = rightEyeOffset,
                        .orientation = rightEyeOrientation,
                    },
                    .fov = Stereo::FieldOfView{
                        .angleLeft = Settings::stereoView().mRightEyeFovLeft,
                        .angleRight = Settings::stereoView().mRightEyeFovRight,
                        .angleUp = Settings::stereoView().mRightEyeFovUp,
                        .angleDown = Settings::stereoView().mRightEyeFovDown,
                    },
                },
            };
        }

        if (Settings::stereo().mUseCustomEyeResolution)
            settings.mEyeResolution
                = osg::Vec2i(Settings::stereoView().mEyeResolutionX, Settings::stereoView().mEyeResolutionY);

        realizeOperations->add(new Stereo::InitializeStereoOperation(settings));
    }

    mViewer->realize();
    mOpenGLThreadingModel = mViewer->getThreadingModel();
    mGlMaxTextureImageUnits = identifyOp->getMaxTextureImageUnits();

    mViewer->getEventQueue()->getCurrentEventState()->setWindowRectangle(
        0, 0, graphicsWindow->getTraits()->width, graphicsWindow->getTraits()->height);
}

bool OMW::Engine::createVulkanWindow(std::uint32_t flags, int posX, int posY, Settings::RendererEntry entry)
{
#ifdef OPENMW_USE_VULKAN
    const int width = Settings::video().mResolutionX;
    const int height = Settings::video().mResolutionY;
    const bool ownsWindow = mWindow == nullptr;

    if (!mRendererRequest.mHeadless && ownsWindow)
    {
        mWindow = SDL_CreateWindow("OpenMW", posX, posY, width, height, flags);
        if (mWindow == nullptr)
        {
            Diagnostics::runtime().mRendererReason = SDL_GetError();
            Log(Debug::Warning) << "No Vulkan window: " << SDL_GetError();
            return false;
        }

        // The window takes the requested physical resolution.
        int w = 0, h = 0;
        SDL_GetWindowSize(mWindow, &w, &h);
        int dw = 0, dh = 0;
        SDL_Vulkan_GetDrawableSize(mWindow, &dw, &dh);
        if (dw != w || dh != h)
            SDL_SetWindowSize(mWindow, width / (dw / w), height / (dh / h));

        setWindowIcon();
    }

    int drawableWidth = width;
    int drawableHeight = height;
    if (mWindow != nullptr)
        SDL_Vulkan_GetDrawableSize(mWindow, &drawableWidth, &drawableHeight);

    MWRender::Clockwork::RendererOptions options;
    options.mCachePath = mCfgMgr.getCachePath() / "spirv";
    options.mWindow = mWindow;
    options.mVsync = Settings::video().mVsyncMode;
    options.mWidth = static_cast<std::uint32_t>(drawableWidth);
    options.mHeight = static_cast<std::uint32_t>(drawableHeight);
    options.mValidation = mRendererRequest.mValidation;
    options.mProfile = mRendererRequest.mProfile;
    options.mFullDiagnostics = mRendererRequest.mFullDiagnostics;
#ifndef NDEBUG
    if (!options.mValidation.any())
        options.mValidation.mCore = true;
    options.mFullDiagnostics = true;
#endif

    options.mEntry = entry;
    mRendererStatus.mActual = Settings::rendererEntryName(entry);
    mRendererStatus.mReason = Diagnostics::runtime().mRendererReason;
    options.mStatusPath = mCfgMgr.getLogPath() / "renderer.status";
    options.mStatus = mRendererStatus;
    Settings::writeRendererStatus(options.mStatusPath, mRendererStatus);
    Diagnostics::runtime().mFallbackChain.emplace_back(Settings::rendererEntryName(entry));
    mClockwork = MWRender::Clockwork::Renderer::create(options);
    if (mClockwork == nullptr)
    {
        if (ownsWindow && mWindow != nullptr)
        {
            SDL_DestroyWindow(mWindow);
            mWindow = nullptr;
        }
        return false;
    }
    mRendererEntry = entry;
    // The shader dialect follows the entry.
    Diagnostics::runtime().mRendererEntry = Settings::rendererEntryName(entry);
    mClockwork->describe(Diagnostics::runtime());
    Settings::entryProbe(Settings::video().mRenderer.get(), entry, &mClockwork->device().instance());
    // Classic also stores the count the window took.
    const int samples = static_cast<int>(mClockwork->device().caps().mSamples);
    if (Settings::video().mAntialiasing > samples)
        Settings::video().mAntialiasing.set(samples);

    // Classic shaders size their unit budget.
    mGlMaxTextureImageUnits = 32;
    SceneUtil::setGLExtensions(nullptr);
    mViewer->setThreadingModel(osgViewer::ViewerBase::SingleThreaded);
    mViewer->getCamera()->setViewport(0, 0, drawableWidth, drawableHeight);
    mViewer->getEventQueue()->getCurrentEventState()->setWindowRectangle(0, 0, drawableWidth, drawableHeight);
    Log(Debug::Info) << "Renderer " << Settings::rendererEntryName(mRendererEntry) << " on "
                     << mClockwork->device().describe();
    return true;
#else
    Diagnostics::runtime().mRendererReason = "This build has no Vulkan renderer";
    Log(Debug::Warning) << "This build has no Vulkan renderer, using opengl";
    Diagnostics::runtime().mFallbackChain.emplace_back(Settings::rendererEntryName(entry));
    return false;
#endif
}

void OMW::Engine::refreshVulkanWindow()
{
#ifdef OPENMW_USE_VULKAN
    // The viewer stops at a missing context.
    mViewer->setDone(false);
    osgGA::EventQueue::Events events;
    mViewer->getEventQueue()->takeEvents(events);

    // The handlers get what the OpenGL event traversal gives them.
    osg::Stats* const stats = mViewer->getViewerStats();
    const bool timed = stats->collectStats("event");
    const double begin = timed ? mViewer->elapsedTime() : 0;
    for (const osg::ref_ptr<osgGA::Event>& event : events)
    {
        osgGA::GUIEventAdapter* const adapter = event->asGUIEventAdapter();
        if (adapter == nullptr)
            continue;
        for (const osg::ref_ptr<osgGA::EventHandler>& handler : mViewer->getEventHandlers())
        {
            auto* const gui = dynamic_cast<osgGA::GUIEventHandler*>(handler.get());
            if (gui != nullptr && gui->handle(*adapter, *mViewer))
                adapter->setHandled(true);
        }
    }
    if (timed)
    {
        const double end = mViewer->elapsedTime();
        const unsigned frame = mViewer->getFrameStamp()->getFrameNumber();
        stats->setAttribute(frame, "Event traversal begin time", begin);
        stats->setAttribute(frame, "Event traversal end time", end);
        stats->setAttribute(frame, "Event traversal time taken", end - begin);
    }

    // A headless surface follows the resolution settings.
    int width = Settings::video().mResolutionX;
    int height = Settings::video().mResolutionY;
    if (mWindow != nullptr)
    {
        SDL_Vulkan_GetDrawableSize(mWindow, &width, &height);
        // The pacing takes its period from the output.
        SDL_DisplayMode mode{};
        if ((mViewer->getFrameStamp()->getFrameNumber() & 63) == 0
            && SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(mWindow), &mode) == 0)
            mClockwork->setRefreshRate(mode.refresh_rate);
    }
    osg::Viewport* const viewport = mViewer->getCamera()->getViewport();
    if (width <= 0 || height <= 0 || (viewport->width() == width && viewport->height() == height))
        return;

    viewport->setViewport(0, 0, width, height);
    mViewer->getEventQueue()->getCurrentEventState()->setWindowRectangle(0, 0, width, height);
    mClockwork->resize(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
#endif
}

void OMW::Engine::requestRenderer(Settings::RendererEntry entry, int device)
{
    mRendererSwitches.request(RendererSwitch{ entry, device });
}

void OMW::Engine::dropStats()
{
    if (mProfiler != nullptr)
        mViewer->removeEventHandler(mProfiler);
    if (mResourceStats != nullptr)
        mViewer->removeEventHandler(mResourceStats);
    mProfiler = nullptr;
    mResourceStats = nullptr;
}

void OMW::Engine::resetStats(bool ownScene, int level, int detail, std::size_t page)
{
    mProfiler = new Resource::Profiler(mStatsOffline, *mVFS, ownScene);
    initStatsHandler(*mProfiler);
    mViewer->addEventHandler(mProfiler);
    mResourceStats = new Resource::StatsHandler(mStatsOffline, *mVFS, ownScene);
    mViewer->addEventHandler(mResourceStats);

    pressHandler(*mProfiler, *mViewer, osgGA::GUIEventAdapter::KEY_F3, level);
    if (!ownScene)
        pressHandler(*mProfiler, *mViewer, osgGA::GUIEventAdapter::KEY_F3, detail);
    pressHandler(*mResourceStats, *mViewer, osgGA::GUIEventAdapter::KEY_F4, page);
}

void OMW::Engine::switchRenderer()
{
    const RendererSwitch target = mRendererSwitches.take();
    const bool recovering = mRendererSwitches.recovering();
    if (Stereo::getStereo())
    {
        Diagnostics::runtime().mRendererReason = "Stereo blocks renderer switching";
        mWindowManager->rendererReady();
        return;
    }

    MWRender::CaptureManager& capture = mWorld->getRenderingManager()->getCaptureManager();
    capture.stopTrace();
    if (mScreenCaptureOperation != nullptr)
        mScreenCaptureOperation->stop();
    mViewer->stopThreading();
#ifdef OPENMW_USE_VULKAN
    if (mClockwork != nullptr)
        mClockwork->quiesce();
#endif
    mWorkQueue->waitIdle();

    SDL_Window* const oldWindow = mWindow;
    int oldX = SDL_WINDOWPOS_UNDEFINED;
    int oldY = SDL_WINDOWPOS_UNDEFINED;
    bool oldWindowed = false;
    if (oldWindow != nullptr)
    {
        SDL_GetWindowPosition(oldWindow, &oldX, &oldY);
        oldWindowed = (SDL_GetWindowFlags(oldWindow) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) == 0;
    }
    const int oldSamples = Settings::video().mAntialiasing;
    const RendererRequest oldRequest = mRendererRequest;
    // The file holds the running renderer's own outcome.
    const Settings::RendererStatus oldStatus = Settings::readRendererStatus(mCfgMgr.getLogPath() / "renderer.status");
    const Settings::RendererEntry oldEntry = mRendererEntry;
    const Diagnostics::Runtime oldRuntime = Diagnostics::runtime();
    const int oldUnits = mGlMaxTextureImageUnits;
    const bool oldReverse = SceneUtil::AutoDepth::isReversed();
    const GLenum oldDepthFormat = SceneUtil::AutoDepth::depthInternalFormat();
    const double oldReferenceTime = mViewer->getFrameStamp()->getReferenceTime();
    const osgViewer::ViewerBase::ThreadingModel oldThreading = mViewer->getThreadingModel();
    const osgViewer::ViewerBase::ThreadingModel oldOpenGLThreading = mOpenGLThreadingModel;
    const int statsLevel = mProfiler == nullptr ? 0 : mProfiler->level();
    const int statsDetail = mProfiler == nullptr ? 0 : mProfiler->detail();
    const std::size_t statsPage = mResourceStats == nullptr ? 0 : mResourceStats->page();
    osg::ref_ptr<osg::GraphicsContext> oldContext = mViewer->getCamera()->getGraphicsContext();
    osg::ref_ptr<osg::GLExtensions> oldActiveExtensions;
    if (SceneUtil::glExtensionsReady())
        oldActiveExtensions = &SceneUtil::getGLExtensions();
    MWRender::RenderingManager* const rendering = mWorld->getRenderingManager();
#ifdef OPENMW_USE_VULKAN
    if (mClockwork != nullptr && rendering->getGpuScene() != nullptr)
    {
        try
        {
            rendering->getGpuScene()->setEnabled(false);
        }
        catch (const std::exception& error)
        {
            rendering->getGpuScene()->setEnabled(true);
            Diagnostics::runtime().mRendererReason = error.what();
            mViewer->startThreading();
            mWindowManager->rendererReady();
            return;
        }
    }
    std::unique_ptr<MWRender::Clockwork::Renderer> oldClockwork = std::move(mClockwork);
    const bool serialVulkan = oldClockwork != nullptr && target.mEntry != Settings::RendererEntry::OpenGL;
    if (serialVulkan)
    {
        rendering->detachClockwork();
        oldClockwork->stop();
        oldClockwork.reset();
    }
#endif

    mWindow = nullptr;
    mRendererRequest.mEntry = target.mEntry;
    mRendererSwitches.open(target);
    mRendererStatus = {};
    Diagnostics::runtime().mRendererReason.clear();
    Diagnostics::runtime().mFallbackChain.clear();
    mViewer->setDone(false);
    bool created = false;
    try
    {
        createWindow(true);
        created = true;
    }
    catch (const std::exception& error)
    {
        Diagnostics::runtime().mRendererReason = error.what();
    }
    mViewer->setReferenceTime(oldReferenceTime);
    mViewer->stopThreading();

    if (mRendererStatus.mActual == "opengl")
    {
        mRendererEntry = Settings::RendererEntry::OpenGL;
        Diagnostics::runtime().mRendererEntry = "opengl";
    }
    const bool hasOutput = target.mEntry == Settings::RendererEntry::OpenGL ? mWindow != nullptr
#ifdef OPENMW_USE_VULKAN
                                                                            : mClockwork != nullptr;
#else
                                                                            : false;
#endif
    created = created && hasOutput && mRendererStatus.mActual == Settings::rendererEntryName(target.mEntry);
    if (!created)
    {
        const std::string reason = Diagnostics::runtime().mRendererReason;
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            mClockwork->stop();
            mClockwork.reset();
        }
#endif
        osg::ref_ptr<osg::GraphicsContext> context = mViewer->getCamera()->getGraphicsContext();
        if (context != nullptr && context != oldContext)
            SceneUtil::closeContext(*context);
        context = nullptr;
        if (mWindow != nullptr)
            SDL_DestroyWindow(mWindow);
        mViewer->getCamera()->setGraphicsContext(oldContext);
        mWindow = oldWindow;
#ifdef OPENMW_USE_VULKAN
        if (!serialVulkan)
        {
            mClockwork = std::move(oldClockwork);
            if (rendering->getGpuScene() != nullptr)
                rendering->getGpuScene()->setEnabled(true);
        }
#endif
        SceneUtil::setGLExtensions(oldActiveExtensions.get());
        mRendererRequest = oldRequest;
        mRendererStatus = oldStatus;
        mRendererEntry = oldEntry;
        mGlMaxTextureImageUnits = oldUnits;
        mOpenGLThreadingModel = oldOpenGLThreading;
        mViewer->setThreadingModel(oldThreading);
        SceneUtil::AutoDepth::setReversed(oldReverse);
        SceneUtil::AutoDepth::setDepthFormat(oldDepthFormat);
        Diagnostics::runtime() = oldRuntime;
        Diagnostics::runtime().mRendererReason = reason;
        mRendererSwitches.restore();
        Settings::video().mAntialiasing.set(oldSamples);
        Settings::Manager::resetPendingChanges(
            { { "Video", "renderer" }, { "Video", "vulkan device" }, { "Video", "antialiasing" } });
#ifdef OPENMW_USE_VULKAN
        if (serialVulkan)
        {
            bool restored = false;
            try
            {
                restored = createVulkanWindow(0, oldX, oldY, oldEntry);
            }
            catch (const std::exception& error)
            {
                Log(Debug::Error) << "Renderer rollback failed: " << error.what();
            }
            if (!restored)
            {
                if (mClockwork != nullptr)
                {
                    mClockwork->stop();
                    mClockwork.reset();
                }
                SDL_Window* const rollbackWindow = mWindow;
                mWindow = nullptr;
                mRendererSwitches.recoverTo(RendererSwitch{ Settings::RendererEntry::OpenGL, -1 });
                switchRenderer();
                if (mWindow != nullptr)
                    SDL_DestroyWindow(rollbackWindow);
                else
                {
                    mWindow = rollbackWindow;
                    mRendererEntry = Settings::RendererEntry::OpenGL;
                    mViewer->setDone(true);
                }
                return;
            }
            rendering->setClockwork(mClockwork.get());
            mClockwork->setStats(mProfiler.get(), mResourceStats.get(), &rendering->getCaptureManager().blackBox());
            rendering->prepareMaterials(mResDir / "shaders", *mWindowManager->getLoadingScreen());
            mRendererStatus = oldStatus;
            Diagnostics::runtime() = oldRuntime;
            Diagnostics::runtime().mRendererReason = reason;
        }
#endif
        Settings::writeRendererStatus(mCfgMgr.getLogPath() / "renderer.status", oldStatus);
        mViewer->startThreading();
        if (!recovering)
            mWindowManager->rendererReady();
        else if (!mRendererSwitches.stepDown())
            mStateManager->requestQuit();
        return;
    }

    if (target.mEntry == Settings::RendererEntry::OpenGL)
    {
        mRendererEntry = target.mEntry;
        Diagnostics::runtime().mRendererEntry = "opengl";
    }
    osg::ref_ptr<osg::GraphicsContext> newContext
        = target.mEntry == Settings::RendererEntry::OpenGL ? mViewer->getCamera()->getGraphicsContext() : nullptr;

    if (oldContext != nullptr)
    {
        oldContext->makeCurrent();
        rendering->releaseContext(oldContext->getState());
        mViewer->getSceneData()->releaseGLObjects(oldContext->getState());
        osgViewer::Viewer::Cameras cameras;
        mViewer->getCameras(cameras);
        for (osg::Camera* camera : cameras)
            camera->releaseGLObjects(oldContext->getState());
    }
    dropStats();
    if (oldContext != nullptr)
        osg::flushAllDeletedGLObjects(oldContext->getState()->getContextID());
    rendering->detachClockwork();
#ifdef OPENMW_USE_VULKAN
    if (oldClockwork != nullptr)
    {
        oldClockwork->stop();
        oldClockwork.reset();
    }
#endif
    if (oldContext != nullptr)
    {
        oldContext->releaseContext();
        SceneUtil::closeContext(*oldContext);
    }
    oldContext = nullptr;
    oldActiveExtensions = nullptr;
    mViewer->getCamera()->setGraphicsContext(newContext);
    if (newContext != nullptr)
        newContext->makeCurrent();
    else
        mViewer->setDone(false);

    mWindowManager->setWindow(mWindow);
    mInputManager->setWindow(mWindow);
    if (mWindow != nullptr && oldWindowed)
        SDL_SetWindowPosition(mWindow, oldX, oldY);
    if (oldWindow != nullptr)
        SDL_DestroyWindow(oldWindow);
    if (mWindow != nullptr)
    {
        Uint32 fullscreen = 0;
        const Settings::WindowMode windowMode = Settings::video().mWindowMode;
        if (windowMode == Settings::WindowMode::Fullscreen)
            fullscreen = SDL_WINDOW_FULLSCREEN;
        else if (windowMode == Settings::WindowMode::WindowedFullscreen)
            fullscreen = SDL_WINDOW_FULLSCREEN_DESKTOP;
        if (SDL_SetWindowFullscreen(mWindow, fullscreen) != 0)
            Log(Debug::Error) << "Failed to restore fullscreen: " << SDL_GetError();
        SDL_ShowWindow(mWindow);
    }

    mResourceSystem->getSceneManager()->getShaderManager().setMaxTextureUnits(mGlMaxTextureImageUnits);
    resetStats(target.mEntry == Settings::RendererEntry::OpenGL, statsLevel, statsDetail, statsPage);
    if (newContext != nullptr)
        newContext->releaseContext();
    mRendererSwitches.leave(oldEntry);
#ifdef OPENMW_USE_VULKAN
    rendering->setClockwork(mClockwork.get());
    if (mClockwork != nullptr)
    {
        mClockwork->setStats(mProfiler.get(), mResourceStats.get(), &rendering->getCaptureManager().blackBox());
        try
        {
            rendering->prepareMaterials(mResDir / "shaders", *mWindowManager->getLoadingScreen());
        }
        catch (const MWRender::Clockwork::PreparationError& error)
        {
            if (!mRendererSwitches.fail(error))
                throw;
            switchRenderer();
            return;
        }
    }
#endif
    if (target.mEntry == Settings::RendererEntry::OpenGL)
        rendering->refreshRenderer();
    mViewer->startThreading();
    mRendererSwitches.restore();
    if (std::string failure = mRendererSwitches.present(target); !failure.empty())
        Diagnostics::runtime().mRendererReason = std::move(failure);
}

void OMW::Engine::finishRenderer()
{
    if (!mRendererSwitches.finish())
        return;
    Settings::Manager::saveUser(mCfgMgr.getUserConfigPath() / "settings.cfg");
    Settings::Manager::resetPendingChanges(
        { { "Video", "renderer" }, { "Video", "vulkan device" }, { "Video", "antialiasing" } });
    mWindowManager->rendererReady();
}

void OMW::Engine::setWindowIcon()
{
    std::ifstream windowIconStream;
    const auto windowIcon = mResDir / "openmw.png";
    windowIconStream.open(windowIcon, std::ios_base::in | std::ios_base::binary);
    if (windowIconStream.fail())
        Log(Debug::Error) << "Error: Failed to open " << windowIcon;
    osgDB::ReaderWriter* reader = osgDB::Registry::instance()->getReaderWriterForExtension("png");
    if (!reader)
    {
        Log(Debug::Error) << "Error: Failed to read window icon, no png readerwriter found";
        return;
    }
    osgDB::ReaderWriter::ReadResult result = reader->readImage(windowIconStream);
    if (!result.success())
        Log(Debug::Error) << "Error: Failed to read " << windowIcon << ": " << result.message() << " code "
                          << result.status();
    else
    {
        osg::ref_ptr<osg::Image> image = result.getImage();
        auto surface = SDLUtil::imageToSurface(image, true);
        SDL_SetWindowIcon(mWindow, surface.get());
    }
}

void OMW::Engine::prepareEngine()
{
    mStateManager = std::make_unique<MWState::StateManager>(mCfgMgr.getUserDataPath() / "saves", mContentFiles);
    mEnvironment.setStateManager(*mStateManager);

    bool stereoEnabled = Settings::stereo().mStereoEnabled || osg::DisplaySettings::instance().get()->getStereo();
#ifdef OPENMW_USE_VULKAN
    if (stereoEnabled && mRendererRequest.mEntry != Settings::RendererEntry::OpenGL)
    {
        Log(Debug::Warning) << "Stereo needs the opengl renderer, rendering one view";
        stereoEnabled = false;
    }
#endif
    mStereoManager = std::make_unique<Stereo::Manager>(
        mViewer, stereoEnabled, Settings::camera().mNearClip, Settings::camera().mViewingDistance);

    osg::ref_ptr<osg::Group> rootNode(new osg::Group);
    mViewer->setSceneData(rootNode);

    if (mStartupScreen) mStartupScreen->setStage(L"Creating graphics window");
    createWindow();

    mVFS = std::make_unique<VFS::Manager>();

    if (mStartupScreen) mStartupScreen->setStage(L"Indexing mod files and archives");
    VFS::registerArchives(mVFS.get(), mFileCollections, mArchives, true, &mEncoder.get()->getStatelessEncoder());

    if (mStartupScreen) mStartupScreen->setStage(L"Preparing resources and scripting");
    mResourceSystem = std::make_unique<Resource::ResourceSystem>(
        mVFS.get(), Settings::cells().mCacheExpiryDelay, &mEncoder.get()->getStatelessEncoder());
    mResourceSystem->getSceneManager()->getShaderManager().setMaxTextureUnits(mGlMaxTextureImageUnits);
    // The GUI builds shaders first.
    Shader::ShaderManager::DefineMap shaderGlobals
        = { { "glslVersion", Diagnostics::runtime().mRendererEntry == "opengl" ? "120" : "450" } };
    mResourceSystem->getSceneManager()->getShaderManager().setGlobalDefines(shaderGlobals);
    mResourceSystem->getSceneManager()->setUnRefImageDataAfterApply(
        false); // keep to Off for now to allow better state sharing
    mResourceSystem->getSceneManager()->setFilterSettings(Settings::general().mTextureMagFilter,
        Settings::general().mTextureMinFilter, Settings::general().mTextureMipmap,
        static_cast<float>(Settings::general().mAnisotropy));
    mEnvironment.setResourceSystem(*mResourceSystem);

    mWorkQueue = std::make_shared<SceneUtil::WorkQueue>(Settings::cells().mPreloadNumThreads);
    const bool nativeJobsEnabled = Settings::general().mNativeJobsEnabled && Misc::useNativeJobs();
    const std::size_t nativeJobThreads
        = nativeJobsEnabled ? static_cast<std::size_t>(Settings::general().mNativeJobsThreads) : 0;
    mNativeJobPool = std::make_unique<Misc::NativeJobPool>(nativeJobThreads,
        static_cast<std::size_t>(Settings::general().mNativeJobsMinimumItems));
    mEnvironment.setNativeJobPool(*mNativeJobPool);
    Log(Debug::Info) << "Native gameplay jobs: " << mNativeJobPool->workerCount()
                     << " workers, minimum " << mNativeJobPool->minimumItemsPerTask() << " items per task";
    mUnrefQueue = std::make_unique<SceneUtil::UnrefQueue>();

    mScreenCaptureOperation = new SceneUtil::AsyncScreenCaptureOperation(mWorkQueue,
        new SceneUtil::WriteScreenshotToFileOperation(mCfgMgr.getScreenshotPath(),
            Settings::general().mScreenshotFormat,
            Settings::general().mNotifyOnSavedScreenshot ? std::function<void(std::string)>(ScreenCaptureMessageBox{})
                                                         : std::function<void(std::string)>(IgnoreString{})));

    mScreenCaptureHandler = new osgViewer::ScreenCaptureHandler(mScreenCaptureOperation);

    mViewer->addEventHandler(mScreenCaptureHandler);

    mL10nManager = std::make_unique<L10n::Manager>(mVFS.get());
    mL10nManager->setPreferredLocales(Settings::general().mPreferredLocales, Settings::general().mGmstOverridesL10n);
    mEnvironment.setL10nManager(*mL10nManager);

    mLuaManager = std::make_unique<MWLua::LuaManager>(mVFS.get(), mResDir / "lua_libs");
    mEnvironment.setLuaManager(*mLuaManager);

    // Create input and UI first to set up a bootstrapping environment for
    // showing a loading screen and keeping the window responsive while doing so

    const auto keybinderUser = mCfgMgr.getUserConfigPath() / "input_v3.xml";
    bool keybinderUserExists = std::filesystem::exists(keybinderUser);
    if (!keybinderUserExists)
    {
        const auto input2 = (mCfgMgr.getUserConfigPath() / "input_v2.xml");
        if (std::filesystem::exists(input2))
        {
            keybinderUserExists = std::filesystem::copy_file(input2, keybinderUser);
            Log(Debug::Info) << "Loading keybindings file: " << keybinderUser;
        }
    }
    else
        Log(Debug::Info) << "Loading keybindings file: " << keybinderUser;

    const auto userdefault = mCfgMgr.getUserConfigPath() / "gamecontrollerdb.txt";
    const auto localdefault = mCfgMgr.getLocalPath() / "gamecontrollerdb.txt";

    std::filesystem::path userGameControllerdb;
    if (std::filesystem::exists(userdefault))
        userGameControllerdb = userdefault;

    std::filesystem::path gameControllerdb;
    if (std::filesystem::exists(localdefault))
        gameControllerdb = localdefault;
    else if (!mCfgMgr.getGlobalPath().empty())
    {
        const auto globaldefault = mCfgMgr.getGlobalPath() / "gamecontrollerdb.txt";
        if (std::filesystem::exists(globaldefault))
            gameControllerdb = globaldefault;
    }
    // else if it doesn't exist, pass in an empty path

    // gui needs our shaders path before everything else
    mResourceSystem->getSceneManager()->setShaderPath(mResDir / "shaders");
#ifdef OPENMW_USE_VULKAN
    if (mClockwork != nullptr)
    {
        Shader::ShaderManager& shaders = mResourceSystem->getSceneManager()->getShaderManager();
        shaders.setSpirvCache(mClockwork->sceneDevice().mCachePath);
        mClockwork->setGuiShaders(&shaders);
    }
#endif

    osg::ref_ptr<osg::Group> guiRoot = new osg::Group;
    guiRoot->setName("GUI Root");
    guiRoot->setNodeMask(MWRender::Mask_GUI);
    mStereoManager->disableStereoForNode(guiRoot);
    rootNode->addChild(guiRoot);

    if (mStartupScreen) mStartupScreen->setStage(L"Creating the user interface");
    // Draws the startup videos and loading screen.
#ifdef OPENMW_USE_VULKAN
    auto engineFrame = [this] {
        if (mClockwork == nullptr)
            return false;
        if (!mClockwork->frame(*mViewer, MWRender::Clockwork::FrameKind::Loading))
            mStateManager->requestQuit();
        return true;
    };
#else
    auto engineFrame = [] { return false; };
#endif
    mWindowManager = std::make_unique<MWGui::WindowManager>(
        mWindow, mViewer, guiRoot, mResourceSystem.get(), mWorkQueue, mCfgMgr.getLogPath(), mScriptConsoleMode,
        mTranslationDataStorage, mEncoding, mExportFonts, Version::getOpenmwVersionDescription(), mCfgMgr,
        [this](Settings::RendererEntry entry, int device) { requestRenderer(entry, device); }, engineFrame);
    mEnvironment.setWindowManager(*mWindowManager);

    auto takeScreenshot = [this] {
        // The Vulkan entries have no GL context to read.
        MWRender::RenderingManager* const rendering = MWBase::Environment::get().getWorld()->getRenderingManager();
        if (rendering != nullptr && Diagnostics::runtime().mRendererEntry != "opengl")
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            osg::ref_ptr<osg::Image> withGui = new osg::Image;
            rendering->screenshot(image, 0, 0, withGui);
            const osg::Image& shot = withGui->data() != nullptr ? *withGui : *image;
            if (shot.data() != nullptr)
                (*mScreenCaptureOperation)(shot, 0);
            return;
        }
        mScreenCaptureHandler->setFramesToCapture(1);
        mScreenCaptureHandler->captureNextFrame(*mViewer);
    };
    mInputManager = std::make_unique<MWInput::InputManager>(mWindow,
        std::make_unique<SDLUtil::InputWrapper>(mWindow, mViewer, mGrab), takeScreenshot, keybinderUser,
        keybinderUserExists, userGameControllerdb, gameControllerdb);
    mEnvironment.setInputManager(*mInputManager);

    if (mStartupScreen) mStartupScreen->setStage(L"Initializing sound and world");
    // Create sound system
    mSoundManager = std::make_unique<MWSound::SoundManager>(mVFS.get(), mUseSound);
    mEnvironment.setSoundManager(*mSoundManager);

    // Create the world
    mWorld = std::make_unique<MWWorld::World>(
        mResourceSystem.get(), mActivationDistanceOverride, mCellName, mCfgMgr.getUserDataPath());
    mEnvironment.setWorld(*mWorld);
    mEnvironment.setWorldModel(mWorld->getWorldModel());
    mEnvironment.setESMStore(mWorld->getStore());

    const MWWorld::Store<ESM::GameSetting>* gmst = &mWorld->getStore().get<ESM::GameSetting>();
    mL10nManager->setGmstLoader([gmst, misses = std::set<std::string, Misc::StringUtils::CiComp>()](
                                    std::string_view gmstName) mutable -> const std::string* {
        const ESM::GameSetting* res = gmst->search(gmstName);
        if (res && res->mValue.getType() == ESM::VT_String)
            return &res->mValue.getString();
        if (misses.emplace(gmstName).second)
            Log(Debug::Error) << "GMST " << gmstName << " not found";
        return nullptr;
    });

    mWindowManager->setStore(mWorld->getStore());

    if (mStartupScreen) mStartupScreen->setStage(L"Preparing translations and game systems");
    // Load translation data
    mTranslationDataStorage.setEncoder(mEncoder.get());
    for (auto& mContentFile : mContentFiles)
        mTranslationDataStorage.loadTranslationData(mFileCollections, mContentFile);

    Compiler::registerExtensions(mExtensions);

    // Create script system
    mScriptContext = std::make_unique<MWScript::CompilerContext>(MWScript::CompilerContext::Type_Full);
    mScriptContext->setExtensions(&mExtensions);

    mScriptManager = std::make_unique<MWScript::ScriptManager>(mWorld->getStore(), *mScriptContext, mWarningsMode);
    mEnvironment.setScriptManager(*mScriptManager);

    // Create game mechanics system
    mMechanicsManager = std::make_unique<MWMechanics::MechanicsManager>();
    mEnvironment.setMechanicsManager(*mMechanicsManager);

    // Create dialog system
    mJournal = std::make_unique<MWDialogue::Journal>();
    mEnvironment.setJournal(*mJournal);

    mDialogueManager = std::make_unique<MWDialogue::DialogueManager>(mExtensions, mTranslationDataStorage);
    mEnvironment.setDialogueManager(*mDialogueManager);

    if (mStartupScreen) mStartupScreen->setStage(L"Initializing mod scripts");
    mLuaManager->loadPermanentStorage(mCfgMgr.getUserConfigPath());
    mLuaManager->initPreLoad();

    Loading::Listener* listener = MWBase::Environment::get().getWindowManager()->getLoadingScreen();
    Loading::AsyncListener asyncListener(*listener);
    auto dataLoading = std::async(std::launch::async,
        [&] { mWorld->loadData(mFileCollections, mContentFiles, mGroundcoverFiles, mEncoder.get(), &asyncListener); });

    if (!mSkipMenu)
    {
        std::string_view logo = Fallback::Map::getString("Movies_Company_Logo");
        if (!logo.empty())
        {
            if (mStartupScreen) mStartupScreen->finish();
            mWindowManager->playVideo(logo, true);
        }
    }

    listener->loadingOn();
    listener->setProgressRange(1);
    listener->increaseProgress(0); // Draw without inventing completed loading work.
    if (mStartupScreen) mStartupScreen->finish();
    {
        using namespace std::chrono_literals;
        while (dataLoading.wait_for(50ms) != std::future_status::ready)
        {
            asyncListener.update();
            // Keep the window responsive while the loading reports no progress.
            listener->increaseProgress(0);
        }
        dataLoading.get();
    }
    mSoundManager->warmStoreSounds();
    listener->loadingOff();

    const auto startupPhase = [](std::string_view name, const auto& work) {
        Diagnostics::Loading::Metrics metrics;
        Diagnostics::Loading::Session session(metrics);
        const auto begin = Diagnostics::Loading::Clock::now();
        Log(Debug::Info) << "Startup phase begin: " << name;
        work();
        Log(Debug::Info) << "Startup phase complete: " << name << " elapsedMs="
            << Diagnostics::Loading::milliseconds(Diagnostics::Loading::Clock::now() - begin) << metrics;
    };
    startupPhase("world initialization", [&] {
        mWorld->init(mMaxRecastLogLevel, mViewer, std::move(rootNode), mWorkQueue, *mUnrefQueue,
            mCfgMgr.getUserConfigPath() / "location-rendering.yaml");
    });
#ifdef OPENMW_USE_VULKAN
    mWorld->getRenderingManager()->setClockwork(mClockwork.get());
    startupPhase("native materials", [&] {
        mWorld->getRenderingManager()->prepareMaterials(mResDir / "shaders", *listener);
    });
#endif
    startupPhase("capture setup", [&] { armCapture(); });
    mEnvironment.setWorldScene(mWorld->getWorldScene());
    startupPhase("player setup", [&] { mWorld->setupPlayer(); });
    mWorld->setRandomSeed(mRandomSeed);
    startupPhase("interface initialization", [&] { mWindowManager->initUI(); });
    startupPhase("Lua post-load initialization", [&] { mLuaManager->initPostLoad(); });

    // scripts
    if (mCompileAll)
    {
        std::pair<int, int> result = mScriptManager->compileAll();
        if (result.first)
            Log(Debug::Info) << "compiled " << result.second << " of " << result.first << " scripts ("
                             << 100 * static_cast<double>(result.second) / result.first << "%)";
    }
    if (mCompileAllDialogue)
    {
        std::pair<int, int> result = MWDialogue::ScriptTest::compileAll(&mExtensions, mWarningsMode);
        if (result.first)
            Log(Debug::Info) << "compiled " << result.second << " of " << result.first << " dialogue scripts ("
                             << 100 * static_cast<double>(result.second) / result.first << "%)";
    }

    // starts a separate lua thread if "lua num threads" > 0
    mFrameStats = std::make_unique<OsgFrameStats>(mViewer->getViewerStats());
    mLuaWorker = std::make_unique<MWLua::Worker>(*mLuaManager);
}

// Initialise and enter main loop.
void OMW::Engine::go()
{
    assert(!mContentFiles.empty());

    Diagnostics::setThreadClass(Diagnostics::ScopeThread::Main);
    Diagnostics::nameThread("main");

    Log(Debug::Info) << "OSG version: " << osgGetVersion();
    SDL_version sdlVersion;
    SDL_GetVersion(&sdlVersion);
    Log(Debug::Info) << "SDL version: " << (int)sdlVersion.major << "." << (int)sdlVersion.minor << "."
                     << (int)sdlVersion.patch;

    Misc::Rng::init(mRandomSeed);

    Settings::ShaderManager::get().load(mCfgMgr.getUserConfigPath() / "shaders.yaml");

    MWClass::registerClasses();

    // Create encoder
    mEncoder = std::make_unique<ToUTF8::Utf8Encoder>(mEncoding);

    // Setup viewer
    mViewer = new osgViewer::Viewer;
    mViewer->getCamera()->getOrCreateStateSet()->removeAttribute(osg::StateAttribute::MATERIAL);
    SceneUtil::disableFFPStateForRenderer(static_cast<osgViewer::Renderer*>(mViewer->getCamera()->getRenderer()));
    mViewer->setReleaseContextAtEndOfFrameHint(false);

    // Do not try to outsmart the OS thread scheduler (see bug #4785).
    mViewer->setUseConfigureAffinity(false);

    mEnvironment.setFrameRateLimit(Settings::video().mFramerateLimit);

    prepareEngine();

#ifdef _WIN32
    const auto* statsFile = _wgetenv(L"OPENMW_OSG_STATS_FILE");
#else
    const auto* statsFile = std::getenv("OPENMW_OSG_STATS_FILE");
#endif

    std::filesystem::path path;
    if (statsFile != nullptr)
        path = statsFile;

    std::ofstream stats;
    if (!path.empty())
    {
        stats.open(path, std::ios_base::out);
        if (stats.is_open())
            Log(Debug::Info) << "OSG stats will be written to: " << path;
        else
            Log(Debug::Warning) << "Failed to open file to write OSG stats \"" << path
                                << "\": " << std::generic_category().message(errno);
    }

    // Setup profiler
    // A Vulkan entry draws both displays itself.
    mStatsOffline = stats.is_open();
    resetStats(mRendererEntry == Settings::RendererEntry::OpenGL, 0, 0, 0);
#ifdef OPENMW_USE_VULKAN
    if (mClockwork != nullptr)
        mClockwork->setStats(
            mProfiler.get(), mResourceStats.get(), &mWorld->getRenderingManager()->getCaptureManager().blackBox());
#endif

    if (stats.is_open())
    {
        Resource::collectStatistics(*mViewer);
        mWorld->getRenderingManager()->getCaptureManager().setScopeStats(true);
    }

    // Start the game
    if (!mSaveGameFile.empty())
    {
        mStateManager->loadGame(mSaveGameFile);
    }
    else if (!mSkipMenu)
    {
        // start in main menu
        mWindowManager->pushGuiMode(MWGui::GM_MainMenu);

        if (mVFS->exists(MWSound::titleMusic))
            mSoundManager->streamMusic(MWSound::titleMusic, MWSound::MusicType::Normal);
        else
            Log(Debug::Warning) << "Title music not found";

        std::string_view logo = Fallback::Map::getString("Movies_Morrowind_Logo");
        if (!logo.empty())
            mWindowManager->playVideo(logo, /*allowSkipping*/ true, /*overrideSounds*/ false);
    }
    else
    {
        mStateManager->newGame(!mNewGame);
    }

    if (!mStartupScript.empty() && mStateManager->getState() == MWState::StateManager::State_Running)
    {
        mWindowManager->executeInConsole(mStartupScript);
    }

    if (mVulkanSkipped && mRendererEntry == Settings::RendererEntry::OpenGL)
        mWindowManager->messageBox("#{OMWEngine:RendererVulkanSkipped}");

    // Start the main rendering loop
    MWWorld::DateTimeManager& timeManager = *mWorld->getTimeManager();
    Misc::FrameRateLimiter frameRateLimiter = Misc::makeFrameRateLimiter(mEnvironment.getFrameRateLimit());
    const std::chrono::steady_clock::duration maxSimulationInterval(std::chrono::milliseconds(200));
    Diagnostics::PostLoad::Monitor postLoadMonitor(Diagnostics::PostLoad::capture(), reportPostLoadHeartbeat);
    if (postLoadMonitor.failed())
        Log(Debug::Warning) << "Post-load diagnostic monitor unavailable; completed-frame timings remain enabled";
    // The viewer reports done without a context.
    while ((mRendererEntry != Settings::RendererEntry::OpenGL || !mViewer->done()) && !mStateManager->hasQuitRequest())
    {
        const double dt = std::chrono::duration_cast<std::chrono::duration<double>>(
                              std::min(frameRateLimiter.getLastFrameDuration(), maxSimulationInterval))
                              .count()
            * timeManager.getSimulationTimeScale();

        {
            Diagnostics::PostLoad::LoopScope postLoadWait(Diagnostics::PostLoad::LoopPhase::Advance);
            mViewer->advance(timeManager.getRenderingSimulationTime());
        }
        Diagnostics::markThreadFrame();

        const unsigned frameNumber = mViewer->getFrameStamp()->getFrameNumber();

        if (!frame(frameNumber, static_cast<float>(dt)))
        {
            Diagnostics::PostLoad::LoopScope postLoadWait(Diagnostics::PostLoad::LoopPhase::HiddenSleep);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        {
            Diagnostics::PostLoad::LoopScope postLoadWait(Diagnostics::PostLoad::LoopPhase::Bookkeeping);
            timeManager.updateIsPaused();
            if (!timeManager.isPaused())
            {
                timeManager.setSimulationTime(timeManager.getSimulationTime() + dt);
                timeManager.setRenderingSimulationTime(timeManager.getRenderingSimulationTime() + dt);
            }

            if (stats)
            {
                // The delay is required because rendering happens in parallel to the main thread and stats from there is
                // available with delay.
                constexpr unsigned statsReportDelay = 3;
                if (frameNumber >= statsReportDelay)
                {
                    // Viewer frame number can be different from frameNumber because of loading screens which render new
                    // frames inside a simulation frame.
                    const unsigned currentFrameNumber = mViewer->getFrameStamp()->getFrameNumber();
                    for (unsigned i = frameNumber; i <= currentFrameNumber; ++i)
                        reportStats(i - statsReportDelay, *mViewer, stats);
                }
            }
        }

        {
            Diagnostics::PostLoad::LoopScope postLoadWait(Diagnostics::PostLoad::LoopPhase::Limiter);
            frameRateLimiter.limit();
        }
    }
    // No more game frames will be submitted. Hide the window before lengthy
    // teardown so asynchronous presenters cannot expose historical frames.
    if (mWindow)
        SDL_HideWindow(mWindow);
    postLoadMonitor.stop();
    if (postLoadMonitor.failed())
        Log(Debug::Warning) << "Post-load diagnostic monitor stopped or unavailable; heartbeat coverage is incomplete";
    Log(Debug::Info) << "Shutdown: game window hidden, joining Lua worker";
    mLuaWorker->join();
    Log(Debug::Info) << "Shutdown: saving settings and Lua storage";

    // Save user settings
    Settings::Manager::saveUser(mCfgMgr.getUserConfigPath() / "settings.cfg");
    Settings::ShaderManager::get().save();
    mLuaManager->savePermanentStorage(mCfgMgr.getUserConfigPath());
    Log(Debug::Info) << "Shutdown: permanent storage saved";
}

void OMW::Engine::armCapture()
{
    MWRender::CaptureManager& capture = mWorld->getRenderingManager()->getCaptureManager();

    MWRender::CaptureEnvironment environment;
    environment.mLogPath = mCfgMgr.getLogPath() / "openmw.log";
    environment.mDirectory = mCapture.mDirectory;
    if (environment.mDirectory.empty())
    {
        const std::string& configured = Settings::diagnostics().mCaptureDirectory;
        environment.mDirectory
            = configured.empty() ? mCfgMgr.getScreenshotPath() : Files::pathFromUnicodeString(configured);
    }
    // The writer creates no directory.
    std::error_code error;
    std::filesystem::create_directories(environment.mDirectory, error);
    if (error)
        Log(Debug::Warning) << "Capture directory " << environment.mDirectory << ": " << error.message();
    environment.mDataDirectories = mDataDirs;
    for (const std::string& file : mContentFiles)
        environment.mContentFiles.push_back(mFileCollections.getPath(file));
    capture.setEnvironment(std::move(environment));
    capture.setExitAfterCapture(mCapture.mExitAfterCapture);

    MWRender::CaptureOptions options;
    options.mNote = mCapture.mNote;
    options.mDeveloperQuality = mCapture.mDeveloperQuality;
    options.mGuiImage = mCapture.mGuiImage;
    if (mCapture.mSnapshot)
    {
        options.mFrame = mCapture.mSnapshotFrame;
        const std::string id = capture.allocateId();
        capture.snapshot(id, options);
        capture.waitForExit(id);
    }
    if (mCapture.mTrace)
    {
        options.mFrame = mCapture.mTraceFrame;
        options.mDeltas = mCapture.mTraceDeltas;
        const std::string id = capture.allocateId();
        capture.trace(id, mCapture.mTraceSeconds, options);
        capture.waitForExit(id);
    }
    if (!mCapture.mDumpDirectory.empty()
        && mWorld->getRenderingManager()->dumpFrames(mCapture.mDumpDirectory, mCapture.mDumpSeconds, mCapture.mDumpRate,
            mCapture.mDumpQuality, mCapture.mDumpGui))
        capture.waitForDump();
}

void OMW::Engine::setCompileAll(bool all)
{
    mCompileAll = all;
}

void OMW::Engine::setCompileAllDialogue(bool all)
{
    mCompileAllDialogue = all;
}

void OMW::Engine::setSoundUsage(bool soundUsage)
{
    mUseSound = soundUsage;
}

void OMW::Engine::setEncoding(const ToUTF8::FromType& encoding)
{
    mEncoding = encoding;
}

void OMW::Engine::setScriptConsoleMode(bool enabled)
{
    mScriptConsoleMode = enabled;
}

void OMW::Engine::setStartupScript(const std::filesystem::path& path)
{
    mStartupScript = path;
}

void OMW::Engine::setActivationDistanceOverride(int distance)
{
    mActivationDistanceOverride = distance;
}

void OMW::Engine::setWarningsMode(int mode)
{
    mWarningsMode = mode;
}

void OMW::Engine::enableFontExport(bool exportFonts)
{
    mExportFonts = exportFonts;
}

void OMW::Engine::setSaveGameFile(const std::filesystem::path& savegame)
{
    mSaveGameFile = savegame;
}

void OMW::Engine::setRandomSeed(unsigned int seed)
{
    mRandomSeed = seed;
}
