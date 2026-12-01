#include "../../renderingmanager.hpp"

#include "../../../mwbase/environment.hpp"
#include "../../../mwbase/statemanager.hpp"
#include "../../gpuscene.hpp"
#include "../device/renderer.hpp"
#include "../frame/pipelinetable.hpp"
#include "../frame/preparation.hpp"

#include <components/debug/debuglog.hpp>
#include <components/l10n/manager.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/thread.hpp>
#include <components/settings/values.hpp>
#include <components/settings/weather.hpp>

#include <SDL_events.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>
#include <thread>

namespace MWRender
{
    namespace
    {
        struct PreparationStopped
        {
        };

        void stopOnQuit()
        {
            MWBase::StateManager& state = *MWBase::Environment::get().getStateManager();
            SDL_Event event;
            if (!state.hasQuitRequest() && SDL_PeepEvents(&event, 1, SDL_PEEKEVENT, SDL_QUIT, SDL_QUIT) > 0)
                state.requestQuit();
            if (state.hasQuitRequest())
                throw PreparationStopped{};
        }
    }

    void RenderingManager::prepareMaterials(const std::filesystem::path& shaderDirectory, Loading::Listener& listener)
    {
        if (mClockwork == nullptr || mGpuScene == nullptr)
            return;
        const auto started = std::chrono::steady_clock::now();
        try
        {
            mClockwork->quiesce();
            if (Settings::effectiveWeather().mPuddleReflections && mPuddleReflections == nullptr)
            {
                createPuddleReflections();
                mPuddleReflections->setNodeMask(0u);
            }
            mClockwork->checkPreparation();
            if (mGpuScene->pipelines() == nullptr)
                throw Clockwork::PreparationError{};
            Clockwork::PipelineTable& table = *mGpuScene->pipelines();
            const auto since = table.progress();
            const std::size_t pool = table.workers();
            const std::size_t desired
                = Clockwork::compileWorkers(Misc::getUsableThreadCount(), 0, Misc::getPhysicalMemoryBytes());
            table.setHelpers(desired > pool ? desired - pool : 0);
            struct PoolReset
            {
                Clockwork::PipelineTable& mTable;
                ~PoolReset() { mTable.setHelpers(0); }
            } poolReset{ table };
            mGpuScene->asyncCompute(true);
            struct ComputeReset
            {
                GpuScene& mScene;
                ~ComputeReset() { mScene.asyncCompute(false); }
            } computeReset{ *mGpuScene };

            // Startup prepares only renderer services and post-processing.
            // Enumerating record models (even effective records) loads an
            // entire installed world before the menu. Replaying that global
            // catalog merely replaces the model scan with thousands of
            // unnecessary pipeline builds. Neither belongs in game startup.
            // Loaded views discover their actual materials; late materials
            // are prepared in the exact frame which first draws them.
            Loading::ScopedLoad loading(&listener);
            const auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
            listener.setLabel(l10n->formatMessage("FindingShaders", {}, {}));
            listener.setProgressRange(Clockwork::CompileBar::sRange);
            stopOnQuit();
            mClockwork->preparePost();
            const auto profiles = mClockwork->materialProfiles();
            if (profiles.empty())
                throw Clockwork::PreparationError{};
            mCompileSlots = profiles.front().mSlotSurface;
            mShaderDirectory = shaderDirectory;
            const auto covers = [&](auto wanted) { return std::any_of(profiles.begin(), profiles.end(), wanted); };
            mPreparedNormals
                = covers([](const auto& profile) { return profile.mNormalsFormat != VK_FORMAT_UNDEFINED; });
            mPreparedDistortion
                = covers([](const auto& profile) { return profile.mDistortionFormat != VK_FORMAT_UNDEFINED; });
            mPreparedPostDepth = covers([](const auto& profile) { return profile.mPostDepth; });

            Clockwork::CompileBar bar;
            std::optional<Clockwork::CompileCount> shown;
            // The normal progress updates can be rate-limited. Even a warm
            // launch with no post work needs one actual loading frame to
            // request the renderer's compute and composite services.
            listener.refresh(true);
            for (;;)
            {
                stopOnQuit();
                mClockwork->quiesce();
                mClockwork->checkPreparation();
                const auto now = table.progress();
                const auto count = Clockwork::compileCount(now, since);
                if (shown != count)
                {
                    listener.setLabel(l10n->formatMessage("CompilingShaders", { "done", "total" },
                        { static_cast<std::int64_t>(count.mDone), static_cast<std::int64_t>(count.mTotal) }));
                    shown = count;
                }
                listener.setProgress(bar.step(now, since));
                listener.increaseProgress(0);
                mClockwork->quiesce();
                mClockwork->checkPreparation();
                if (table.progress().pending() == 0 && !mClockwork->compilingPost()
                    && !mGpuScene->compilingCompute())
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
            }
            mClockwork->completeMaterials();
            mGpuScene->postTwins(false);
            mClockwork->savePipelineCache();
            const auto count = Clockwork::compileCount(table.progress(), since);
            Log(Debug::Info) << "Vulkan startup preparation: modelsScanned=0 pipelines=" << count.mDone
                             << " elapsedMs="
                             << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()
                             << "; scene materials prepare on demand";
        }
        catch (const PreparationStopped&)
        {
            mClockwork->quiesce();
            mGpuScene->postTwins(false);
            Log(Debug::Info) << "Shader preparation stopped: quit requested";
        }
        catch (...)
        {
            mClockwork->quiesce();
            mGpuScene->postTwins(false);
            Clockwork::rethrowPreparation(std::current_exception());
        }
    }
}
