#ifndef ENGINE_H
#define ENGINE_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <components/compiler/extensions.hpp>
#include <components/debug/debuglog.hpp>
#include <components/esm/refid.hpp>
#include <components/files/collections.hpp>
#include <components/settings/renderers.hpp>
#include <components/settings/settings.hpp>
#include <components/translation/translation.hpp>

#include <osgViewer/Viewer>
#include <osgViewer/ViewerEventHandlers>

#include "mwbase/environment.hpp"
#include "rendererswitch.hpp"

namespace Resource
{
    class Profiler;
    class ResourceSystem;
    class StatsHandler;
}

namespace SceneUtil
{
    class WorkQueue;
    class AsyncScreenCaptureOperation;
    class UnrefQueue;
}

namespace VFS
{
    class Manager;
}

namespace Compiler
{
    class Context;
}

namespace MWLua
{
    class LuaManager;
    class Worker;
}

namespace Misc
{
    class FrameStats;
}

namespace Stereo
{
    class Manager;
}

namespace MWRender::Clockwork
{
    class Renderer;
}

namespace Files
{
    struct ConfigurationManager;
}

namespace osgViewer
{
    class ScreenCaptureHandler;
}

namespace SceneUtil
{
    class SelectDepthFormatOperation;

    namespace Color
    {
        class SelectColorFormatOperation;
    }
}

namespace MWState
{
    class StateManager;
}

namespace MWGui
{
    class WindowManager;
}

namespace MWInput
{
    class InputManager;
}

namespace MWSound
{
    class SoundManager;
}

namespace MWWorld
{
    class World;
}

namespace MWScript
{
    class ScriptManager;
}

namespace MWMechanics
{
    class MechanicsManager;
}

namespace MWDialogue
{
    class DialogueManager;
}

namespace MWDialogue
{
    class Journal;
}

namespace L10n
{
    class Manager;
}

struct SDL_Window;

namespace Misc
{
    class NativeJobPool;
}

namespace OMW
{
    class StartupScreen;
    /// \brief What the command line asked to capture
    struct CaptureRequest
    {
        std::filesystem::path mDirectory;
        std::filesystem::path mDumpDirectory;
        std::string mNote;
        unsigned mSnapshotFrame = 0;
        unsigned mTraceFrame = 0;
        double mTraceSeconds = 0;
        double mDumpRate = 60;
        double mDumpSeconds = 0;
        int mDumpQuality = 0;
        bool mDumpGui = false;
        bool mSnapshot = false;
        bool mTrace = false;
        bool mTraceDeltas = false;
        bool mDeveloperQuality = false;
        bool mGuiImage = false;
        bool mExitAfterCapture = false;
    };

    /// \brief What the command line asked the renderer
    struct RendererRequest
    {
        Settings::RendererEntry mEntry = Settings::RendererEntry::OpenGL;
        Settings::ValidationModes mValidation;
        std::filesystem::path mProfile;
        bool mFullDiagnostics = false;
        bool mHeadless = false;
    };

    /// \brief Main engine class, that brings together all the components of OpenMW
    class Engine
    {
        StartupScreen* mStartupScreen = nullptr;
        SDL_Window* mWindow;
        std::unique_ptr<VFS::Manager> mVFS;
        std::unique_ptr<Resource::ResourceSystem> mResourceSystem;
        std::shared_ptr<SceneUtil::WorkQueue> mWorkQueue;
        std::unique_ptr<Misc::NativeJobPool> mNativeJobPool;
        std::unique_ptr<SceneUtil::UnrefQueue> mUnrefQueue;
        osg::ref_ptr<Resource::Profiler> mProfiler;
        osg::ref_ptr<Resource::StatsHandler> mResourceStats;
        bool mStatsOffline = false;
        std::unique_ptr<MWWorld::World> mWorld;
        std::unique_ptr<MWSound::SoundManager> mSoundManager;
        std::unique_ptr<MWScript::ScriptManager> mScriptManager;
        std::unique_ptr<MWGui::WindowManager> mWindowManager;
        std::unique_ptr<MWMechanics::MechanicsManager> mMechanicsManager;
        std::unique_ptr<MWDialogue::DialogueManager> mDialogueManager;
        std::unique_ptr<MWDialogue::Journal> mJournal;
        std::unique_ptr<MWInput::InputManager> mInputManager;
        std::unique_ptr<MWState::StateManager> mStateManager;
        std::unique_ptr<MWLua::LuaManager> mLuaManager;
        // Outlives mLuaWorker, which reports into it from its own thread
        std::unique_ptr<Misc::FrameStats> mFrameStats;
        std::unique_ptr<MWLua::Worker> mLuaWorker;
        std::unique_ptr<L10n::Manager> mL10nManager;
        MWBase::Environment mEnvironment;
        ToUTF8::FromType mEncoding;
        std::unique_ptr<ToUTF8::Utf8Encoder> mEncoder;
        Files::PathContainer mDataDirs;
        std::vector<std::string> mArchives;
        std::filesystem::path mResDir;
        osg::ref_ptr<osgViewer::Viewer> mViewer;
        osgViewer::ViewerBase::ThreadingModel mOpenGLThreadingModel = osgViewer::ViewerBase::AutomaticSelection;
        osg::ref_ptr<osgViewer::ScreenCaptureHandler> mScreenCaptureHandler;
        osg::ref_ptr<SceneUtil::AsyncScreenCaptureOperation> mScreenCaptureOperation;
        osg::ref_ptr<SceneUtil::SelectDepthFormatOperation> mSelectDepthFormatOperation;
        osg::ref_ptr<SceneUtil::Color::SelectColorFormatOperation> mSelectColorFormatOperation;
        std::string mCellName;
        std::vector<std::string> mContentFiles;
        std::vector<std::string> mGroundcoverFiles;

        std::unique_ptr<Stereo::Manager> mStereoManager;

        bool mSkipMenu;
        bool mUseSound;
        bool mCompileAll;
        bool mCompileAllDialogue;
        int mWarningsMode;
        std::string mFocusName;
        bool mScriptConsoleMode;
        std::filesystem::path mStartupScript;
        int mActivationDistanceOverride;
        std::filesystem::path mSaveGameFile;
        // Grab mouse?
        bool mGrab;

        bool mExportFonts;
        unsigned int mRandomSeed;
        CaptureRequest mCapture;
        RendererRequest mRendererRequest;
        Settings::RendererStatus mRendererStatus;
        Settings::RendererEntry mRendererEntry = Settings::RendererEntry::OpenGL;
        RendererSwitches mRendererSwitches;
        /// Set when this launch skips an unfinished Vulkan entry.
        bool mVulkanSkipped = false;
#ifdef OPENMW_USE_VULKAN
        std::unique_ptr<MWRender::Clockwork::Renderer> mClockwork;
#endif
        Debug::Level mMaxRecastLogLevel = Debug::Error;

        Compiler::Extensions mExtensions;
        std::unique_ptr<Compiler::Context> mScriptContext;

        Files::Collections mFileCollections;
        Translation::Storage mTranslationDataStorage;
        bool mNewGame;

        Files::ConfigurationManager& mCfgMgr;
        int mGlMaxTextureImageUnits;

        // not implemented
        Engine(const Engine&);
        Engine& operator=(const Engine&);

        void executeLocalScripts();

        /// @return True when a Vulkan entry ran.
        bool createVulkanWindow(std::uint32_t flags, int posX, int posY, Settings::RendererEntry entry);

        /// Follows the window a Vulkan entry uses.
        void refreshVulkanWindow();

        bool frame(unsigned frameNumber, float dt);

        /// Prepare engine for game play
        void prepareEngine();

        void createWindow(bool hidden = false);
        void setWindowIcon();

    public:
        Engine(Files::ConfigurationManager& configurationManager);
        virtual ~Engine();
        void setStartupScreen(StartupScreen* screen) { mStartupScreen = screen; }

        /// Set data dirs
        void setDataDirs(const Files::PathContainer& dataDirs);

        /// Add BSA archive
        void addArchive(const std::string& archive);

        /// Set resource dir
        void setResourceDir(const std::filesystem::path& parResDir);

        /// Set start cell name
        void setCell(const std::string& cellName);

        /**
         * @brief addContentFile - Adds content file (ie. esm/esp, or omwgame/omwaddon) to the content files container.
         * @param file - filename (extension is required)
         */
        void addContentFile(const std::string& file);
        void addGroundcoverFile(const std::string& file);

        /// Disable or enable all sounds
        void setSoundUsage(bool soundUsage);

        /// Skip main menu and go directly into the game
        ///
        /// \param newGame Start a new game instead off dumping the player into the game
        /// (ignored if !skipMenu).
        void setSkipMenu(bool skipMenu, bool newGame);

        void setGrabMouse(bool grab)
        {
            mGrab = grab;
        }

        /// Initialise and enter main loop.
        void go();

        /// Compile all scripts (excludign dialogue scripts) at startup?
        void setCompileAll(bool all);

        /// Compile all dialogue scripts at startup?
        void setCompileAllDialogue(bool all);

        /// Font encoding
        void setEncoding(const ToUTF8::FromType& encoding);

        /// Enable console-only script functionality
        void setScriptConsoleMode(bool enabled);

        /// Set path for a script that is run on startup in the console.
        void setStartupScript(const std::filesystem::path& path);

        /// Override the game setting specified activation distance.
        void setActivationDistanceOverride(int distance);

        void setWarningsMode(int mode);

        void enableFontExport(bool exportFonts);

        /// Set the save game file to load after initialising the engine.
        void setSaveGameFile(const std::filesystem::path& savegame);

        void setRandomSeed(unsigned int seed);

        void setRecastMaxLogLevel(Debug::Level value)
        {
            mMaxRecastLogLevel = value;
        }

        /// Arm a capture from the command line.
        void setCaptureRequest(const CaptureRequest& request)
        {
            mCapture = request;
        }

        void setRendererRequest(const RendererRequest& request)
        {
            mRendererRequest = request;
        }

    private:
        void requestRenderer(Settings::RendererEntry entry, int device);
        void switchRenderer();
        void finishRenderer();
        void dropStats();
        void resetStats(bool ownScene, int level, int detail, std::size_t page);
        void armCapture();
    };
}

#endif /* ENGINE_H */
