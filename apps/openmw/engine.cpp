#include <components/diagnostics/startuptiming.hpp>
#include <components/diagnostics/timing.hpp>
#include <components/diagnostics/postload.hpp>
#include <components/diagnostics/postloadmonitor.hpp>
#include <sstream>
#include "engine.hpp"
#include "startupscreen.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <osg/Stats>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <future>
#include <string_view>
#include <system_error>

#include <osg/BlendFunc>
#include <osg/Geometry>
#include <osg/Stats>
#include <osg/Texture2D>
#include <osg/Timer>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>
#include <osgViewer/Renderer>
#include <osgViewer/ViewerEventHandlers>

#include <SDL.h>

#include <components/debug/debuglog.hpp>
#include <components/debug/gldebug.hpp>

#include <components/misc/framestats.hpp>
#include <components/misc/combinedperformance.hpp>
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
#include <components/sceneutil/occlusionculling.hpp>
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
#include <components/sceneutil/occlusionplanes.hpp>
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

#include "mwbase/luamanager.hpp"
#include "mwmechanics/creaturestats.hpp"
#include "mwmechanics/movement.hpp"
#include "mwrender/camera.hpp"
#include "mwworld/cellstore.hpp"
#include "mwworld/player.hpp"
#include "mwworld/class.hpp"
#include "mwworld/datetimemanager.hpp"
#include "mwworld/worldimp.hpp"

#include "mwrender/objects.hpp"
#include "mwrender/renderingmanager.hpp"
#include "mwrender/vismask.hpp"

#include "mwclass/classes.hpp"

#include "mwdialogue/dialoguemanagerimp.hpp"
#include "mwdialogue/journalimp.hpp"
#include "mwdialogue/scripttest.hpp"

#include "mwmechanics/mechanicsmanagerimp.hpp"

#include "mwstate/statemanagerimp.hpp"

#include "profile.hpp"
#include <components/diagnostics/threadsample.hpp>

namespace
{
    // Only AutoTrace requests these optional viewer attributes. No raw player
    // coordinates or object identifiers are written. One snapshot per viewer
    // frame, after camera update but before Lua can resume on a worker thread.
    struct MotionSample
    {
        const MWWorld::CellStore* mCell = nullptr;
        unsigned int mFrame = 0;
        int mView = 0;
        osg::Vec3d mPlayer;
        osg::Vec3d mCamera;
        float mStep = 0;
        double mYaw = 0;
        double mPitch = 0;
    };

    void reportMotion(osg::Stats& stats, unsigned int frameNumber, float step,
        MWBase::World& world, bool playing, int request)
    {
        static thread_local MotionSample last;
        const auto set = [&](const char* key, double value) { stats.setAttribute(frameNumber, key, value); };
        if (!playing || step <= 0 || request < 0 || !world.getCamera())
        {
            set("Motion valid", 0);
            last = {};
            return;
        }
        const MWWorld::Ptr actor = world.getPlayerPtr();
        if (actor.isEmpty() || !actor.isInCell())
        {
            set("Motion valid", 0);
            last = {};
            return;
        }
        const auto& cam = *world.getCamera();
        const auto mode = cam.getMode();
        if (mode != MWRender::Camera::Mode::FirstPerson && mode != MWRender::Camera::Mode::ThirdPerson)
        {
            set("Motion valid", 0);
            last = {};
            return;
        }
        MotionSample now;
        now.mCell = actor.getCell();
        now.mFrame = frameNumber;
        now.mStep = step;
        now.mView = static_cast<int>(mode);
        const auto& pos = actor.getRefData().getPosition();
        now.mPlayer.set(pos.pos[0], pos.pos[1], pos.pos[2]);
        now.mCamera = cam.getPosition();
        now.mYaw = cam.getYaw();
        now.mPitch = cam.getPitch();
        const double moved = (now.mPlayer - last.mPlayer).length();
        const double shifted = (now.mCamera - last.mCamera).length();
        const bool continuous = last.mCell == now.mCell && last.mFrame + 1 == now.mFrame
            && now.mView == last.mView && !world.getPlayer().wasTeleported()
            && moved <= 128.0 + 8192.0 * step && shifted <= moved + 512.0;
        set("Motion valid", 1);
        set("Motion outside", now.mCell->isExterior() ? 1 : 0);
        set("Motion request", request);
        set("Motion view", now.mView);
        set("Motion step", step);
        set("Motion continuous", continuous ? 1 : 0);
        if (continuous)
        {
            constexpr double pi = 3.14159265358979323846;
            const double yaw = std::remainder(now.mYaw - last.mYaw, 2 * pi);
            // The camera follows the preceding simulation step. Keep that
            // interval distinct from the current update and viewer duration.
            set("Motion interval", last.mStep);
            set("Motion turn", std::hypot(yaw, now.mPitch - last.mPitch) * (180.0 / pi));
            set("Motion player", moved);
            set("Motion camera", shifted);
        }
        last = now;
    }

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

    // Loading screens can advance the viewer several times within one engine frame.
    // The draw thread can still be drawing the previous view when the main thread
    // enters renderingTraversals(). Record overlap, not a sum or a GPU wait estimate.
    struct PostLoadRender
    {
        osgViewer::Viewer* mViewer = nullptr;
        unsigned mEngineFrame = 0;
        unsigned mRenderFrame = 0;
        double mBegin = 0;
        double mEnd = 0;

        std::string describe() const
        {
            std::ostringstream text;
            text << std::setprecision(12) << " engineViewerFrame=" << mEngineFrame
                 << " renderViewerFrame=" << mRenderFrame << " renderBeginS=" << mBegin << " renderEndS=" << mEnd;
            osg::Stats* camera = mViewer->getCamera() ? mViewer->getCamera()->getStats() : nullptr;
            double cull = 0;
            if (camera && camera->getAttribute(mRenderFrame, "Cull traversal time taken", cull))
                text << " cameraCullMs=" << cull * 1000;
            // Read only published samples. Never wait for a pending graphics query.
            double begin = 0, end = 0;
            if (camera && mRenderFrame > 0
                && camera->getAttribute(mRenderFrame - 1, "Draw traversal begin time", begin)
                && camera->getAttribute(mRenderFrame - 1, "Draw traversal end time", end) && end >= begin)
            {
                const double overlap = std::max(0.0, std::min(end, mEnd) - std::max(begin, mBegin));
                text << " priorDrawViewerFrame=" << mRenderFrame - 1 << " priorDrawMs=" << (end - begin) * 1000
                     << " priorDrawOverlapMs=" << overlap * 1000;
            }
            return text.str();
        }
    };

    // Measure only the published part of the previous draw which overlaps
    // this traversal after culling. Never poll, issue a GL query, or subtract
    // nested timers as though these were exclusive CPU costs.
    void reportRenderOverlap(osgViewer::Viewer& viewer, unsigned int frame, double start, double stop,
        Diagnostics::Clock::time_point origin)
    {
        if (frame == 0 || stop < start || !viewer.getCamera())
            return;
        osg::Stats* camera = viewer.getCamera()->getStats();
        double culled, begin, end;
        if (!camera || !camera->getAttribute(frame, "Cull traversal end time", culled)
            || culled < start || culled > stop)
            return;
        const auto point = [&](double stamp) {
            return origin + std::chrono::duration_cast<Diagnostics::Clock::duration>(
                std::chrono::duration<double>(stamp - start));
        };
        Diagnostics::observe("frame-sync", "renderer", "afterCull", point(culled), point(stop),
            (stop - culled) * 1000000.);
        if (!camera->getAttribute(frame - 1, "Draw traversal begin time", begin)
            || !camera->getAttribute(frame - 1, "Draw traversal end time", end) || end < begin)
            return;
        const double lo = std::min(stop, std::max(culled, begin));
        const double hi = std::max(lo, std::min(stop, end));
        Diagnostics::observe("frame-sync", "renderer", "priorDrawOverlap", point(lo), point(hi),
            (hi - lo) * 1000000.);
    }

    void reportPostLoadFrame(Diagnostics::PostLoad::Stamp stamp, bool completed, const PostLoadRender& render)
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
                             << metricsText(report->frame)
                             << (render.mViewer && completed ? render.describe() : std::string{});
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
        PostLoadRender mRender;
        ~PostLoadFrameReport() { reportPostLoadFrame(mStart, mCompleted, mRender); }
    };

    void checkSDLError(int ret)
    {
        if (ret != 0)
            Log(Debug::Error) << "SDL error: " << SDL_GetError();
    }

    osg::ref_ptr<osg::Texture2D> readLogoTexture(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios_base::in | std::ios_base::binary);
        if (stream.fail())
        {
            Log(Debug::Error) << "Error: Failed to open " << path;
            return nullptr;
        }

        osgDB::ReaderWriter* reader = osgDB::Registry::instance()->getReaderWriterForExtension("png");
        if (reader == nullptr)
        {
            Log(Debug::Error) << "Error: Failed to read " << path << ", no png readerwriter found";
            return nullptr;
        }

        osgDB::ReaderWriter::ReadResult result = reader->readImage(stream);
        if (!result.success())
        {
            Log(Debug::Error) << "Error: Failed to read " << path << ": " << result.message() << " code "
                              << result.status();
            return nullptr;
        }

        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(result.getImage());
        texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
        texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::LINEAR);
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        texture->setResizeNonPowerOfTwoHint(false);

        return texture;
    }

    // Shown instead of the logo when its files fail to load, so that the window is not left blank.
    osg::ref_ptr<osg::Texture2D> createSadFaceTexture()
    {
        // The rows go from the bottom up.
        constexpr unsigned char sadFace[]
            = { 0xff, 0x00, 0x00, 0xff, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0xff };

        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->allocateImage(4, 4, 1, GL_RED, GL_UNSIGNED_BYTE);
        std::copy(std::begin(sadFace), std::end(sadFace), image->data());

        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
        texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);

        return texture;
    }

    // The logo quads are centered in clip space, which spans from -1 to 1, so the logo takes a quarter of the shorter
    // side of the window. The shader keeps it square.
    constexpr float sLogoSize = 0.5f;

    osg::ref_ptr<osg::Geometry> createLogoQuad(osg::Texture2D* texture)
    {
        osg::ref_ptr<osg::Geometry> quad = osg::createTexturedQuadGeometry(
            osg::Vec3f(-sLogoSize / 2, -sLogoSize / 2, 0), osg::Vec3f(sLogoSize, 0, 0), osg::Vec3f(0, sLogoSize, 0));
        quad->getOrCreateStateSet()->setTextureAttribute(0, texture);

        return quad;
    }

    // Center of the star in the texture coordinates of star.png.
    const osg::Vec2f sStarCenter(0.6122f, 0.4926f);
    constexpr double sStarTurnDuration = 2.4;
    constexpr std::chrono::milliseconds sFrameDuration{ 10 };

    class KeepAliveListener final : public Loading::Listener
    {
    public:
        void increaseProgress(std::size_t /*increase*/) override { mProgressed = true; }

        // Returns whether there was any progress since the last call.
        bool takeProgress() { return mProgressed.exchange(false); }

    private:
        std::atomic<bool> mProgressed{ false };
    };

    // The game data is not available while the VFS is being initialized, so the screen is limited to the logo
    // stored outside of the VFS.
    class StartupScreen
    {
    public:
        StartupScreen(osgViewer::Viewer& viewer, SDL_Window* window, const std::filesystem::path& resDir)
            : mViewer(viewer)
            , mWindow(window)
        {
            mCamera = new osg::Camera;
            mCamera->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
            mCamera->setProjectionMatrix(osg::Matrix::identity());
            mCamera->setViewMatrix(osg::Matrix::identity());
            mCamera->setClearColor(osg::Vec4f(0, 0, 0, 1));
            mCamera->setRenderOrder(osg::Camera::POST_RENDER);
            mCamera->setCullingActive(false);

            Shader::ShaderManager shaderManager;
            shaderManager.setShaderPath(resDir / "shaders");

            osg::StateSet* stateSet = mCamera->getOrCreateStateSet();
            // The aspect ratio is changed in place when the window is resized, so a frame has to be drawn before the
            // next one starts.
            stateSet->setDataVariance(osg::Object::DYNAMIC);
            stateSet->setAttributeAndModes(shaderManager.getProgram("logo"));
            stateSet->addUniform(new osg::Uniform("logo", 0));
            mAspectRatio = new osg::Uniform("aspectRatio", 1.f);
            stateSet->addUniform(mAspectRatio);
            // Only the star turns.
            stateSet->addUniform(new osg::Uniform("turnSpeed", 0.f));
            stateSet->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
            stateSet->setAttributeAndModes(new osg::BlendFunc);

            osg::ref_ptr<osg::Texture2D> moon = readLogoTexture(resDir / "logo" / "moon.png");
            osg::ref_ptr<osg::Texture2D> star = readLogoTexture(resDir / "logo" / "star.png");
            if (moon != nullptr && star != nullptr)
            {
                osg::ref_ptr<osg::Geometry> starQuad = createLogoQuad(star);
                osg::StateSet* starStateSet = starQuad->getOrCreateStateSet();
                const osg::Vec2f turnCenter = (sStarCenter - osg::Vec2f(0.5f, 0.5f)) * sLogoSize;
                starStateSet->addUniform(new osg::Uniform("turnCenter", turnCenter));
                starStateSet->addUniform(
                    new osg::Uniform("turnSpeed", static_cast<float>(-2 * osg::PI / sStarTurnDuration)));

                mCamera->addChild(createLogoQuad(moon));
                mCamera->addChild(starQuad);
            }
            else
                mCamera->addChild(createLogoQuad(createSadFaceTexture()));

            int width = 0;
            int height = 0;
            SDL_GL_GetDrawableSize(mWindow, &width, &height);
            setSize(width, height);

            mViewer.getSceneData()->asGroup()->addChild(mCamera);
        }

        ~StartupScreen() { mViewer.getSceneData()->asGroup()->removeChild(mCamera); }

        // Keeps the window responding while the function is running in another thread and reporting its progress to the
        // given listener.
        template <class Function>
        void showWhile(Function&& function)
        {
            KeepAliveListener listener;
            std::future<void> future
                = std::async(std::launch::async, std::forward<Function>(function), std::ref(listener));
            while (future.wait_for(sFrameDuration) != std::future_status::ready)
            {
                // The events are only pumped while the function makes progress, so that the OS still sees the window as
                // frozen if the function gets stuck.
                if (listener.takeProgress())
                    SDL_PumpEvents();

                draw();
            }

            future.get();
        }

    private:
        void setSize(int width, int height)
        {
            mWidth = width;
            mHeight = height;

            mCamera->setViewport(0, 0, width, height);
            mAspectRatio->set(static_cast<float>(width) / height);
        }

        void draw()
        {
            // The window events are left to be handled once the input is set up, so the viewport of the main camera
            // does not follow the window yet.
            int width = 0;
            int height = 0;
            SDL_GL_GetDrawableSize(mWindow, &width, &height);
            if (width > 0 && height > 0 && (width != mWidth || height != mHeight))
                setSize(width, height);

            // Moves the frame time the shaders animate the logo by, but leaves the simulation time to Engine::go().
            mViewer.advance(mViewer.getFrameStamp()->getSimulationTime());
            mViewer.renderingTraversals();
        }

        osgViewer::Viewer& mViewer;
        SDL_Window* mWindow;
        int mWidth = 0;
        int mHeight = 0;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::ref_ptr<osg::Uniform> mAspectRatio;
    };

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
        }

        int getMaxTextureImageUnits() const
        {
            if (mMaxTextureImageUnits == 0)
                throw std::logic_error("mMaxTextureImageUnits is not initialized");
            return mMaxTextureImageUnits;
        }

    private:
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

    static const bool captureMotion = [] {
        const char* value = std::getenv("OPENMW_MOTION_STATS");
        return value && std::string_view(value) == "1" && std::getenv("OPENMW_OSG_STATS_FILE");
    }();
    int motionRequest = -1;
    mEnvironment.setFrameDuration(frametime);

    try
    {
        // Stop the background GC started at the previous frame's end.
        // Input handling can run Lua (the menu key does), so the state
        // must not be collected from this point on.
        {
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::GcWait);
            Diagnostics::ThreadSample sample("finishGc");
            mLuaWorker->finishGc();
        }

        // update input
        {
            ScopedProfile<UserStatsType::Input> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Input);
            Diagnostics::ThreadSample input("frameInput");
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
            Diagnostics::ThreadSample sample("luaSync");
            mLuaManager->synchronizedUpdate();
        }

        // update game state
        {
            ScopedProfile<UserStatsType::State> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::State);
            Diagnostics::ThreadSample sample("frameState");
            mStateManager->update(frametime);
        }

        bool paused = mWorld->getTimeManager()->isPaused();

        {
            ScopedProfile<UserStatsType::Script> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::MWScript);
            Diagnostics::ThreadSample sample("frameMWScript");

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

        // Sample controls before the character controller consumes them.
        if (captureMotion && !paused && !mWindowManager->isGuiMode()
            && mStateManager->getState() == MWBase::StateManager::State_Running)
        {
            const MWWorld::Ptr actor = mWorld->getPlayerPtr();
            if (!actor.isEmpty() && actor.isInCell())
            {
                // Player movement comes from Lua. Actors::updateLuaControls
                // copies changed controls into Movement later in this update.
                const auto* controls = mEnvironment.getLuaManager()->getActorControls(actor);
                if (controls && controls->mChanged)
                {
                    const bool moving
                        = std::abs(controls->mSideMovement) > 0.001f || std::abs(controls->mMovement) > 0.001f;
                    motionRequest = moving ? (controls->mRun ? 2 : 1) : 0;
                }
                else
                {
                    const auto& input = actor.getClass().getMovementSettings(actor);
                    const bool moving = std::abs(input.mPosition[0]) > 0.001f || std::abs(input.mPosition[1]) > 0.001f;
                    const auto& creatureStats = actor.getClass().getCreatureStats(actor);
                    motionRequest = moving ? (creatureStats.getStance(MWMechanics::CreatureStats::Stance_Run) ? 2 : 1) : 0;
                }
            }
        }

        // update mechanics
        {
            ScopedProfile<UserStatsType::Mechanics> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Mechanics);
            Diagnostics::ThreadSample sample("frameMechanics");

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
            Diagnostics::ThreadSample sample("framePhysics");

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                mWorld->updatePhysics(frametime, paused, statsEpoch, frameNumber, frameStats);
            }
        }

        // update world
        {
            ScopedProfile<UserStatsType::World> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::World);
            Diagnostics::ThreadSample sample("frameWorld");

            if (mStateManager->getState() != MWBase::StateManager::State_NoGame)
            {
                mWorld->update(frametime, paused);
            }
        }

        // update GUI
        {
            ScopedProfile<UserStatsType::Gui> profile(statsEpoch, frameNumber, frameStats);
            Diagnostics::PostLoad::Scope postLoadPhase(Phase::Gui);
            Diagnostics::ThreadSample sample("frameGui");
            mWindowManager->update(frametime);
        }
    }
    catch (const std::exception& e)
    {
        Log(Debug::Error) << "Error in frame: " << e.what();
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Maintenance);
        Diagnostics::ThreadSample sample("frameMaintenance");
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
        Diagnostics::ThreadSample sample("sceneGraph");
        mViewer->eventTraversal();
        mViewer->updateTraversal();
    }

    // update focus object for GUI
    {
        ScopedProfile<UserStatsType::Focus> profile(statsEpoch, frameNumber, frameStats);
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Focus);
        Diagnostics::ThreadSample sample("frameFocus");
        mWorld->updateFocusObject();
    }

    if (captureMotion)
    {
        const bool playing = mStateManager->getState() == MWBase::StateManager::State_Running
            && !mWindowManager->isGuiMode() && !mWorld->getTimeManager()->isPaused()
            && mViewer->getFrameStamp()->getFrameNumber() == frameNumber;
        reportMotion(*stats, frameNumber, frametime, *mWorld, playing, motionRequest);
    }

    // if there is a separate Lua thread, it starts the update now
    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::LuaStart);
        mLuaWorker->allowUpdate(statsEpoch, frameNumber, frameStats);
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::Render);
        Diagnostics::ThreadSample sample("renderTraversal");
        PostLoadRender& render = postLoadFrame.mRender;
        const bool trace = Diagnostics::enabled();
        Diagnostics::Clock::time_point origin;
        if (trace)
        {
            origin = Diagnostics::Clock::now();
            render.mViewer = mViewer.get();
            render.mEngineFrame = frameNumber;
            render.mRenderFrame = mViewer->getFrameStamp()->getFrameNumber();
            render.mBegin = timer->delta_s(mViewer->getStartTick(), timer->tick());
        }
        mViewer->renderingTraversals();
        if (render.mViewer)
        {
            render.mEnd = timer->delta_s(mViewer->getStartTick(), timer->tick());
            reportRenderOverlap(*render.mViewer, render.mRenderFrame, render.mBegin, render.mEnd, origin);
        }
    }

    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::LuaFinish);
        Diagnostics::ThreadSample sample("finishUpdate");
        mLuaWorker->finishUpdate(statsEpoch, frameNumber, frameStats);
    }

    // The Lua state is unused until the next frame starts: the worker collects
    // garbage through the frame tail and the framerate-limiter sleep.
    {
        Diagnostics::PostLoad::Scope postLoadPhase(Phase::GcStart);
        mLuaWorker->gc();
    }

    postLoadFrame.mCompleted = true;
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

    mMechanicsManager = nullptr;
    reportShutdownStage("mMechanicsManager");
    mDialogueManager = nullptr;
    reportShutdownStage("mDialogueManager");
    mJournal = nullptr;
    reportShutdownStage("mJournal");
    mWindowManager = nullptr;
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
    mLuaWorker = nullptr;
    reportShutdownStage("mLuaWorker");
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

void OMW::Engine::createWindow()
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

    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (windowMode == Settings::WindowMode::Fullscreen)
        flags |= SDL_WINDOW_FULLSCREEN;
    else if (windowMode == Settings::WindowMode::WindowedFullscreen)
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    // Allows for Windows snapping features to properly work in borderless window
    SDL_SetHint("SDL_BORDERLESS_WINDOWED_STYLE", "1");
    SDL_SetHint("SDL_BORDERLESS_RESIZABLE_STYLE", "1");

    if (!windowBorder)
        flags |= SDL_WINDOW_BORDERLESS;

    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, Settings::video().mMinimizeOnFocusLoss ? "1" : "0");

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
    mGlMaxTextureImageUnits = identifyOp->getMaxTextureImageUnits();

    mViewer->getEventQueue()->getCurrentEventState()->setWindowRectangle(
        0, 0, graphicsWindow->getTraits()->width, graphicsWindow->getTraits()->height);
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

bool OMW::Engine::prepareEngine()
{
    mStateManager = std::make_unique<MWState::StateManager>(mCfgMgr.getUserDataPath() / "saves", mContentFiles);
    mEnvironment.setStateManager(*mStateManager);

    const bool stereoEnabled = Settings::stereo().mStereoEnabled || osg::DisplaySettings::instance().get()->getStereo();
    mStereoManager = std::make_unique<Stereo::Manager>(
        mViewer, stereoEnabled, Settings::camera().mNearClip, Settings::camera().mViewingDistance);

    osg::ref_ptr<osg::Group> rootNode(new osg::Group);
    mViewer->setSceneData(rootNode);

    if (mStartupScreen) mStartupScreen->setStage(L"Creating graphics window");
    createWindow();

    mVFS = std::make_unique<VFS::Manager>();

    if (mStartupScreen) mStartupScreen->setStage(L"Indexing mod files and archives");
    const bool captureStartup = Diagnostics::StartupTiming::enabled;
    const auto vfsStart = Diagnostics::StartupTiming::now(captureStartup);
    VFS::registerArchives(mVFS.get(), mFileCollections, mArchives, true, &mEncoder.get()->getStatelessEncoder(), nullptr);
    if (captureStartup)
        Log(Debug::Info) << "Startup VFS total: wallMs=" << Diagnostics::StartupTiming::elapsedMs(vfsStart);
    const auto resourcesStart = Diagnostics::StartupTiming::now(captureStartup);

    if (mStartupScreen) mStartupScreen->setStage(L"Preparing resources and scripting");
    mResourceSystem = std::make_unique<Resource::ResourceSystem>(
        mVFS.get(), Settings::cells().mCacheExpiryDelay, &mEncoder.get()->getStatelessEncoder());
    mResourceSystem->getSceneManager()->getShaderManager().setMaxTextureUnits(mGlMaxTextureImageUnits);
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
    if (captureStartup)
        Log(Debug::Info) << "Startup resource and worker setup: wallMs=" << Diagnostics::StartupTiming::elapsedMs(resourcesStart);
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

    osg::GLExtensions& exts = SceneUtil::getGLExtensions();

#if OSG_VERSION_LESS_THAN(3, 6, 6)
    // hack fix for https://github.com/openscenegraph/OpenSceneGraph/issues/1028
    if (!osg::isGLExtensionSupported(exts.contextID, "NV_framebuffer_multisample_coverage"))
        exts.glRenderbufferStorageMultisampleCoverageNV = nullptr;
#endif

    osg::ref_ptr<osg::Group> guiRoot = new osg::Group;
    guiRoot->setName("GUI Root");
    guiRoot->setNodeMask(MWRender::Mask_GUI);
    mStereoManager->disableStereoForNode(guiRoot);
    rootNode->addChild(guiRoot);

    if (mStartupScreen) mStartupScreen->setStage(L"Creating the user interface");
    mWindowManager = std::make_unique<MWGui::WindowManager>(mWindow, mViewer, guiRoot, mResourceSystem.get(),
        mWorkQueue, mCfgMgr.getLogPath(), mScriptConsoleMode, mTranslationDataStorage, mEncoding, mExportFonts,
        Version::getOpenmwVersionDescription(), mCfgMgr);
    mEnvironment.setWindowManager(*mWindowManager);

    auto takeScreenshot = [this] {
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
    const bool precachePlanes = Settings::camera().mOcclusionCulling && Settings::camera().mOcclusionCullingPlanes
        && SceneUtil::OcclusionCuller::isSupported() && !Stereo::getStereo();
    const bool cacheDirectionalArea = Settings::camera().mOcclusionCullingEarlyPlanes;
    const bool cacheSupplementalMeshes = cacheDirectionalArea && Settings::camera().mOcclusionCullingSupplementalMeshes;
    std::atomic_bool canceledPrecache{ false };
    auto dataLoading = std::async(std::launch::async, [&]() -> MWRender::OcclusionPlaneCache {
        mWorld->loadData(mFileCollections, mContentFiles, mGroundcoverFiles, mEncoder.get(), &asyncListener);
        if (!precachePlanes)
            return {};
        return MWRender::Objects::precacheOcclusionPlanes(*mResourceSystem, mWorld->getStore(), asyncListener,
            canceledPrecache, cacheDirectionalArea, cacheSupplementalMeshes, mCfgMgr.getCachePath());
    });

    const auto pumpPrecacheQuit = [&] {
        if (!precachePlanes)
            return;
        // Loading input handles window events only. Keep the native window responsive even if the
        // worker has no progress update, and consume the quit SDL posts for a closed game window.
        SDL_PumpEvents();
        SDL_Event event;
        if (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_QUIT, SDL_QUIT) > 0)
            mStateManager->requestQuit();
        if (mStateManager->hasQuitRequest() || mViewer->done())
            canceledPrecache.store(true, std::memory_order_relaxed);
    };

    MWRender::OcclusionPlaneCache planeCache;
    try
    {
        if (!mSkipMenu)
        {
            std::string_view logo = Fallback::Map::getString("Movies_Company_Logo");
            if (!logo.empty())
            {
                if (mStartupScreen) mStartupScreen->finish();
                mWindowManager->playVideo(logo, true);
            }
        }

        pumpPrecacheQuit();
        Loading::ScopedLoad loading(listener);
        listener->setProgressRange(1);
        listener->increaseProgress(0);
        if (mStartupScreen) mStartupScreen->finish();
        using namespace std::chrono_literals;
        while (dataLoading.wait_for(50ms) != std::future_status::ready)
        {
            pumpPrecacheQuit();
            asyncListener.update();
            // Preserve the cumulative responsive progress screen.
            listener->increaseProgress(0);
        }
        planeCache = dataLoading.get();
        pumpPrecacheQuit();
        if (!canceledPrecache.load(std::memory_order_relaxed))
            mSoundManager->warmStoreSounds();
    }
    catch (...)
    {
        // The local future joins before its captured references leave scope.
        canceledPrecache.store(true, std::memory_order_relaxed);
        throw;
    }
    if (canceledPrecache.load(std::memory_order_relaxed))
    {
        Log(Debug::Info) << "OcclusionPlanes: startup canceled";
        return false;
    }

    mWorld->init(mMaxRecastLogLevel, mViewer, std::move(rootNode), mWorkQueue, *mUnrefQueue,
        mCfgMgr.getUserConfigPath() / "location-rendering.yaml");
    if (!planeCache.empty())
        mWorld->getRenderingManager()->setOcclusionPlaneCache(std::move(planeCache));
    mEnvironment.setWorldScene(mWorld->getWorldScene());
    mWorld->setupPlayer();
    mWorld->setRandomSeed(mRandomSeed);
    mWindowManager->initUI();
    mLuaManager->initPostLoad();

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
    return true;
}

// Initialise and enter main loop.
void OMW::Engine::go()
{
    assert(!mContentFiles.empty());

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
    // Direct submission avoids handing each culled view to a separate draw
    // thread. It trades away overlap, so select it only on explicit request
    // and before creating any graphics contexts, including the startup view.
    if (Misc::useFrameHandoff())
    {
        mViewer->setThreadingModel(osgViewer::ViewerBase::SingleThreaded);
        Log(Debug::Info) << "Frame handoff: direct OSG submission requested";
    }
    Log(Debug::Info) << "Frame options: handoff=" << Misc::useFrameHandoff()
                     << " uploads=" << Misc::useFrameUploads() << " scene=" << Misc::useFrameScene()
                     << " lua=" << Misc::useFrameLua();
    mViewer->getCamera()->getOrCreateStateSet()->removeAttribute(osg::StateAttribute::MATERIAL);
    SceneUtil::disableFFPStateForRenderer(static_cast<osgViewer::Renderer*>(mViewer->getCamera()->getRenderer()));
    mViewer->setReleaseContextAtEndOfFrameHint(false);

    // Do not try to outsmart the OS thread scheduler (see bug #4785).
    mViewer->setUseConfigureAffinity(false);

    mEnvironment.setFrameRateLimit(Settings::video().mFramerateLimit);

    if (!prepareEngine())
    {
        // No world or Lua scripts were started, so only the user settings can have changed.
        Settings::Manager::saveUser(mCfgMgr.getUserConfigPath() / "settings.cfg");
        Settings::ShaderManager::get().save();
        return;
    }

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
    osg::ref_ptr<Resource::Profiler> statsHandler = new Resource::Profiler(stats.is_open(), *mVFS);

    initStatsHandler(*statsHandler);

    mViewer->addEventHandler(statsHandler);

    osg::ref_ptr<Resource::StatsHandler> resourcesHandler = new Resource::StatsHandler(stats.is_open(), *mVFS);
    mViewer->addEventHandler(resourcesHandler);

    if (stats.is_open())
        Resource::collectStatistics(*mViewer);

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

    // Start the main rendering loop
    MWWorld::DateTimeManager& timeManager = *mWorld->getTimeManager();
    Misc::FrameRateLimiter frameRateLimiter = Misc::makeFrameRateLimiter(mEnvironment.getFrameRateLimit());
    const std::chrono::steady_clock::duration maxSimulationInterval(std::chrono::milliseconds(200));
    Diagnostics::PostLoad::Monitor postLoadMonitor(Diagnostics::PostLoad::capture(), reportPostLoadHeartbeat);
    if (postLoadMonitor.failed())
        Log(Debug::Warning) << "Post-load diagnostic monitor unavailable; completed-frame timings remain enabled";
    while (!mViewer->done() && !mStateManager->hasQuitRequest())
    {
        const double dt = std::chrono::duration_cast<std::chrono::duration<double>>(
                              std::min(frameRateLimiter.getLastFrameDuration(), maxSimulationInterval))
                              .count()
            * timeManager.getSimulationTimeScale();

        {
            Diagnostics::PostLoad::LoopScope postLoadWait(Diagnostics::PostLoad::LoopPhase::Advance);
            mViewer->advance(timeManager.getRenderingSimulationTime());
        }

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
