#ifndef OPENMW_COMPONENTS_MISC_COMBINEDPERFORMANCE_H
#define OPENMW_COMPONENTS_MISC_COMBINEDPERFORMANCE_H

#include <cstdlib>
#include <string_view>

namespace Misc
{
    // Process-local rollback/comparison switch for the combined native work.
    // Earlier accepted engine features and performance changes are unaffected.
    inline bool useCombinedPerformance()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_COMBINED_PERFORMANCE");
            return value == nullptr || std::string_view(value) != "0";
        }();
        return enabled;
    }
    inline bool useNativeJobs()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_NATIVE_JOBS");
            return value == nullptr || std::string_view(value) != "0";
        }();
        return enabled && useCombinedPerformance();
    }

    inline bool useTownFrameUpdates()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_TOWN_FRAME_UPDATES");
            return useCombinedPerformance() && (value == nullptr || std::string_view(value) != "0");
        }();
        return enabled;
    }

    inline bool useSharedActiveSpellReads()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_SHARED_ACTIVE_SPELL_READS");
            return useCombinedPerformance() && (value == nullptr || std::string_view(value) != "0");
        }();
        return enabled;
    }

    inline bool enabledUnlessZero(const char* name)
    {
        const char* value = std::getenv(name);
        return !value || std::string_view(value) != "0";
    }

    inline bool usePacedLights()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_PACED_LIGHTS");
        return useCombinedPerformance() && enabled;
    }

    inline bool useBatchedVisualRays()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_BATCHED_VISUAL_RAYS");
        return useCombinedPerformance() && enabled;
    }

    inline bool useCellRenderPreparation()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_CELL_RENDER_PREPARATION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useActorPreparation()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ACTOR_PREPARATION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useRecentModelReuse()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_RECENT_MODEL_REUSE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useDirectPcm()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_DIRECT_PCM");
        return useCombinedPerformance() && enabled;
    }

    inline bool useEffectResidency()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_EFFECT_RESIDENCY");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSharedSoundBuffers()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SHARED_SOUND_BUFFERS");
        return useCombinedPerformance() && enabled;
    }

    inline bool useShaderLocality()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SHADER_LOCALITY");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSparsePostponedPhysics()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SPARSE_POSTPONED_PHYSICS");
        return useCombinedPerformance() && enabled;
    }

    inline bool usePreparedCollisionScale()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_PREPARED_COLLISION_SCALE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useCellObjectIndex()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_CELL_OBJECT_INDEX");
        return useCombinedPerformance() && enabled;
    }

    inline bool usePreloadPlanCache()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_PRELOAD_PLAN_CACHE");
        return useCombinedPerformance() && enabled;
    }

    inline bool usePreloadRetention()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_PRELOAD_RETENTION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSlicedCellPreload()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SLICED_CELL_PRELOAD");
        return useCombinedPerformance() && enabled;
    }

    inline bool useTerrainPreparation()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_TERRAIN_PREPARATION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSlicedCleanup()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SLICED_CLEANUP");
        return useCombinedPerformance() && enabled;
    }

    inline bool useCostAwarePreload()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_COST_AWARE_PRELOAD");
        return useCellRenderPreparation() && enabled;
    }

    inline bool useGranularCompile()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_GRANULAR_COMPILE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useAsyncObjectPaging()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ASYNC_OBJECT_PAGING");
        return useCombinedPerformance() && enabled;
    }

    // Experimental unmerged cover regressed dense scenery. Keep it available
    // for diagnostics only; normal preparation uses complete optimized chunks.
    inline bool useSceneryCoverage()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_SCENERY_COVERAGE");
            return value && std::string_view(value) == "1";
        }();
        return useAsyncObjectPaging() && enabled;
    }

    inline bool useActorResourcePreload()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ACTOR_RESOURCE_PRELOAD");
        return useCombinedPerformance() && enabled;
    }

    inline bool useVisualRaySceneCheck()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_VISUAL_RAY_SCENE_CHECK");
        return useCombinedPerformance() && enabled;
    }

    inline bool useLazyAsyncPackage()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_LAZY_ASYNC_PACKAGE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSharedSandboxPackages()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SHARED_SANDBOX_PACKAGES");
        return useCombinedPerformance() && enabled;
    }

    inline bool useLuaPrototypeCache()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_LUA_PROTOTYPE_CACHE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useResponsiveArrivalCancellation()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_RESPONSIVE_ARRIVAL_CANCELLATION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useArrivalCompilePriority()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ARRIVAL_COMPILE_PRIORITY");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSharedPositionReads()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SHARED_POSITION_READS");
        return useNativeJobs() && enabled;
    }

    inline bool useAnimationQueries()
    {
        static const bool enabled = useCombinedPerformance() && enabledUnlessZero("OPENMW_ANIMATION_QUERIES");
        return enabled;
    }

    inline bool useActorSpatialQueries()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ACTOR_SPATIAL_QUERIES");
        return useCombinedPerformance() && enabled;
    }

    inline bool useSpatialDistanceQueries()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_SPATIAL_DISTANCE_QUERIES");
        return useNativeJobs() && enabled;
    }

    inline bool useAsyncDistanceJobs()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ASYNC_DISTANCE_JOBS");
        return useNativeJobs() && enabled;
    }

    inline bool useIsolatedLuaWorkers()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ISOLATED_LUA_WORKERS");
        return useNativeJobs() && enabled;
    }

    inline bool useSparseUiUpdates()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("OPENMW_SPARSE_UI_UPDATES");
            return useTownFrameUpdates() && (value == nullptr || std::string_view(value) != "0");
        }();
        return enabled;
    }
    // P9 experiments remain available for explicit comparisons. A fresh
    // launch uses P8 behaviour for these three independent settings.
    inline bool experimentEnabled(const char* name)
    {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "1";
    }

    inline bool useInsertion()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_CELL_INSERTION");
        return useCombinedPerformance() && enabled;
    }

    inline bool useRouteGraphics() noexcept
    {
        static const bool enabled = enabledUnlessZero("OPENMW_ROUTE_GRAPHICS");
        return useCombinedPerformance() && enabled;
    }

    inline bool useFrameHandoff() noexcept
    {
        static const bool enabled = experimentEnabled("OPENMW_FRAME_HANDOFF");
        return useCombinedPerformance() && enabled;
    }

    inline bool useFrameUploads() noexcept
    {
        static const bool enabled = experimentEnabled("OPENMW_FRAME_UPLOADS");
        return useCombinedPerformance() && enabled;
    }

    inline bool useFrameScene() noexcept
    {
        static const bool enabled = experimentEnabled("OPENMW_FRAME_SCENE");
        return useCombinedPerformance() && enabled;
    }

    inline bool useFrameLua() noexcept
    {
        static const bool enabled = experimentEnabled("OPENMW_FRAME_LUA");
        return useCombinedPerformance() && enabled;
    }

    inline bool useTravelRender()
    {
        static const bool enabled = experimentEnabled("OPENMW_TRAVEL_RENDER");
        return useCombinedPerformance() && enabled;
    }
    inline bool useTravelPreparation()
    {
        static const bool enabled = experimentEnabled("OPENMW_TRAVEL_PREPARATION");
        return useCombinedPerformance() && enabled;
    }
    inline bool useCombatDispatch()
    {
        static const bool enabled = experimentEnabled("OPENMW_COMBAT_DISPATCH");
        return useCombinedPerformance() && enabled;
    }
}

#endif
