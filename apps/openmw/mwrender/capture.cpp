#include "capture.hpp"

#include "camera.hpp"
#include "fogmanager.hpp"
#include "gpuscene.hpp"
#include "postprocessor.hpp"
#include "renderingmanager.hpp"

#ifdef OPENMW_USE_VULKAN
#include "clockwork/device/renderer.hpp"
#include "clockwork/frame/framedriver.hpp"
#include "clockwork/scene/gpuscenevk.hpp"
#include "clockwork/scene/scenedevice.hpp"
#endif

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwinput/actions.hpp"

#include "../mwstate/character.hpp"

#include "../mwworld/cell.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/datetimemanager.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/weather.hpp"

#include "../profile.hpp"

#include <components/crashcatcher/crashcatcher.hpp>
#include <components/debug/debuglog.hpp>
#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/diagnostics/json.hpp>
#include <components/diagnostics/messagelog.hpp>
#include <components/diagnostics/pngtext.hpp>
#include <components/diagnostics/scope.hpp>
#include <components/diagnostics/watermark.hpp>
#include <components/files/conversion.hpp>
#include <components/fx/technique.hpp>
#include <components/misc/thread.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>

#ifdef OPENMW_USE_VULKAN
#include <components/vulkan/breadcrumbs.hpp>
#endif

#include <osg/Camera>
#include <osg/Image>
#include <osg/Stats>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>
#include <osgViewer/Viewer>

#include <SDL_messagebox.h>
#include <SDL_video.h>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

#if __has_include(<renderdoc_app.h>)
#include <renderdoc_app.h>
#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif
#endif

namespace MWRender
{
    namespace
    {
        constexpr unsigned sStatsDelay = 3;
        constexpr std::size_t sPngLimit = std::size_t{ 2 } * 1024 * 1024;
        constexpr std::size_t sLogLimit = std::size_t{ 512 } * 1024;
        /// The longest trace any entry point may ask for.
        constexpr double sMaxTraceSeconds = 600;
        constexpr std::size_t sSituationEvents = 64;
        constexpr double sArenaSeconds = 1;
        // The trace verdict stays on screen this long.
        constexpr double sVerdictSeconds = 10;

        // A hitch never names a wait scope.
        Diagnostics::ScopeMask waitScopes(const std::vector<Diagnostics::ScopeRecord>& scopes)
        {
            Diagnostics::ScopeMask mask;
            for (std::size_t slot = 0; slot < scopes.size() && slot < mask.size(); ++slot)
                mask[slot] = Diagnostics::isWaitScope(scopes[slot].mName);
            return mask;
        }
        // Room per crash entry, several times what a session writes.
        constexpr std::size_t sArenaJson = std::size_t{ 32 } * 1024;
        constexpr std::size_t sArenaLarge = std::size_t{ 256 } * 1024;

        constexpr std::array<const char*, 34> sCounters = {
            "UnrefQueue",
            "WorkQueue",
            "WorkThread",
            "view_slices",
            "StringRefId Count",
            "instances_tested",
            "instances_visible",
            "commands",
            "view0_visible",
            "view0_commands",
            "view0_dynamic",
            "view0_dynamic_commands",
            "view1_visible",
            "view1_commands",
            "view1_dynamic",
            "view1_dynamic_commands",
            "view2_visible",
            "view2_commands",
            "view2_dynamic",
            "view2_dynamic_commands",
            "view3_visible",
            "view3_commands",
            "view3_dynamic",
            "view3_dynamic_commands",
            "fog_light_capped",
            "slot_overflow",
            "gi_points",
            "gi_points_lost",
            "held_buckets",
            "held_commands",
            "held_late",
            "held_views",
            "weather_particles",
            "weather_cpu",
        };

        /// One census count beside the limit it can hit.
        void writeCounted(Diagnostics::Json& json, std::string_view name, double count, double limit)
        {
            json.key(name).beginObject();
            json.key("count").value(count);
            json.key("limit").value(limit);
            json.endObject();
        }

#ifdef OPENMW_USE_VULKAN
        constexpr std::array<const char*, 5> sViewRoles = {
            "other",
            "main",
            "cascade",
            "actor slot",
            "world face",
        };

        constexpr std::array<const char*, static_cast<std::size_t>(GpuKind::Count)> sKindNames = {
            "static",
            "dynamic_transform",
            "skinned",
            "dynamic_mesh",
        };

        std::string rendererStateJson(const GpuScene& scene, const Clockwork::PresentState& present)
        {
            const GpuState state = scene.state();
            Diagnostics::Json json;
            json.beginObject();
            json.key("present").beginObject();
            json.key("width").value(static_cast<double>(present.mWidth));
            json.key("height").value(static_cast<double>(present.mHeight));
            json.key("images").value(static_cast<double>(present.mImages));
            json.key("mode").value(static_cast<double>(present.mMode));
            json.pair("state", std::string(Vulkan::swapchainStateName(present.mState)));
            json.key("device_mb").value(static_cast<double>(present.mDeviceBytes / (1024ull * 1024)));
            // Names the source of each interval scope.
            json.pair("clockwork.interval", "present wait, CPU clock");
            json.pair("clockwork.interval.display",
                present.mTimedStage.empty() ? "none" : "present timing, " + std::string(present.mTimedStage));
            json.endObject();
            json.key("instances").value(static_cast<double>(state.mInstances));
            json.key("instance_extent").value(static_cast<double>(state.mInstanceExtent));
            json.key("kinds").beginObject();
            for (std::size_t kind = 0; kind < sKindNames.size(); ++kind)
                json.key(sKindNames[kind]).value(static_cast<double>(state.mKinds[kind]));
            json.endObject();
            json.key("producers").beginObject();
            for (std::size_t producer = 0; producer < sProducerNames.size(); ++producer)
                json.key(sProducerNames[producer]).value(static_cast<double>(state.mProducers[producer]));
            json.endObject();
            json.key("chunks").value(static_cast<double>(state.mChunks));
            json.key("meshes").value(static_cast<double>(state.mMeshes));
            json.key("buckets").value(static_cast<double>(state.mBuckets));
            json.key("batches").value(static_cast<double>(state.mBatches));
            json.key("materials").value(static_cast<double>(state.mMaterials));
            json.key("point_lights").value(static_cast<double>(state.mPointLights));
            json.key("textures").value(static_cast<double>(state.mTextures));
            json.key("texture_bytes").value(static_cast<double>(state.mTextureBytes));
            json.key("texture_budget").value(static_cast<double>(state.mTextureBudget));
            json.key("texture_evictions").value(static_cast<double>(state.mTextureEvictions));
            json.key("mesh_bytes").value(static_cast<double>(state.mMeshBytes));
            json.key("mesh_budget").value(static_cast<double>(state.mMeshBudget));
            json.key("mesh_evictions").value(static_cast<double>(state.mMeshEvictions));
            json.key("mesh_refusals").value(static_cast<double>(state.mMeshRefusals));
            json.key("upload_bytes").value(static_cast<double>(state.mUploadBytes));
            json.key("view_cpu_bytes").value(static_cast<double>(state.mViewCpuBytes));
            json.key("sealed_frame_cpu_bytes").value(static_cast<double>(state.mSealedFrameCpuBytes));
            json.key("material_frame_cpu_bytes").value(static_cast<double>(state.mMaterialFrameCpuBytes));
            json.key("capture_batch_count").value(static_cast<double>(state.mCaptureBatchCount));
            json.key("capture_batch_capacity").value(static_cast<double>(state.mCaptureBatchCapacity));
            json.key("capture_entry_capacity").value(static_cast<double>(state.mCaptureEntryCapacity));
            json.key("staging_high_water").value(static_cast<double>(state.mStagingHigh));
            json.key("fallbacks").beginObject();
            json.key("pooled_sets").value(static_cast<double>(state.mPooledSets));
            json.key("staged_image_bytes").value(static_cast<double>(state.mStagedBytes));
            json.endObject();
            json.key("pipelines").value(static_cast<double>(state.mPipelines));
            json.key("compiles").value(static_cast<double>(state.mCompiles));
            json.key("pipelines_drawn").value(static_cast<double>(state.mPipelinesDrawn));
            json.key("skipped_ordered").value(static_cast<double>(state.mSkippedOrdered));
            json.key("skipped_program").value(static_cast<double>(state.mSkippedProgram));
            json.key("timeline").value(static_cast<double>(state.mTimeline));

            json.key("tiers").beginArray();
            for (const std::size_t textures : state.mTiers)
                json.value(static_cast<double>(textures));
            json.endArray();

            json.key("arenas").beginArray();
            for (const GpuState::Arena& arena : state.mArenas)
            {
                json.beginObject();
                json.pair("name", arena.mName);
                json.key("bytes").value(static_cast<double>(arena.mCapacity));
                json.endObject();
            }
            json.endArray();

            json.key("views").beginArray();
            for (const GpuState::View& view : state.mViews)
            {
                json.beginObject();
                json.pair("role", sViewRoles[static_cast<std::size_t>(view.mRole)]);
                if (view.mRole == GpuState::Role::Cascade)
                    json.key("cascade").value(static_cast<double>(view.mCascade));
                json.key("chunks").value(static_cast<double>(view.mChunks));
                json.key("instances_visible").value(static_cast<double>(view.mVisible));
                json.key("commands").value(static_cast<double>(view.mCommands));
                json.key("draws").value(static_cast<double>(view.mDraws));
                json.key("ordered_instances").value(static_cast<double>(view.mOrdered));
                json.key("dynamic_instances").value(static_cast<double>(view.mDynamic));
                json.key("dynamic_commands").value(static_cast<double>(view.mDynamicCommands));
                json.key("origin").beginArray();
                for (int axis = 0; axis < 3; ++axis)
                    json.value(view.mOrigin[axis]);
                json.endArray();
                json.key("planes").beginArray();
                for (std::uint32_t index = 0; index < view.mPlaneCount; ++index)
                {
                    const osg::Vec4f& plane = view.mPlanes[index];
                    json.beginArray();
                    for (int term = 0; term < 4; ++term)
                        json.value(static_cast<double>(plane[term]));
                    json.endArray();
                }
                json.endArray();
                json.endObject();
            }
            json.endArray();

            json.key("weather_particles").beginArray();
            for (const GpuState::Weather& weather : state.mWeather)
            {
                json.beginObject();
                json.pair("name", weather.mName);
                json.pair("path", weather.mFallback.empty() ? "gpu" : "cpu");
                if (!weather.mFallback.empty())
                    json.pair("fallback", weather.mFallback);
                json.key("alive").value(static_cast<double>(weather.mAlive));
                json.key("capacity").value(static_cast<double>(weather.mCapacity));
                json.endObject();
            }
            json.endArray();

            json.key("retired").beginArray();
            for (const GpuState::Retired& retired : state.mRetired)
            {
                json.beginObject();
                json.key("timeline").value(static_cast<double>(retired.mValue));
                json.key("materials").value(static_cast<double>(retired.mCount));
                json.endObject();
            }
            json.endArray();

            json.endObject();
            return json.text();
        }

        /// Device counts beside the device limits they can hit.
        void writeDeviceCensus(Diagnostics::Json& json, const Clockwork::Renderer& renderer, const GpuScene* scene)
        {
            const Vulkan::Device& device = renderer.device();
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            VkPhysicalDeviceVulkan12Properties vulkan12{};
            vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
            VkPhysicalDeviceProperties2 properties{};
            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties.pNext = &vulkan12;
            vkGetPhysicalDeviceProperties2(device.physical(), &properties);
            const VkPhysicalDeviceLimits& limits = properties.properties.limits;
            VmaTotalStatistics total{};
            vmaCalculateStatistics(device.allocator(), &total);
            const VkPhysicalDeviceMemoryProperties* memory = nullptr;
            vmaGetMemoryProperties(device.allocator(), &memory);
            std::vector<VmaBudget> budgets(memory->memoryHeapCount);
            vmaGetHeapBudgets(device.allocator(), budgets.data());

            writeCounted(json, "device_allocations", static_cast<double>(total.total.statistics.blockCount),
                static_cast<double>(limits.maxMemoryAllocationCount));
            json.key("allocations").value(static_cast<double>(total.total.statistics.allocationCount));
            json.key("allocation_bytes").value(static_cast<double>(total.total.statistics.allocationBytes));
            json.key("heaps").beginArray();
            for (std::uint32_t heap = 0; heap < memory->memoryHeapCount; ++heap)
            {
                json.beginObject();
                json.key("usage").value(static_cast<double>(budgets[heap].usage));
                json.key("budget").value(static_cast<double>(budgets[heap].budget));
                json.key("size").value(static_cast<double>(memory->memoryHeaps[heap].size));
                json.endObject();
            }
            json.endArray();
            writeCounted(json, "samplers", renderer.images().samplers(), limits.maxSamplerAllocationCount);
            const Vulkan::Set1& set = renderer.imageSet();
            json.key("image_set").beginObject();
            json.key("in_use").value(static_cast<double>(set.inUse()));
            json.key("high_water").value(static_cast<double>(set.highWater()));
            json.key("capacity").value(static_cast<double>(set.capacity()));
            json.key("stage_limit")
                .value(static_cast<double>(vulkan12.maxPerStageDescriptorUpdateAfterBindSampledImages));
            json.key("set_limit").value(static_cast<double>(vulkan12.maxDescriptorSetUpdateAfterBindSampledImages));
            json.endObject();
            json.key("pipelines_created").value(static_cast<double>(renderer.pipelineCache().stats().mCreated));
            if (scene != nullptr)
            {
                const GpuState state = scene->state();
                json.key("textures").value(static_cast<double>(state.mTextures));
                json.key("texture_bytes").value(static_cast<double>(state.mTextureBytes));
                json.key("texture_budget").value(static_cast<double>(state.mTextureBudget));
                json.key("staging_high_water").value(static_cast<double>(state.mStagingHigh));
                std::size_t retiring = 0;
                for (const GpuState::Retired& retired : state.mRetired)
                    retiring += retired.mCount;
                json.key("retiring_materials").value(static_cast<double>(retiring));
            }
        }

        std::string occlusionJson(const GpuScene& scene)
        {
            const GpuState::Occlusion occlusion = scene.state().mOcclusion;
            Diagnostics::Json json;
            json.beginObject();
            json.key("enabled").value(occlusion.mEnabled);
            json.key("instances_seeded").value(static_cast<double>(occlusion.mSeeded));
            json.key("instances_tested").value(static_cast<double>(occlusion.mTested));
            json.key("instances_hidden").value(static_cast<double>(occlusion.mHidden));
            // One entry per sun cascade.
            json.key("sun_casters_tested").beginArray();
            for (const std::uint32_t count : occlusion.mCastersTested)
                json.value(static_cast<double>(count));
            json.endArray();
            json.key("sun_casters_hidden").beginArray();
            for (const std::uint32_t count : occlusion.mCastersHidden)
                json.value(static_cast<double>(count));
            json.endArray();
            json.key("pyramid_width").value(static_cast<double>(occlusion.mWidth));
            json.key("pyramid_height").value(static_cast<double>(occlusion.mHeight));
            json.key("pyramid_levels").value(static_cast<double>(occlusion.mLevels));
            json.key("occluder_pixel_size").value(occlusion.mOccluderPixels);
            json.key("rectangle_texels").value(128.0);
            json.key("stored_depth").value("far zero");
            json.key("row_order").value("image rows, flipped from clip");
            json.key("exempt").beginArray();
            json.value("groundcover");
            json.value("sky");
            json.value("actors and captured parts");
            json.value("particles");
            json.value("first person");
            json.endArray();
            json.endObject();
            return json.text();
        }

        /// A drawn stage's source file; no text once it changed.
        struct StageSource
        {
            std::string mPath;
            std::optional<std::string> mText;
        };

        using StageSources = std::map<std::uint64_t, StageSource>;

        std::string_view targetName(Shader::SpirvTarget target)
        {
            switch (target)
            {
                case Shader::SpirvTarget::Vulkan12:
                    return "vulkan 1.2";
                case Shader::SpirvTarget::Vulkan13:
                    return "vulkan 1.3";
                case Shader::SpirvTarget::Vulkan14:
                    return "vulkan 1.4";
            }
            return "unknown";
        }

        StageSources stageSources(const std::vector<GpuState::Pipeline>& pipelines, Shader::ShaderManager& shaders)
        {
            StageSources sources;
            for (const GpuState::Pipeline& pipeline : pipelines)
            {
                const Shader::SpirvProgram& program = *pipeline.mProgram;
                if (!sources.contains(program.mVertexHash))
                    sources.emplace(program.mVertexHash,
                        StageSource{ std::format("shaders/{:016x}.vert", program.mVertexHash),
                            shaders.getSpirvSource(program, Shader::SpirvStage::Vertex) });
                if (!sources.contains(program.mFragmentHash))
                    sources.emplace(program.mFragmentHash,
                        StageSource{ std::format("shaders/{:016x}.frag", program.mFragmentHash),
                            shaders.getSpirvSource(program, Shader::SpirvStage::Fragment) });
            }
            return sources;
        }

        std::string shadersJson(const std::vector<GpuState::Pipeline>& pipelines, const StageSources& sources,
            const Vulkan::PipelineCache& cache)
        {
            Diagnostics::Json json;
            json.beginObject();
            json.pair("compiler", Shader::getSpirvCompilerVersion());
            json.key("pipelines").beginArray();
            for (const GpuState::Pipeline& pipeline : pipelines)
            {
                const Shader::SpirvProgram& program = *pipeline.mProgram;
                json.beginObject();
                json.pair("template", program.mTemplate);
                json.pair("target", targetName(program.mTarget));
                json.pair("vertex", std::format("{:016x}", program.mVertexHash));
                json.pair("fragment", std::format("{:016x}", program.mFragmentHash));
                json.key("cache_hit").value(program.mCacheHit);
                json.key("compile_us").value(static_cast<double>(program.mMicroseconds));
                json.key("build_us").value(static_cast<double>(pipeline.mBuildMicroseconds));
                if (!program.mLog.empty())
                    json.pair("log", program.mLog);
                json.key("defines").beginObject();
                for (const auto& [name, value] : program.mDefines)
                    json.pair(name, value);
                json.endObject();
                json.endObject();
            }
            json.endArray();
            json.key("sources").beginArray();
            for (const auto& [hash, source] : sources)
            {
                json.beginObject();
                json.pair("hash", std::format("{:016x}", hash));
                if (source.mText.has_value())
                {
                    json.pair("file", source.mPath);
                    json.key("bytes").value(static_cast<double>(source.mText->size()));
                }
                else
                    json.pair("absent", "templates or defines changed since compile");
                json.endObject();
            }
            json.endArray();
            const Vulkan::PipelineCacheStats stats = cache.stats();
            json.key("pipeline_cache").beginObject();
            json.pair("path", Diagnostics::maskHome(Files::pathToUnicodeString(cache.path())));
            json.key("loaded").value(cache.loaded());
            json.key("bytes").value(static_cast<double>(cache.bytes()));
            json.key("created").value(static_cast<double>(stats.mCreated));
            json.key("reported").value(static_cast<double>(stats.mReported));
            json.key("hits").value(static_cast<double>(stats.mHits));
            json.endObject();
            json.endObject();
            return json.text();
        }
#endif

        /// Asks an injected RenderDoc for the next frame.
        bool triggerRenderDoc()
        {
#if __has_include(<renderdoc_app.h>) && (defined(_WIN32) || defined(__linux__))
            static RENDERDOC_API_1_1_2* const api = []() -> RENDERDOC_API_1_1_2* {
#ifdef _WIN32
                HMODULE const library = GetModuleHandleA("renderdoc.dll");
                const auto getApi = library != nullptr
                    ? reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(library, "RENDERDOC_GetAPI"))
                    : nullptr;
#else
                void* const library = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
                const auto getApi = library != nullptr
                    ? reinterpret_cast<pRENDERDOC_GetAPI>(dlsym(library, "RENDERDOC_GetAPI"))
                    : nullptr;
#endif
                RENDERDOC_API_1_1_2* result = nullptr;
                if (getApi == nullptr || getApi(eRENDERDOC_API_Version_1_1_2, reinterpret_cast<void**>(&result)) != 1)
                    return nullptr;
                return result;
            }();
            if (api == nullptr)
                return false;
            api->TriggerCapture();
            return true;
#else
            return false;
#endif
        }

        double monotonicSeconds()
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        /// Stores a blob and counts it in the estimate.
        void addBlob(Diagnostics::Section& section, std::string path, std::string blob)
        {
            section.mEstimate += blob.size();
            section.mEntries.push_back(
                Diagnostics::SectionEntry{ std::move(path), [blob = std::move(blob)] { return blob; } });
        }

        Diagnostics::Section emptySection(
            std::string name, std::string letter, Diagnostics::Priority priority, std::size_t estimate = 0)
        {
            Diagnostics::Section section;
            section.mName = std::move(name);
            section.mLetter = std::move(letter);
            section.mPriority = priority;
            section.mEstimate = estimate;
            return section;
        }

        Diagnostics::Section makeSection(std::string name, std::string letter, Diagnostics::Priority priority,
            std::size_t estimate, std::string path, std::function<std::string()> serialize)
        {
            Diagnostics::Section section = emptySection(std::move(name), std::move(letter), priority, estimate);
            section.mEntries.push_back(Diagnostics::SectionEntry{ std::move(path), std::move(serialize) });
            return section;
        }

        Diagnostics::Section absentSection(
            std::string name, std::string letter, Diagnostics::Priority priority, std::string reason = {})
        {
            Diagnostics::Section section = emptySection(std::move(name), std::move(letter), priority);
            section.mAbsent = reason.empty() ? "renderer " + Diagnostics::runtime().mRendererEntry : std::move(reason);
            return section;
        }

#ifdef OPENMW_USE_VULKAN
        constexpr std::uint32_t sShadowMapSide = 512;

        /// Stored depth, as grey.
        std::string depthMapPng(
            std::span<const std::byte> bytes, std::uint32_t mapWidth, std::uint32_t mapHeight, bool screen = false)
        {
            // A screen depth is scaled and flipped.
            const std::size_t texels = std::size_t{ mapWidth } * mapHeight;
            if (texels == 0 || bytes.size() < texels * sizeof(float))
                return {};
            const std::uint32_t step = std::max<std::uint32_t>(1, mapWidth / sShadowMapSide);
            const int width = static_cast<int>((mapWidth + step - 1) / step);
            const int height = static_cast<int>((mapHeight + step - 1) / step);
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(width, height, 1, GL_RGB, GL_UNSIGNED_BYTE);
            const auto* const depth = reinterpret_cast<const float*>(bytes.data());
            const auto curve = [screen](float value) {
                value = std::clamp(value, 0.f, 1.f);
                return screen ? std::sqrt(std::sqrt(value)) : value;
            };
            float scale = 255.f;
            if (screen)
            {
                const float peak = curve(*std::max_element(depth, depth + texels));
                scale = peak > 0.f ? 255.f / peak : 0.f;
            }
            for (int row = 0; row < height; ++row)
            {
                unsigned char* const target = image->data(0, row);
                for (int column = 0; column < width; ++column)
                {
                    // The main pass stores rows inverted.
                    const int line = screen ? height - 1 - row : row;
                    const std::size_t source
                        = (static_cast<std::size_t>(line) * step) * mapWidth + static_cast<std::size_t>(column) * step;
                    const float value = curve(source < texels ? depth[source] : 1.f);
                    const auto grey = static_cast<unsigned char>(std::min(value * scale, 255.f));
                    target[column * 3 + 0] = grey;
                    target[column * 3 + 1] = grey;
                    target[column * 3 + 2] = grey;
                }
            }
            image->dirty();
            return encodeImage(*image, "png", 0);
        }
#endif

#ifdef OPENMW_USE_VULKAN
        /// Whether a cell lies inside the atlas.
        bool cellInside(
            std::span<const std::byte> bytes, std::uint32_t mapWidth, std::uint32_t mapHeight, int x, int y, int size)
        {
            const std::size_t texels = std::size_t{ mapWidth } * mapHeight;
            return size > 0 && x >= 0 && y >= 0 && static_cast<std::uint32_t>(x + size) <= mapWidth
                && static_cast<std::uint32_t>(y + size) <= mapHeight && bytes.size() >= texels * sizeof(float);
        }

        /// One atlas cell as 16-bit grey, rows as stored.
        std::string cellPgm(
            std::span<const std::byte> bytes, std::uint32_t mapWidth, std::uint32_t mapHeight, int x, int y, int size)
        {
            if (!cellInside(bytes, mapWidth, mapHeight, x, y, size))
                return {};
            const auto* const depth = reinterpret_cast<const float*>(bytes.data());
            std::string out = std::format("P5\n{} {}\n65535\n", size, size);
            out.reserve(out.size() + std::size_t{ 2 } * size * size);
            for (int row = 0; row < size; ++row)
                for (int column = 0; column < size; ++column)
                {
                    const std::size_t at = std::size_t{ static_cast<std::uint32_t>(y + row) } * mapWidth
                        + static_cast<std::uint32_t>(x + column);
                    const float value = std::clamp(depth[at], 0.f, 1.f);
                    const auto grey = static_cast<std::uint16_t>(std::lround(value * 65535.f));
                    out.push_back(static_cast<char>(grey >> 8));
                    out.push_back(static_cast<char>(grey & 0xff));
                }
            return out;
        }

        /// Texels of a cell below the clear depth.
        double cellTexels(
            std::span<const std::byte> bytes, std::uint32_t mapWidth, std::uint32_t mapHeight, int x, int y, int size)
        {
            if (!cellInside(bytes, mapWidth, mapHeight, x, y, size))
                return 0;
            const auto* const depth = reinterpret_cast<const float*>(bytes.data());
            std::size_t count = 0;
            for (int row = 0; row < size; ++row)
                for (int column = 0; column < size; ++column)
                {
                    const std::size_t at = std::size_t{ static_cast<std::uint32_t>(y + row) } * mapWidth
                        + static_cast<std::uint32_t>(x + column);
                    count += depth[at] < 1.f;
                }
            return static_cast<double>(count);
        }

        /// The screen depth level a capture keeps.
        struct DepthImage
        {
            int mLevel = -1;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
        };

        /// Where a cascade's float crop sits in its map.
        struct CascadeCrop
        {
            std::uint32_t mX = 0;
            std::uint32_t mY = 0;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            /// The view point's texel, unclamped.
            osg::Vec2d mCentre;
        };

        float halfFloat(std::uint16_t bits)
        {
            const float sign = (bits & 0x8000u) != 0 ? -1.f : 1.f;
            const std::uint32_t exponent = (bits >> 10) & 0x1fu;
            const std::uint32_t mantissa = bits & 0x3ffu;
            if (exponent == 0)
                return sign * std::ldexp(static_cast<float>(mantissa), -24);
            if (exponent == 31)
                return sign * (mantissa == 0 ? std::numeric_limits<float>::infinity() : 0.f);
            return sign * std::ldexp(static_cast<float>(mantissa | 0x400u), static_cast<int>(exponent) - 25);
        }

        /// One target's image entry; the projection linearises depth.
        void addTarget(const Clockwork::TargetCapture& target, const osg::Matrixd& projection, double far,
            Diagnostics::Section& images, Diagnostics::Json& json)
        {
            // Every main view target stores its rows top-down.
            const bool world = target.mName.starts_with("world_shadow_");
            const bool screen = target.mName != "precipitation_depth" && !world;
            json.beginObject();
            json.pair("name", target.mName);
            json.pair("source_format", static_cast<double>(target.mSourceFormat));
            json.pair("readback_format", static_cast<double>(target.mFormat));
            json.key("source").beginArray();
            json.value(static_cast<double>(target.mSourceWidth)).value(static_cast<double>(target.mSourceHeight));
            json.endArray();
            if (target.mFormat == VK_FORMAT_D32_SFLOAT)
            {
                if (world)
                {
                    const std::string path = "images/target_" + target.mName + ".f32";
                    std::string raw(reinterpret_cast<const char*>(target.mBytes.data()), target.mBytes.size());
                    json.pair("raw", path);
                    json.pair("raw_encoding", "IEEE754 float32 stored depth");
                    json.pair("byte_order", std::endian::native == std::endian::little ? "little" : "big");
                    json.pair("row_order", "top-down");
                    json.key("raw_bytes").value(static_cast<double>(raw.size()));
                    addBlob(images, path, std::move(raw));
                }
                // Nearest texel, at most the target width.
                const std::uint32_t width = std::min(target.mWidth, Clockwork::sTargetWidth);
                const std::uint32_t height = std::max<std::uint32_t>(1, target.mHeight * width / target.mWidth);
                std::string out = std::format("P5\n{} {}\n65535\n", width, height);
                for (std::uint32_t row = 0; row < height; ++row)
                    for (std::uint32_t column = 0; column < width; ++column)
                    {
                        const std::size_t x
                            = (std::size_t{ column } * 2 + 1) * target.mWidth / (std::size_t{ width } * 2);
                        const std::size_t y
                            = (std::size_t{ row } * 2 + 1) * target.mHeight / (std::size_t{ height } * 2);
                        float stored = 0;
                        std::memcpy(
                            &stored, target.mBytes.data() + (y * target.mWidth + x) * sizeof(float), sizeof(float));
                        double value = std::clamp(static_cast<double>(stored), 0.0, 1.0);
                        if (screen)
                        {
                            // Reversed: far is zero.
                            const double ndc = 1.0 - 2.0 * value;
                            const double distance = projection(3, 2) / (ndc + projection(2, 2));
                            value = stored > 0.f ? std::clamp(distance / far, 0.0, 1.0) : 1.0;
                        }
                        const auto grey = static_cast<std::uint16_t>(std::lround(value * 65535.0));
                        out.push_back(static_cast<char>(grey >> 8));
                        out.push_back(static_cast<char>(grey & 0xff));
                    }
                const std::string path = "images/target_" + target.mName + ".pgm";
                json.pair("file", path);
                json.key("size").beginArray().value(static_cast<double>(width)).value(static_cast<double>(height));
                json.endArray();
                json.pair("encoding", screen ? "view distance over far, 16-bit" : "stored depth, 16-bit");
                json.key("far").value(screen ? far : 0.0);
                addBlob(images, path, std::move(out));
                json.endObject();
                return;
            }

            // Quarter stops from 2^-10 to 2^6.
            constexpr int bins = 64;
            std::array<double, bins> histogram{};
            double below = 0;
            double above = 0;
            double sum = 0;
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(
                static_cast<int>(target.mWidth), static_cast<int>(target.mHeight), 1, GL_RGB, GL_UNSIGNED_BYTE);
            for (std::uint32_t row = 0; row < target.mHeight; ++row)
            {
                // osgDB writes image rows bottom up.
                unsigned char* const line = image->data(0, static_cast<int>(target.mHeight - 1 - row));
                for (std::uint32_t column = 0; column < target.mWidth; ++column)
                {
                    std::array<std::uint16_t, 4> texel{};
                    std::memcpy(texel.data(),
                        target.mBytes.data() + (std::size_t{ row } * target.mWidth + column) * sizeof(texel),
                        sizeof(texel));
                    std::array<float, 3> colour{};
                    for (int channel = 0; channel < 3; ++channel)
                    {
                        colour[channel] = halfFloat(texel[channel]);
                        line[column * 3 + channel]
                            = static_cast<unsigned char>(std::lround(std::clamp(colour[channel], 0.f, 1.f) * 255.f));
                    }
                    const double luminance = 0.2126 * colour[0] + 0.7152 * colour[1] + 0.0722 * colour[2];
                    sum += luminance;
                    const double bin = std::floor((std::log2(std::max(luminance, 1e-30)) + 10.0) * 4.0);
                    if (bin < 0)
                        ++below;
                    else if (bin >= bins)
                        ++above;
                    else
                        ++histogram[static_cast<std::size_t>(bin)];
                }
            }
            image->dirty();
            std::string png = encodeImage(*image, "png", 0);
            const std::string path = "images/target_" + target.mName + ".png";
            json.pair("file", path);
            json.key("size").beginArray();
            json.value(static_cast<double>(target.mWidth)).value(static_cast<double>(target.mHeight));
            json.endArray();
            json.pair("encoding", "8-bit, clamped to one");
            const double texels = static_cast<double>(target.mWidth) * target.mHeight;
            json.key("mean_luminance").value(texels > 0 ? sum / texels : 0.0);
            json.key("histogram").beginObject();
            json.pair("bins", "log2 luminance, quarter stops from -10");
            json.key("below").value(below);
            json.key("above").value(above);
            json.key("counts").beginArray();
            for (const double count : histogram)
                json.value(count);
            json.endArray();
            json.endObject();
            addBlob(images, path, std::move(png));
            json.endObject();
        }

        /// The image centre's surface in view space, else the eye.
        osg::Vec3d centreViewPoint(const std::vector<Clockwork::PyramidLevel>& pyramid, const osg::Matrixd& projection)
        {
            if (pyramid.empty() || pyramid[0].mWidth == 0 || pyramid[0].mHeight == 0)
                return osg::Vec3d();
            const Clockwork::PyramidLevel& level = pyramid[0];
            const std::size_t at = std::size_t{ level.mHeight / 2 } * level.mWidth + level.mWidth / 2;
            float stored = 0;
            std::memcpy(&stored, level.mDepth.data() + at * sizeof(float), sizeof(float));
            // Stored depth is reversed: far is zero.
            if (!(stored > 0.f))
                return osg::Vec3d();
            const osg::Vec4d clip = osg::Vec4d(0, 0, 1.0 - 2.0 * stored, 1) * osg::Matrixd::inverse(projection);
            return clip.w() != 0 ? osg::Vec3d(clip.x(), clip.y(), clip.z()) / clip.w() : osg::Vec3d();
        }

        /// A float crop of the map around a view point.
        std::string cascadeCrop(const Clockwork::ShadowCapture& cascade, const osg::Vec3d& viewPoint, CascadeCrop& crop)
        {
            constexpr std::uint32_t side = 1024;
            const osg::Vec4d texture = osg::Vec4d(viewPoint, 1) * osg::Matrixd(cascade.mShadowSpace);
            const double u = texture.w() > 0 ? texture.x() / texture.w() : 0.5;
            const double v = texture.w() > 0 ? texture.y() / texture.w() : 0.5;
            crop.mCentre = osg::Vec2d(u * cascade.mWidth, v * cascade.mHeight);
            crop.mWidth = std::min(side, cascade.mWidth);
            crop.mHeight = std::min(side, cascade.mHeight);
            const auto corner = [](double at, std::uint32_t size, std::uint32_t span) {
                const double first = std::floor(at * size) - span / 2;
                return static_cast<std::uint32_t>(std::clamp(first, 0.0, static_cast<double>(size - span)));
            };
            crop.mX = corner(u, cascade.mWidth, crop.mWidth);
            crop.mY = corner(v, cascade.mHeight, crop.mHeight);
            std::string out(std::size_t{ crop.mWidth } * crop.mHeight * sizeof(float), '\0');
            const std::size_t rowBytes = std::size_t{ crop.mWidth } * sizeof(float);
            for (std::uint32_t row = 0; row < crop.mHeight; ++row)
                std::memcpy(out.data() + row * rowBytes,
                    cascade.mDepth.data() + (std::size_t{ crop.mY + row } * cascade.mWidth + crop.mX) * sizeof(float),
                    rowBytes);
            return out;
        }
#endif

        /// Stamps the rows, then encodes under the stem.
        std::string finishImage(osg::Image& image, const std::array<std::string, 3>& lines, bool stamp, bool lossless,
            std::string_view stem, std::string& path, Diagnostics::WatermarkRect& rect)
        {
            if (stamp)
            {
                rect = Diagnostics::drawWatermark(image.data(), image.s(), image.t(), 3, lines);
                image.dirty();
            }
            const std::string comment = lines[0] + "\n" + lines[1] + "\n" + lines[2];
            const std::string png = encodeImage(image, "png", 0);
            if (lossless || png.size() < sPngLimit)
            {
                path = std::string(stem) + ".png";
                return Diagnostics::insertPngComment(png, comment);
            }
            path = std::string(stem) + ".jpg";
            return Diagnostics::insertJpegComment(encodeImage(image, "jpg", 90), comment);
        }

        // Names a content file by its head.
        std::string headerHash(const std::filesystem::path& path)
        {
            std::ifstream stream(path, std::ios::binary);
            if (!stream)
                return "unknown";
            std::array<char, 4096> head{};
            stream.read(head.data(), head.size());
            const auto read = static_cast<uInt>(stream.gcount());
            std::array<char, 16> text{};
            std::snprintf(text.data(), text.size(), "%08x",
                static_cast<unsigned>(crc32(0, reinterpret_cast<const Bytef*>(head.data()), read)));
            return text.data();
        }

        template <class Vector>
        void writeVector(Diagnostics::Json& json, std::string_view name, const Vector& vector)
        {
            json.key(name).beginArray();
            for (int index = 0; index < Vector::num_components; ++index)
                json.value(vector[index]);
            json.endArray();
        }

        void writeMatrix(Diagnostics::Json& json, std::string_view name, const osg::Matrixf& matrix)
        {
            json.key(name).beginArray();
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    json.value(matrix(row, column));
            json.endArray();
        }

#ifdef OPENMW_USE_VULKAN
        void writeWorldShadows(Diagnostics::Json& json, const Clockwork::WorldCapture& world)
        {
            json.key("world_shadows").beginObject();
            json.key("mapped").value(static_cast<double>(world.mMapped));
            json.key("face_size").value(static_cast<double>(world.mFaceSize));
            json.key("queued_faces").value(static_cast<double>(world.mQueued));
            json.key("drawn_faces").value(static_cast<double>(world.mDrawn));
            json.key("moving_cube").value(static_cast<double>(world.mMoved));
            json.key("readback_budget").value(static_cast<double>(Clockwork::sWorldReadbackBytes));
            json.pair("face_order", "+X,-X,+Y,-Y,+Z,-Z");
            json.key("lights_in_view").beginObject();
            json.key("under_96").value(static_cast<double>(world.mClasses[0]));
            json.key("under_256").value(static_cast<double>(world.mClasses[1]));
            json.key("beyond_256").value(static_cast<double>(world.mClasses[2]));
            json.endObject();
            json.key("cubes").beginArray();
            for (std::size_t index = 0; index < world.mStatus.size(); ++index)
            {
                const SceneUtil::WorldShadowManager::Status& status = world.mStatus[index];
                if (status.mLight < 0)
                    continue;
                const SceneUtil::WorldShadowManager::Record& record = world.mRecords[index];
                json.beginObject();
                json.key("cube").value(static_cast<double>(index));
                json.key("light").value(static_cast<double>(status.mLight));
                json.key("score").value(status.mScore);
                json.key("reach").value(status.mReach);
                json.key("weight").value(record.mWeight);
                json.key("layer").value(static_cast<double>(record.mLayer));
                json.key("depth_scale").value(record.mDepthScale);
                json.key("depth_bias").value(record.mDepthBias);
                json.key("source_radius").value(record.mSource);
                json.key("open_faces").value(static_cast<double>(record.mOpen));
                json.key("standing_faces").value(static_cast<double>(status.mValid));
                json.key("moving").value(status.mMoving);
                json.key("fine").value(status.mFine);
                writeVector(json, "origin", record.mOrigin);
                json.endObject();
            }
            json.endArray();
            json.key("faces").beginArray();
            for (const auto& face : world.mFaces)
            {
                json.beginObject();
                json.key("cube").value(static_cast<double>(face.mCube));
                json.key("face").value(static_cast<double>(face.mFace));
                json.key("layer").value(static_cast<double>(face.mLayer));
                json.key("fine").value(face.mFine);
                if (!face.mTarget.empty())
                    json.pair("target", face.mTarget);
                else
                    json.pair("omitted", face.mOmitted);
                json.key("written").value(face.mWrite.mWritten);
                if (face.mWrite.mWritten)
                {
                    json.key("last_write_frame").value(static_cast<double>(face.mWrite.mFrame));
                    json.key("last_write_simulation_time").value(face.mWrite.mSimulationTime);
                    json.key("complete").value(face.mWrite.mComplete);
                    writeMatrix(json, "view", face.mWrite.mView);
                    writeMatrix(json, "projection", face.mWrite.mProjection);
                }
                json.pair("last_write_materials", "unavailable");
                json.endObject();
            }
            json.endArray();
            json.endObject();
        }

        void writeSlotGrid(
            Diagnostics::Json& json, const Clockwork::ShadowState& state, const std::vector<std::uint32_t>& grid)
        {
            constexpr std::size_t planeWords = SceneUtil::sSlotPlanes * 4;
            const std::size_t head = std::size_t{ Vulkan::Bindings::sShadowSlots } * planeWords;
            json.key("slot_grid").beginObject();
            json.key("head_words").value(static_cast<double>(head));
            json.key("clusters").value(static_cast<double>(grid.size() > head ? grid.size() - head : 0));
            json.key("planes").beginArray();
            const std::size_t live = std::min<std::size_t>(
                std::max(state.mLocalCount, 0), grid.size() >= head ? Vulkan::Bindings::sShadowSlots : 0);
            for (std::size_t slot = 0; slot < live; ++slot)
            {
                json.beginArray();
                for (std::size_t word = 0; word < planeWords; ++word)
                    json.value(std::bit_cast<float>(grid[slot * planeWords + word]));
                json.endArray();
            }
            json.endArray();
            // A set bit skips that slot in the cluster.
            json.key("skip").beginArray();
            for (std::size_t index = head; index < grid.size(); ++index)
                json.value(static_cast<double>(grid[index]));
            json.endArray();
            json.endObject();
        }

        std::string shadowsJson(const Clockwork::ShadowState& state, const std::vector<std::uint32_t>& grid,
            const DepthImage& depth, const std::array<CascadeCrop, Vulkan::Bindings::sShadowCascades>& crops,
            std::string_view cropCentre)
        {
            Diagnostics::Json json;
            json.beginObject();
            json.key("enabled").value(state.mEnabled);
            json.key("maximum_distance").value(state.mDistance);
            json.key("fade_start").value(state.mFade);
            json.key("polygon_offset_factor").value(state.mOffsetFactor);
            json.key("polygon_offset_units").value(state.mOffsetUnits);
            json.key("front_face_culling").value(state.mFrontFaceCulling);
            json.key("stored_depth").value("near zero");
            json.key("casting_compare").value("less");
            json.key("sampler_compare").value("less or equal");
            json.key("slot_params").beginObject();
            json.key("count").value(static_cast<double>(state.mLocalCount));
            writeVector(json, "reach", state.mLocalReach);
            json.key("floor_margin").value(state.mLocalFloor);
            json.key("normal_offset").value(state.mLocalNormalOffset);
            json.key("blockers").value(state.mLocalBlockers);
            json.endObject();
            json.key("depth_image").beginObject();
            json.key("present").value(depth.mLevel >= 0);
            json.key("level").value(static_cast<double>(depth.mLevel));
            json.key("width").value(static_cast<double>(depth.mWidth));
            json.key("height").value(static_cast<double>(depth.mHeight));
            json.key("layout").value("float32 little endian, rows top-down");
            json.key("stored").value("far zero");
            json.endObject();
            json.key("cascades").beginArray();
            for (std::size_t index = 0; index < state.mCascades.size(); ++index)
            {
                const Clockwork::ShadowCapture& cascade = state.mCascades[index];
                json.beginObject();
                json.key("drawn").value(cascade.mDrawn);
                json.key("width").value(static_cast<double>(cascade.mWidth));
                json.key("height").value(static_cast<double>(cascade.mHeight));
                const CascadeCrop& crop = crops[index];
                if (crop.mWidth != 0)
                {
                    json.key("float_crop").beginObject();
                    json.pair("file", std::format("images/shadow{}.f32", index));
                    json.key("x").value(static_cast<double>(crop.mX));
                    json.key("y").value(static_cast<double>(crop.mY));
                    json.key("width").value(static_cast<double>(crop.mWidth));
                    json.key("height").value(static_cast<double>(crop.mHeight));
                    json.pair("centre", cropCentre);
                    json.key("centre_texel").beginArray().value(crop.mCentre.x()).value(crop.mCentre.y()).endArray();
                    json.pair("layout", "float32 little endian, rows as stored");
                    json.endObject();
                }
                writeMatrix(json, "shadow_space", cascade.mShadowSpace);
                writeMatrix(json, "valid_region", cascade.mValidRegion);
                writeMatrix(json, "view", osg::Matrixf(cascade.mView));
                writeMatrix(json, "projection", osg::Matrixf(cascade.mProjection));
                json.endObject();
            }
            json.endArray();
            json.key("packet_frame").value(static_cast<double>(state.mPacketFrame));
            json.key("slot_frame").value(static_cast<double>(state.mSlotFrame));
            json.key("mask_frame").value(static_cast<double>(state.mMaskFrame));
            json.key("atlas_frame").value(static_cast<double>(state.mAtlasFrame));
            json.key("image_frame").value(static_cast<double>(state.mImageFrame));
            json.key("slots").beginArray();
            for (std::size_t index = 0; index < state.mSlots.size(); ++index)
            {
                const Clockwork::SlotCapture& slot = state.mSlots[index];
                if (!slot.mDrawn && slot.mWeight == 0.f)
                    continue;
                json.beginObject();
                json.key("slot").value(static_cast<double>(index));
                json.key("caster").value(slot.mCaster);
                json.key("limb").value(slot.mLimb);
                json.key("light").value(static_cast<double>(slot.mLight));
                json.key("weight").value(slot.mWeight);
                json.key("drawn").value(slot.mDrawn);
                json.key("x").value(static_cast<double>(slot.mX));
                json.key("y").value(static_cast<double>(slot.mY));
                json.key("size").value(static_cast<double>(slot.mSize));
                json.key("mapped").value(slot.mMapped);
                json.key("reach").value(slot.mReach);
                json.key("light_radius").value(slot.mLightRadius);
                json.key("source_radius").value(slot.mSourceRadius);
                writeVector(json, "caster_position", slot.mCasterPosition);
                writeVector(json, "light_position", slot.mLightPosition);
                writeVector(json, "volume", slot.mVolume);
                writeVector(json, "projection_params", slot.mProjectionParams);
                writeVector(json, "rect", slot.mRect);
                json.key("passes").beginArray();
                for (std::size_t pass = 0; pass < slot.mPasses.size(); ++pass)
                {
                    const Clockwork::SlotPassCapture& slotPass = slot.mPasses[pass];
                    const Clockwork::ShadowCapture& atlas = state.mAtlas[pass];
                    json.beginObject();
                    json.key("recorded").value(slotPass.mRecorded);
                    json.key("cleared").value(slotPass.mCleared);
                    json.key("ranges").value(static_cast<double>(slotPass.mRanges));
                    json.key("commands").value(static_cast<double>(slotPass.mCommands));
                    json.key("texels").value(
                        cellTexels(atlas.mDepth, atlas.mWidth, atlas.mHeight, slot.mX, slot.mY, slot.mSize));
                    json.endObject();
                }
                json.endArray();
                writeMatrix(json, "view", osg::Matrixf(slot.mView));
                writeMatrix(json, "projection", osg::Matrixf(slot.mProjection));
                writeMatrix(json, "atlas_matrix", slot.mMatrix);
                json.endObject();
            }
            json.endArray();
            writeSlotGrid(json, state, grid);
            json.key("atlas").beginObject();
            json.key("width").value(static_cast<double>(state.mAtlas[0].mWidth));
            json.key("height").value(static_cast<double>(state.mAtlas[0].mHeight));
            json.key("drawn").value(state.mAtlas[0].mDrawn);
            json.endObject();
            writeWorldShadows(json, state.mWorld);
            json.endObject();
            return json.text();
        }
#endif

        void writeEvents(Diagnostics::Json& json, const std::vector<Diagnostics::Event>& events)
        {
            json.key("events").beginArray();
            for (const Diagnostics::Event& event : events)
            {
                json.beginObject();
                json.key("frame").value(static_cast<double>(event.mFrame));
                json.key("time").value(event.mWallTime);
                json.pair("kind", event.mKind);
                json.pair("text", event.mText);
                json.endObject();
            }
            json.endArray();
        }

        // The player's cell, absent without a game.
        const MWWorld::CellStore* playerCell()
        {
            if (MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame)
                return nullptr;
            const MWWorld::Ptr player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            return player.isEmpty() ? nullptr : player.getCell();
        }

#ifdef OPENMW_USE_VULKAN
        // The selection line the instance table opens with.
        std::string selectionOf(const std::string& table)
        {
            constexpr std::string_view key = "\"selection\":\"";
            const std::size_t at = table.find(key);
            if (at == std::string::npos)
                return "selection unknown";
            const std::size_t first = at + key.size();
            const std::size_t last = table.find('"', first);
            return "instances: " + table.substr(first, last - first);
        }

        // Where the instance table measures from.
        osg::Vec3d playerPosition()
        {
            if (playerCell() == nullptr)
                return {};
            const MWWorld::Ptr player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            const ESM::Position& position = player.getRefData().getPosition();
            return { position.pos[0], position.pos[1], position.pos[2] };
        }
#endif

        using CommandLine = std::vector<std::pair<std::string, std::string>>;

        const std::string* commandLineValue(std::string_view category, std::string_view name, const CommandLine& line)
        {
            const std::string key = std::string(category) + "/" + std::string(name);
            const auto found
                = std::find_if(line.begin(), line.end(), [&](const auto& entry) { return entry.first == key; });
            return found == line.end() ? nullptr : &found->second;
        }

        std::string_view settingSource(std::string_view category, std::string_view name, const CommandLine& commandLine)
        {
            if (commandLineValue(category, name, commandLine) != nullptr)
                return "command line";
            if (Settings::Manager::mUserSettings.contains(std::make_pair(category, name)))
                return "user";
            return "default";
        }

        constexpr std::size_t sNoSection = std::numeric_limits<std::size_t>::max();

        /// What the writer thread turns into sections.
        struct CaptureInputs
        {
            osg::ref_ptr<osg::Image> mImage;
            osg::ref_ptr<osg::Image> mGui;
            std::string mImageError;
            bool mWantGui = false;
            bool mStamp = false;
            /// Developer captures keep PNG at any size.
            bool mLossless = false;
            std::size_t mImagesAt = sNoSection;
#ifdef OPENMW_USE_VULKAN
            Clockwork::CapturedFrame mFrame;
            Clockwork::ShadowState mShadows;
            std::vector<Clockwork::PyramidLevel> mPyramid;
            std::vector<std::uint32_t> mSlotGrid;
            std::vector<Clockwork::TargetCapture> mTargets;
            osg::Matrixd mProjection;
            double mFar = 0;
            std::shared_ptr<GpuScene::CaptureTables> mTables;
            /// Instances the trace touched, kept in the table.
            std::vector<std::uint32_t> mKeep;
            osg::Vec3d mPlayer;
            std::vector<GpuState::Pipeline> mPipelines;
            Shader::ShaderManager* mShaderManager = nullptr;
            const Vulkan::PipelineCache* mCache = nullptr;
            bool mClockwork = false;
            std::size_t mStateAt = sNoSection;
            std::size_t mShadowsAt = sNoSection;
            std::size_t mShadersAt = sNoSection;
            std::size_t mSourcesAt = sNoSection;
#endif
        };

        /// Encodes the frame; the writer thread runs this.
        void addFrameImages(CaptureInputs& in, Diagnostics::Manifest& manifest, Diagnostics::Section& images)
        {
#ifdef OPENMW_USE_VULKAN
            if (in.mImage == nullptr && in.mFrame.mFresh)
            {
                in.mImage = new osg::Image;
                Clockwork::toImage(in.mFrame.mImage, *in.mImage);
            }
            if (in.mGui == nullptr && in.mFrame.mFreshGui)
            {
                in.mGui = new osg::Image;
                Clockwork::toImage(in.mFrame.mGui, *in.mGui);
            }
            in.mFrame = {};
#endif
            std::string image;
            if (in.mImage == nullptr)
            {
                manifest.mImage = "images/final.png";
                if (in.mImageError.empty())
                    in.mImageError = "No frame to read back";
            }
            else
            {
                Diagnostics::WatermarkRect rect;
                image = finishImage(*in.mImage, manifest.mWatermarkLines, in.mStamp, in.mLossless, "images/final",
                    manifest.mImage, rect);
                manifest.mWatermarkX = rect.mX;
                manifest.mWatermarkY = rect.mY;
                manifest.mWatermarkWidth = rect.mWidth;
                manifest.mWatermarkHeight = rect.mHeight;
            }
            images.mEstimate += image.size();
            images.mEntries.push_back(
                Diagnostics::SectionEntry{ manifest.mImage, [image = std::move(image), error = in.mImageError] {
                                              if (!error.empty())
                                                  throw std::runtime_error(error);
                                              return image;
                                          } });
            if (!in.mWantGui || in.mImage == nullptr)
                return;
            if (in.mGui == nullptr || in.mGui->data() == nullptr)
            {
                Log(Debug::Warning) << "The capture has no GUI image";
                return;
            }
            Diagnostics::WatermarkRect rect;
            std::string gui = finishImage(*in.mGui, manifest.mWatermarkLines, in.mStamp, in.mLossless,
                "images/final_gui", manifest.mGuiImage, rect);
            addBlob(images, manifest.mGuiImage, std::move(gui));
        }

#ifdef OPENMW_USE_VULKAN
        /// Encodes maps and targets; the writer thread runs this.
        void addRendererSections(
            CaptureInputs& in, Diagnostics::Manifest& manifest, std::vector<Diagnostics::Section>& sections)
        {
            Diagnostics::Section& images = sections[in.mImagesAt];
            const Clockwork::ShadowState& shadows = in.mShadows;
            const std::vector<Clockwork::PyramidLevel>& pyramid = in.mPyramid;
            const osg::Vec3d viewPoint = centreViewPoint(pyramid, in.mProjection);
            const std::string_view cropCentre = viewPoint == osg::Vec3d() ? "eye" : "image centre";
            std::array<CascadeCrop, Vulkan::Bindings::sShadowCascades> crops{};
            for (std::size_t cascade = 0; cascade < shadows.mCascades.size(); ++cascade)
            {
                if (shadows.mCascades[cascade].mDepth.empty())
                    continue;
                std::string map = depthMapPng(shadows.mCascades[cascade].mDepth, shadows.mCascades[cascade].mWidth,
                    shadows.mCascades[cascade].mHeight);
                if (map.empty())
                    continue;
                addBlob(images, "images/shadow" + std::to_string(cascade) + ".png", std::move(map));
                addBlob(images, std::format("images/shadow{}.f32", cascade),
                    cascadeCrop(shadows.mCascades[cascade], viewPoint, crops[cascade]));
            }
            for (std::size_t pass = 0; pass < shadows.mAtlas.size(); ++pass)
            {
                if (shadows.mAtlas[pass].mDepth.empty())
                    continue;
                std::string map = depthMapPng(
                    shadows.mAtlas[pass].mDepth, shadows.mAtlas[pass].mWidth, shadows.mAtlas[pass].mHeight);
                if (map.empty())
                    continue;
                addBlob(images, "images/slots" + std::to_string(pass) + ".png", std::move(map));
            }
            for (std::size_t index = 0; index < shadows.mSlots.size(); ++index)
            {
                const Clockwork::SlotCapture& slot = shadows.mSlots[index];
                if (!slot.mDrawn)
                    continue;
                for (std::size_t pass = 0; pass < shadows.mAtlas.size(); ++pass)
                {
                    const Clockwork::ShadowCapture& atlas = shadows.mAtlas[pass];
                    std::string cell = cellPgm(atlas.mDepth, atlas.mWidth, atlas.mHeight, slot.mX, slot.mY, slot.mSize);
                    if (cell.empty())
                        continue;
                    addBlob(images, std::format("images/slot{}_pass{}.pgm", index, pass), std::move(cell));
                }
            }
            DepthImage depthImage;
            for (std::size_t level = 0; level < pyramid.size(); ++level)
            {
                std::string map
                    = depthMapPng(pyramid[level].mDepth, pyramid[level].mWidth, pyramid[level].mHeight, true);
                if (map.empty())
                    continue;
                addBlob(images, "images/hiz" + std::to_string(level) + ".png", std::move(map));
                // The largest level under four megabytes.
                constexpr std::size_t depthLimit = std::size_t{ 4 } * 1024 * 1024;
                if (depthImage.mLevel >= 0 || pyramid[level].mDepth.size() > depthLimit)
                    continue;
                depthImage.mLevel = static_cast<int>(level);
                depthImage.mWidth = pyramid[level].mWidth;
                depthImage.mHeight = pyramid[level].mHeight;
                addBlob(images, "images/depth.f32",
                    std::string(
                        reinterpret_cast<const char*>(pyramid[level].mDepth.data()), pyramid[level].mDepth.size()));
            }
            if (in.mClockwork)
            {
                Diagnostics::Json targets;
                targets.beginObject();
                targets.key("targets").beginArray();
                for (const Clockwork::TargetCapture& target : in.mTargets)
                    addTarget(target, in.mProjection, in.mFar, images, targets);
                targets.endArray();
                targets.endObject();
                images.mEntries.push_back(
                    Diagnostics::SectionEntry{ "targets.json", [text = targets.text()] { return text; } });
            }

            if (in.mShadowsAt != sNoSection)
                sections[in.mShadowsAt].mEntries.push_back(Diagnostics::SectionEntry{ "shadows.json",
                    [shadows = std::move(in.mShadows), slotGrid = std::move(in.mSlotGrid), depthImage, crops,
                        cropCentre] { return shadowsJson(shadows, slotGrid, depthImage, crops, cropCentre); } });

            if (in.mShadersAt != sNoSection && in.mShaderManager != nullptr && in.mCache != nullptr)
            {
                auto sources = std::make_shared<const StageSources>(stageSources(in.mPipelines, *in.mShaderManager));
                sections[in.mShadersAt].mEntries.push_back(Diagnostics::SectionEntry{
                    "shaders.json", [pipelines = std::move(in.mPipelines), sources, cache = in.mCache] {
                        return shadersJson(pipelines, *sources, *cache);
                    } });
                // Recoverable from the defines, so dropped first.
                Diagnostics::Section& text = sections[in.mSourcesAt];
                for (const auto& [hash, source] : *sources)
                {
                    if (!source.mText.has_value())
                        continue;
                    text.mEstimate += source.mText->size();
                    text.mEntries.push_back(Diagnostics::SectionEntry{
                        source.mPath, [sources, hash] { return *sources->at(hash).mText; } });
                }
            }

            if (in.mStateAt != sNoSection && in.mTables != nullptr)
            {
                sections[in.mStateAt].mEntries.push_back(Diagnostics::SectionEntry{
                    "tables/cull.bin", [cull = in.mTables->cullTable(in.mPyramid)] { return cull; } });
                std::string table = in.mTables->instanceTable(in.mPlayer, in.mKeep);
                manifest.mMeasures.push_back("tables from the image's frame, " + selectionOf(table));
                sections[in.mStateAt].mEntries.push_back(
                    Diagnostics::SectionEntry{ "tables/instances.json", [table = std::move(table)] { return table; } });
            }
        }
#endif
    }

    std::optional<std::filesystem::path> scriptDumpDirectory(const std::filesystem::path& base, std::string_view name)
    {
        constexpr std::string_view separators("/\\:\0", 4);
        // Separators, drives and dot names leave the base.
        if (name.empty() || name == "." || name == ".." || name.find_first_of(separators) != std::string_view::npos)
            return std::nullopt;
        return base / Files::pathFromUnicodeString(name);
    }

    double scriptDumpSeconds(double seconds)
    {
        if (seconds > sMaxScriptDumpSeconds)
            Log(Debug::Warning) << "Frame dump length " << seconds << " clamped to " << sMaxScriptDumpSeconds;
        if (seconds == 0 || seconds > sMaxScriptDumpSeconds)
            return sMaxScriptDumpSeconds;
        return seconds;
    }

    std::string censusJson([[maybe_unused]] const Clockwork::Renderer* renderer, [[maybe_unused]] const GpuScene* scene)
    {
        Diagnostics::Json json;
        json.beginObject();
        // This process's host memory beside the machine's.
        const Diagnostics::ProcessMemory memory = Diagnostics::processMemory();
        const double installed = static_cast<double>(Misc::getPhysicalMemoryBytes());
        writeCounted(json, "process_working_set_bytes", static_cast<double>(memory.mWorkingSet), installed);
        writeCounted(json, "process_private_bytes", static_cast<double>(memory.mPrivate), installed);
#ifdef OPENMW_USE_VULKAN
        if (renderer != nullptr)
            writeDeviceCensus(json, *renderer, scene);
#endif
        json.endObject();
        return json.text();
    }

    std::string encodeImage(const osg::Image& image, const std::string& format, int quality)
    {
        osgDB::ReaderWriter* writer = osgDB::Registry::instance()->getReaderWriterForExtension(format);
        if (writer == nullptr)
            throw std::runtime_error("No image writer for " + format);
        osg::ref_ptr<osgDB::Options> options;
        if (quality > 0)
            options = new osgDB::Options("JPEG_QUALITY " + std::to_string(quality));
        std::ostringstream stream;
        const osgDB::ReaderWriter::WriteResult result = writer->writeImage(image, stream, options);
        if (!result.success())
            throw std::runtime_error("Failed to encode a " + std::to_string(image.s()) + "x" + std::to_string(image.t())
                + " image of format " + std::to_string(image.getPixelFormat()) + " as " + format + ": status "
                + std::to_string(result.status()) + " " + result.message());
        return stream.str();
    }

    void captureEvent(std::string_view kind, std::string_view text)
    {
        if (RenderingManager* const rendering = MWBase::Environment::get().getWorld()->getRenderingManager())
            rendering->getCaptureManager().event(kind, text);
    }

    void CaptureManager::noteViews(std::span<const std::string> names)
    {
        mViews.assign(names.begin(), names.end());
    }

    void CaptureSchedule::snapshot(std::string id, const CaptureOptions& options)
    {
        mPending.push_back(Request{ std::move(id), CaptureKind::Snapshot, options, 0 });
    }

    void CaptureSchedule::trace(std::string id, double seconds, const CaptureOptions& options)
    {
        if (!std::isfinite(seconds) || seconds <= 0)
        {
            Log(Debug::Warning) << "Trace length " << seconds << " is invalid, using the setting";
            seconds = Settings::diagnostics().mTraceSeconds;
        }
        else if (seconds > sMaxTraceSeconds)
        {
            Log(Debug::Warning) << "Trace length " << seconds << " clamped to " << sMaxTraceSeconds;
            seconds = sMaxTraceSeconds;
        }
        mPending.push_back(Request{ std::move(id), CaptureKind::Trace, options, seconds });
    }

    bool CaptureSchedule::stopTrace()
    {
        if (!mRecording)
            return false;
        mTraceEnd = 0;
        return true;
    }

    std::vector<std::string> CaptureSchedule::drop()
    {
        std::vector<std::string> ids;
        if (std::exchange(mRecording, false))
            ids.push_back(mTrace.mId);
        for (Request& request : mPending)
            ids.push_back(std::move(request.mId));
        mPending.clear();
        return ids;
    }

    std::optional<CaptureSchedule::Due> CaptureSchedule::due(unsigned frame, double now, bool shown)
    {
        // A frame that presents nothing has no image.
        if (!shown)
            return std::nullopt;
        if (mRecording && now >= mTraceEnd)
        {
            mRecording = false;
            return Due{ mTrace.mId, CaptureKind::Trace, mTrace.mOptions };
        }
        for (auto it = mPending.begin(); it != mPending.end(); ++it)
        {
            if (frame < it->mOptions.mFrame)
                continue;
            // A trace waits until the running one ends.
            if (mRecording && it->mKind == CaptureKind::Trace)
                continue;
            const Request request = std::move(*it);
            mPending.erase(it);
            if (request.mKind == CaptureKind::Snapshot)
                return Due{ request.mId, CaptureKind::Snapshot, request.mOptions };
            mTrace = request;
            mTraceEnd = now + request.mSeconds;
            mRecording = true;
            return std::nullopt;
        }
        return std::nullopt;
    }

    /// A capture between its request and the writer.
    struct CaptureManager::PendingCapture
    {
        CaptureSchedule::Due mDue;
        Diagnostics::Manifest mManifest;
        std::vector<Diagnostics::TimingRow> mRows;
        std::size_t mPreRoll = 0;
        Diagnostics::TraceResult mTrace;
        std::string mIdentity;
        std::string mConfig;
        std::string mSituation;
        CaptureInputs mInputs;
        /// Frames waited for the ring.
        unsigned mWaited = 0;
        bool mCopied = false;
        std::string mCensus;
#ifdef OPENMW_USE_VULKAN
        std::string mRendererState;
        std::string mOcclusion;
        std::string mDraw;
        std::string mMaterials;
        std::string mScene;
#endif
    };

    CaptureManager::CaptureManager(osgViewer::Viewer* viewer, RenderingManager& rendering, const FogManager& fog)
        : mViewer(viewer)
        , mRendering(rendering)
        , mFog(fog)
        , mScopes(Diagnostics::scopeRegistry())
    {
        mViewer->getViewerStats()->collectStats("frame_rate", true);
        mViewer->getViewerStats()->collectStats("update", true);
        // Set once: inserting a key races locked readers.
        mViewer->getViewerStats()->collectStats("gpu_scene", true);
        mViewer->getCamera()->getStats()->collectStats("rendering", true);
        registerScopes();
    }

    CaptureManager::~CaptureManager()
    {
        {
            const std::lock_guard lock(mArenaMutex);
            mArenaStop = true;
        }
        mArenaWake.notify_one();
        if (mArenaThread.joinable())
            mArenaThread.join();
        if (mArena.ready())
            crashArenaPublish({});
        endRecording();
        if (mPending != nullptr)
            Log(Debug::Warning) << "Capture " << mPending->mDue.mId << " was dropped at quit";
        for (const std::string& id : mSchedule.drop())
            Log(Debug::Warning) << "Capture " << id << " was dropped at quit";
    }

    void CaptureManager::registerScopes()
    {
        OMW::forEachUserStatsValue([&](const OMW::UserStats& stats) {
            const std::size_t id = mScopes.add(stats.mLabel, "apps/openmw/profile.hpp", __LINE__,
                Diagnostics::ScopeThread::Main, Diagnostics::ScopeKind::Cpu);
            mViewerKeys.push_back(RowKey{ stats.mTaken, id, RowField::Scope });
        });
        mViewerKeys.push_back(RowKey{ "Update traversal time taken",
            mScopes.add("update", __FILE__, __LINE__, Diagnostics::ScopeThread::Update, Diagnostics::ScopeKind::Cpu),
            RowField::Scope });
        mViewerKeys.push_back(RowKey{ "Frame duration", 0, RowField::FrameTime });
        for (const char* name : sCounters)
            mViewerKeys.push_back(RowKey{ name, 0, RowField::Counter });
        mCameraKeys.push_back(RowKey{ "Cull traversal time taken",
            mScopes.add("cull", __FILE__, __LINE__, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
            RowField::Scope });
        mCameraKeys.push_back(RowKey{ "Draw traversal time taken",
            mScopes.add("draw", __FILE__, __LINE__, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
            RowField::Scope });

        const auto byAttribute = [](const RowKey& a, const RowKey& b) { return a.mAttribute < b.mAttribute; };
        std::sort(mViewerKeys.begin(), mViewerKeys.end(), byAttribute);
        std::sort(mCameraKeys.begin(), mCameraKeys.end(), byAttribute);
    }

    // Merges wanted keys with frame attributes.
    void CaptureManager::readKeys(
        const std::vector<RowKey>& keys, const osg::Stats::AttributeMap& map, Diagnostics::TimingRow& row)
    {
        auto key = keys.begin();
        auto entry = map.begin();
        while (key != keys.end() && entry != map.end())
        {
            if (entry->first < key->mAttribute)
            {
                ++entry;
                continue;
            }
            if (key->mAttribute < entry->first)
            {
                ++key;
                continue;
            }
            switch (key->mField)
            {
                case RowField::FrameTime:
                    row.mFrameUs = static_cast<float>(entry->second * 1e6);
                    break;
                case RowField::Scope:
                    if (key->mSlot < Diagnostics::sMaxScopes)
                        row.mScopes[key->mSlot] = static_cast<float>(entry->second * 1e6);
                    break;
                case RowField::Counter:
                {
                    const std::size_t id = mCounters.add(key->mAttribute);
                    if (id < Diagnostics::sMaxCounters)
                        row.mCounters[id] = static_cast<float>(entry->second);
                    break;
                }
            }
            ++key;
            ++entry;
        }
    }

    void CaptureManager::setEnvironment(CaptureEnvironment environment)
    {
        mEnvironment = std::move(environment);
    }

    std::string CaptureManager::allocateId()
    {
        std::array<char, 16> text{};
        std::snprintf(text.data(), text.size(), "%06x", mNextId.fetch_add(1) & 0xffffff);
        return text.data();
    }

    void CaptureManager::snapshot(const std::string& id, const CaptureOptions& options)
    {
        mLastId = id;
        mSchedule.snapshot(id, options);
        event("capture", "snapshot " + id);
    }

    void CaptureManager::trace(const std::string& id, double seconds, const CaptureOptions& options)
    {
        mLastId = id;
        mSchedule.trace(id, seconds, options);
        event("capture", "trace " + id);
    }

    bool CaptureManager::stopTrace()
    {
        return mSchedule.stopTrace();
    }

    void CaptureManager::waitForExit(const std::string& id)
    {
        mExitWaits.push_back(id);
        mExitCounted = true;
    }

    void CaptureManager::waitForDump()
    {
        mExitDump = true;
        mExitCounted = true;
    }

    void CaptureManager::event(std::string_view kind, std::string_view text)
    {
        const unsigned frame = mViewer->getFrameStamp()->getFrameNumber();
        const double now = monotonicSeconds();
        mBlackBox.event(frame, now, kind, text);
        mRecorder.event(frame, now, kind, text);
    }

    void CaptureManager::beginFrame(unsigned viewerFrame)
    {
        // The profiler and F3 clear these; the rows need them.
        osg::Stats* const stats = mViewer->getViewerStats();
        stats->collectStats("engine", true);
        stats->collectStats("frame_rate", true);
        stats->collectStats("update", true);
        mViewer->getCamera()->getStats()->collectStats("rendering", true);
        const unsigned frames = mFrames.fetch_add(1, std::memory_order_relaxed) + 1;
        showWatermark();
        // One capture waits for its frame at a time.
        if (mPending != nullptr)
            return;
        // Discovery frames after a load present nothing.
        if (const std::optional<CaptureSchedule::Due> due
            = mSchedule.due(frames, monotonicSeconds(), !mRendering.isLoadedSceneHidden()))
        {
            try
            {
                request(*due, viewerFrame);
            }
            catch (const std::exception& e)
            {
                Log(Debug::Error) << "Failed to take capture " << due->mId << ": " << e.what();
                // A script or exit gate waits on the state.
                mWriter.fail(due->mId);
                mSubmitted = true;
                std::erase(mExitWaits, due->mId);
                mPending.reset();
                if (due->mKind == CaptureKind::Trace)
                {
                    mTraceRows.start({});
                    endRecording();
                }
            }
        }
        if (mSchedule.recording() && !mRecorder.recording())
        {
            mRecorder.start();
            // The black box frames lead the trace, events included.
            Diagnostics::BlackBoxContents preRoll = mBlackBox.snapshot();
            if (!preRoll.mRows.empty())
                for (const Diagnostics::Event& item : preRoll.mEvents)
                    if (item.mFrame >= preRoll.mRows.front().mFrame)
                        mRecorder.event(item.mFrame, item.mWallTime, item.mKind, item.mText);
            mTraceRows.start(std::move(preRoll.mRows));
#ifdef OPENMW_USE_VULKAN
            GpuScene* const scene = mRendering.getGpuScene();
            if (mSchedule.traceOptions().mDeltas && scene != nullptr && mRendering.getClockwork() != nullptr)
                scene->traceVisibility(&mRecorder);
#endif
            startVideo();
        }
    }

    Diagnostics::TraceResult CaptureManager::endRecording()
    {
#ifdef OPENMW_USE_VULKAN
        if (GpuScene* const scene = mRendering.getGpuScene())
            scene->traceVisibility(nullptr);
#endif
        if (!mVideoOn)
            return mRecorder.stop();
        mVideoOn = false;
        mRendering.setTraceVideo(nullptr);
        Diagnostics::TraceResult result = mRecorder.stop();
        result.mFiles["video/video.json"] = mVideo.summary();
        return result;
    }

    void CaptureManager::startVideo()
    {
        if (!Settings::diagnostics().mTraceVideo)
            return;
        std::array<std::string, 3> lines = watermarkLines(mLastId, {}, {});
        lines[2] = "cap:" + mLastId;
        mVideo.start(encodeImage, lines, mWatermark && Settings::diagnostics().mWatermarkOnCapture, monotonicSeconds());
        mVideoOn = mRendering.setTraceVideo([this](Diagnostics::TraceShot&& shot) {
            const Diagnostics::Priority priority
                = shot.mKind == Diagnostics::ShotKind::Frame ? Diagnostics::Priority::P1 : Diagnostics::Priority::P2;
            mRecorder.post(
                priority, [this, shot = std::move(shot)](Diagnostics::TraceFiles& files) { mVideo.add(shot, files); });
        });
    }

    // Tells the player that a trace is recording.
    void CaptureManager::showWatermark()
    {
        MWBase::WindowManager* const windows = MWBase::Environment::get().getWindowManager();
        if (windows == nullptr)
            return;
        if (!mSchedule.recording())
        {
            if (monotonicSeconds() < mVerdictUntil)
            {
                mWatermarkShown = true;
                windows->setCaptureWatermark(mVerdict);
            }
            else if (std::exchange(mWatermarkShown, false))
                windows->setCaptureWatermark({});
            return;
        }
        mWatermarkShown = true;
        const std::array<std::string, 3> lines = watermarkLines(mLastId, {}, Diagnostics::utcTimestamp());
        windows->setCaptureWatermark(lines[0] + "\n" + lines[1] + "\n" + lines[2]);
    }

    void CaptureManager::endFrame(unsigned viewerFrame)
    {
        collectRow(viewerFrame);
        if (mSchedule.recording())
        {
            const osg::Camera& camera = *mViewer->getCamera();
            Diagnostics::TraceFrame traced;
            traced.mFrame = viewerFrame;
            traced.mWallTime = monotonicSeconds();
            std::copy_n(camera.getViewMatrix().ptr(), traced.mView.size(), traced.mView.begin());
            std::copy_n(camera.getProjectionMatrix().ptr(), traced.mProjection.size(), traced.mProjection.begin());
            mRecorder.frame(traced);
        }
        if (mPending != nullptr)
        {
            const std::string id = mPending->mDue.mId;
            try
            {
                progress();
            }
            catch (const std::exception& e)
            {
                Log(Debug::Error) << "Failed to take capture " << id << ": " << e.what();
                mWriter.fail(id);
                mSubmitted = true;
                std::erase(mExitWaits, id);
                mPending.reset();
            }
        }
        if (!mEnvironment.mDirectory.empty())
        {
            if (!mArena.ready())
                prepareArena();
            else if (monotonicSeconds() - mArenaRefreshed >= sArenaSeconds)
                refreshArena();
        }

        if (!mExitAfterCapture || !mWriter.idle())
            return;
        // Without command line requests, any capture ends the session.
        const bool done = mExitCounted ? mExitWaits.empty() && !(mExitDump && mRendering.dumping()) : mSubmitted;
        if (done)
            MWBase::Environment::get().getStateManager()->requestQuit();
    }

    void CaptureManager::collectRow(unsigned frameNumber)
    {
        // Frame zero's duration is the clock.
        if (frameNumber <= sStatsDelay)
            return;
        const unsigned reported = frameNumber - sStatsDelay;
        osg::Stats* const viewer = mViewer->getViewerStats();
        osg::Stats* const camera = mViewer->getCamera()->getStats();

        Diagnostics::TimingRow row;
        row.mFrame = reported;
        readKeys(mViewerKeys, viewer->getAttributeMap(reported), row);
        readKeys(mCameraKeys, camera->getAttributeMap(reported), row);
        // Reading process memory costs a system call; once a second.
        const double now = monotonicSeconds();
        if (now - mMemoryRead >= sArenaSeconds)
        {
            mMemory = Diagnostics::processMemory();
            readVram();
            mMemoryRead = now;
        }
        const auto megabytes = [&](std::string_view name, std::uint64_t bytes) {
            const std::size_t id = mCounters.add(name);
            if (id < Diagnostics::sMaxCounters)
                row.mCounters[id] = static_cast<float>(static_cast<double>(bytes) / (1024.0 * 1024.0));
        };
        megabytes("process_working_set_mb", mMemory.mWorkingSet);
        megabytes("process_private_mb", mMemory.mPrivate);
        if (!mVram.empty())
        {
            std::uint64_t used = 0;
            std::uint64_t budget = 0;
            for (const VramHeap& heap : mVram)
            {
                used += heap.mUsed;
                budget += heap.mBudget;
            }
            megabytes("vram_used_mb", used);
            megabytes("vram_budget_mb", budget);
            if (mVram.size() > 1)
                for (const VramHeap& heap : mVram)
                {
                    megabytes(heap.mUsedName, heap.mUsed);
                    megabytes(heap.mBudgetName, heap.mBudget);
                }
        }
        Diagnostics::drainScopeTimes(row);
        if (mWriteScopeStats)
            mScopeStats.write(row, mScopes, *viewer, frameNumber);

        if (mHitches.add(row.mFrameUs))
            markHitch(row);
        mBlackBox.push(row);
        if (mSchedule.recording())
            mTraceRows.push(row);
    }

    void CaptureManager::readVram()
    {
        mVram.clear();
#ifdef OPENMW_USE_VULKAN
        const Clockwork::Renderer* const renderer = mRendering.getClockwork();
        if (renderer == nullptr || !renderer->device().caps().mBudgetExtension)
            return;
        const std::vector<Vulkan::MemoryHeapInfo> heaps = Vulkan::memoryHeaps(renderer->device().physical(), true);
        for (std::size_t index = 0; index < heaps.size(); ++index)
            if ((heaps[index].mFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
                mVram.push_back(VramHeap{ std::format("vram_heap{}_used_mb", index),
                    std::format("vram_heap{}_budget_mb", index), heaps[index].mUsage, heaps[index].mBudget });
#endif
    }

    // Names the frame time and the scope furthest over.
    void CaptureManager::markHitch(const Diagnostics::TimingRow& row)
    {
        std::string text = std::format("{:.1f} ms, median {:.1f} ms", row.mFrameUs / 1000, mHitches.median() / 1000);
        const std::vector<Diagnostics::ScopeRecord> scopes = mScopes.scopes();
        if (const auto largest = mBlackBox.largestExcess(row, scopes.size(), waitScopes(scopes)))
            text += std::format(", {} +{:.1f} ms", scopes[largest->first].mName, largest->second / 1000);
        const double now = monotonicSeconds();
        mBlackBox.event(row.mFrame, now, "hitch", text);
        mRecorder.event(row.mFrame, now, "hitch", text);
    }

    void CaptureManager::prepareArena()
    {
        struct Planned
        {
            std::size_t* mEntry;
            std::string_view mSection;
            std::string_view mLetter;
            std::string_view mPath;
            std::size_t mCapacity;
            char mFill;
        };
        const std::array<Planned, 18> planned{ {
            { &mArenaEntries.mManifest, {}, {}, "manifest.json", std::size_t{ 16 } * 1024, ' ' },
            { &mArenaEntries.mIdentity, "identity", "A", "identity.json", sArenaJson, ' ' },
            { &mArenaEntries.mProfile, "identity", "A", "profile.json", sArenaLarge, ' ' },
            { &mArenaEntries.mConfig, "config", "B", "config.json", sArenaLarge, ' ' },
            { &mArenaEntries.mSituation, "situation", "C", "situation.json", sArenaJson, ' ' },
            { &mArenaEntries.mCensus, "situation", "C", "census.json", sArenaJson, ' ' },
            { &mArenaEntries.mLayout, "timings", "G", "blackbox/layout.json", sArenaJson, ' ' },
            { &mArenaEntries.mRows, "timings", "G", "blackbox/rows.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sRowCapacity * sizeof(Diagnostics::TimingRow), '\0' },
            { &mArenaEntries.mEvents, "timings", "G", "blackbox/events.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sEventCapacity * sizeof(Diagnostics::RawEvent), '\0' },
            { &mArenaEntries.mCounts, "logs", "H", "logs/message-counts.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sMessageIds * sizeof(Diagnostics::RawCount), '\0' },
            { &mArenaEntries.mMessages, "logs", "H", "logs/messages.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sRecentMessages * sizeof(Diagnostics::RawMessage), '\0' },
            { &mArenaEntries.mFault, "logs", "H", "logs/fault.txt", sArenaJson, '\n' },
            { &mArenaEntries.mBreadcrumbs, "logs", "H", "logs/breadcrumbs.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sBreadcrumbRecords * sizeof(Diagnostics::RawBreadcrumb),
                '\0' },
            { &mArenaEntries.mDraws, "logs", "H", "logs/bucket-draws.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sBucketMarks * sizeof(Diagnostics::RawBucketMark), '\0' },
            { &mArenaEntries.mSwapchain, "logs", "H", "logs/swapchain.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sSwapchainEvents * sizeof(Diagnostics::RawSwapchainEvent),
                '\0' },
            { &mArenaEntries.mInFlight, "logs", "H", "logs/inflight.bin",
                sizeof(Diagnostics::RawHeader) + Diagnostics::sInFlightThreads * sizeof(Diagnostics::RawInFlight),
                '\0' },
            { &mArenaEntries.mLog, "logs", "H", "logs/openmw.log", sArenaLarge, '\n' },
            { &mArenaEntries.mLastFrame, "images", "E", "images/last-good.raw",
                sizeof(Diagnostics::RawFrameHeader)
                    + std::size_t{ Diagnostics::sLastFrameWidth } * Diagnostics::sLastFrameWidth * 4,
                '\0' },
        } };
        for (const Planned& entry : planned)
            *entry.mEntry = mArena.reserve(std::string(entry.mPath), entry.mCapacity, entry.mFill);
        const std::string wallTime = Diagnostics::utcTimestamp();
        mArena.layout(
            mEnvironment.mDirectory / Files::pathFromUnicodeString(Diagnostics::captureFileName("crash", wallTime)));

        const Diagnostics::Runtime& facts = Diagnostics::runtime();
        Diagnostics::Json json;
        json.beginObject();
        json.pair("protocol", "omwcap-1");
        json.pair("id", "crash");
        json.pair("kind", "crash");
        json.pair("status", "complete");
        json.pair("started_utc", wallTime);
        json.key("build").raw(Diagnostics::buildIdentity());
        json.key("renderer").raw(Diagnostics::rendererIdentity());
        json.pair("device", facts.mDeviceName.empty() ? facts.mGlRenderer : facts.mDeviceName);
        json.key("sections").beginObject();
        for (std::size_t i = 1; i < planned.size();)
        {
            const std::string_view section = planned[i].mSection;
            json.key(section).beginObject();
            json.pair("letter", planned[i].mLetter);
            json.pair("priority", "P0");
            json.pair("state", "present");
            json.key("files").beginArray();
            for (; i < planned.size() && planned[i].mSection == section; ++i)
                json.value(planned[i].mPath);
            json.endArray().endObject();
        }
        json.endObject();
        mArena.setManifest(mArenaEntries.mManifest, json.text(), mFrames);
        mArena.setLogTail(mArenaEntries.mLog, mEnvironment.mLogPath);
        mArena.setInFlight(mArenaEntries.mInFlight);
        mArena.setLastFrame(mArenaEntries.mLastFrame);
        mArena.arm();
        crashArenaPublish(mArena.bytes());

        setArenaText(mArenaEntries.mIdentity, identityJson());
        setArenaText(mArenaEntries.mProfile, facts.mDeviceProfile.empty() ? "{}" : facts.mDeviceProfile);
        setArenaText(mArenaEntries.mConfig, configJson());
        setArenaText(mArenaEntries.mCensus, "{}");
        mArenaThread = std::thread([this] { runArena(); });
        refreshArena();
    }

    void CaptureManager::settingsChanged()
    {
        if (!mArena.ready())
            return;
        setArenaText(mArenaEntries.mIdentity, identityJson());
        setArenaText(mArenaEntries.mConfig, configJson());
    }

    void CaptureManager::refreshArena()
    {
        CLOCKWORK_SCOPE("capture.arena");
        mArenaRefreshed = monotonicSeconds();
        // The arena keeps the events in its own ring.
        std::string situation = situationJson(frame(), {}, 0);
        {
            const std::lock_guard lock(mArenaMutex);
            mArenaSituation = std::move(situation);
        }
        mArenaWake.notify_one();
    }

    void CaptureManager::runArena()
    {
        Misc::setCurrentThreadIdlePriority();
        std::unique_lock lock(mArenaMutex);
        while (true)
        {
            mArenaWake.wait(lock, [this] { return mArenaSituation.has_value() || mArenaStop; });
            if (mArenaStop)
                return;
            const std::string situation = *std::exchange(mArenaSituation, std::nullopt);
            lock.unlock();
            setArenaText(mArenaEntries.mSituation, situation);
            setArenaText(mArenaEntries.mCensus, censusJson(mRendering.getClockwork(), mRendering.getGpuScene()));
            if (mScopes.count() + mCounters.count() != mArenaNames)
            {
                const std::vector<std::string> counters = mCounters.names();
                const std::vector<Diagnostics::ScopeRecord> scopes = mScopes.scopes();
                mArenaNames = scopes.size() + counters.size();
                Diagnostics::Json json;
                json.beginObject();
                json.pair("header", "magic char[4], record_bytes u32, records u32, total u32");
                json.pair("rows",
                    std::format("frame u32, frame_us f32, scopes f32[{}], counters f32[{}]", Diagnostics::sMaxScopes,
                        Diagnostics::sMaxCounters));
                json.pair("events", "frame u32, padding u32, wall_time f64, kind char[32], text char[128]");
                json.pair("message_counts", "number i32, count u32, id char[120]");
                json.pair("messages", "number i32, sequence u32, id char[120], text char[1920]");
                json.pair("breadcrumbs", "source char[12], stage u32, sequence u32, end u32, pass char[40]");
                json.pair("bucket_draws", "sequence u32, bucket u32, commands u32, dynamic u32, program char[48]");
                json.pair("swapchain", "time_ns u64, result i32, call u32, builds u32, state u32");
                json.pair("last_good", "magic char[4], width u32, height u32, frame u32, then RGBA8 rows top-down");
                json.pair("inflight",
                    "thread char[16], call u32, depth u32, thread_id u64, age_ns u64, values u64[2], detail char[72]");
                json.key("calls").beginArray();
                for (std::uint32_t call = 0; call <= static_cast<std::uint32_t>(Diagnostics::DriverCall::Descriptors);
                     ++call)
                    json.value(Diagnostics::driverCallName(static_cast<Diagnostics::DriverCall>(call)));
                json.endArray();
                json.key("scopes").beginArray();
                for (const Diagnostics::ScopeRecord& scope : scopes)
                    json.value(scope.mName);
                json.endArray();
                json.key("counters").beginArray();
                for (const std::string& counter : counters)
                    json.value(counter);
                json.endArray();
                json.endObject();
                setArenaText(mArenaEntries.mLayout, json.text());
            }
            fillArenaRings();
            lock.lock();
        }
    }

    void CaptureManager::fillArenaRings()
    {
        mArena.fill(mArenaEntries.mRows, [this](std::span<char> room) { return mBlackBox.copyRows(room); });
        mArena.fill(mArenaEntries.mInFlight, [](std::span<char> room) { return Diagnostics::copyInFlight(room); });
        mArena.fill(mArenaEntries.mEvents, [this](std::span<char> room) { return mBlackBox.copyEvents(room); });
#ifdef OPENMW_USE_VULKAN
        if (const Clockwork::Renderer* const renderer = mRendering.getClockwork())
        {
            const Diagnostics::MessageLog& messages = renderer->device().instance().messageLog();
            mArena.fill(mArenaEntries.mCounts, [&](std::span<char> room) { return messages.copyCounts(room); });
            mArena.fill(mArenaEntries.mMessages, [&](std::span<char> room) { return messages.copyRecent(room); });
            mArena.fill(mArenaEntries.mSwapchain,
                [&](std::span<char> room) { return renderer->swapchain().copyHistory(room); });
        }
#endif
    }

    void CaptureManager::setArenaText(std::size_t entry, std::string_view text)
    {
        if (text.size() <= mArena.capacity(entry))
            mArena.set(entry, text);
        else
            mArena.set(entry, std::format("{{\"cut\":true,\"bytes\":{}}}", text.size()));
    }

    void CaptureManager::deviceLost()
    {
        bool written = false;
        if (mArena.ready())
        {
            fillArenaRings();
#ifdef OPENMW_USE_VULKAN
            if (const Clockwork::Renderer* const renderer = mRendering.getClockwork())
            {
                mArena.set(mArenaEntries.mFault, renderer->device().faultReport());
                if (const Vulkan::Breadcrumbs* const breadcrumbs = renderer->device().breadcrumbs())
                {
                    mArena.fill(
                        mArenaEntries.mBreadcrumbs, [&](std::span<char> room) { return breadcrumbs->copyLast(room); });
                    mArena.fill(
                        mArenaEntries.mDraws, [&](std::span<char> room) { return breadcrumbs->copyDraws(room); });
                }
            }
#endif
            // The log tail comes from the file.
            std::cout.flush();
            std::cerr.flush();
            written = mArena.writeCrash("device lost");
        }
        if (written)
            Log(Debug::Error) << "Vulkan device lost; crash capture " << mArena.file();
        else
            Log(Debug::Error) << "Vulkan device lost; no crash capture";
        std::cout.flush();
        std::cerr.flush();
#ifndef _WIN32
        // Runs from a terminal show no box.
        if (!isatty(fileno(stdin)))
#endif
            SDL_ShowSimpleMessageBox(
                SDL_MESSAGEBOX_ERROR, "OpenMW", "The graphics device was lost. OpenMW has to close.", nullptr);
        std::_Exit(sDeviceLostExitCode);
    }

    std::string CaptureManager::identityJson()
    {
        const osg::Viewport* const viewport = mViewer->getCamera()->getViewport();
        SDL_DisplayMode mode{};
        float diagonalDpi = 0;
        SDL_GetCurrentDisplayMode(Settings::video().mScreen, &mode);
        SDL_GetDisplayDPI(Settings::video().mScreen, &diagonalDpi, nullptr, nullptr);

        Diagnostics::Json json;
        json.beginObject();
        json.key("build").raw(Diagnostics::buildIdentity());
        json.key("host").raw(Diagnostics::hostIdentity());
        json.key("renderer").raw(Diagnostics::rendererIdentity());
        json.key("window").beginObject();
        json.key("width").value(viewport == nullptr ? 0.0 : viewport->width());
        json.key("height").value(viewport == nullptr ? 0.0 : viewport->height());
        json.key("mode").value(static_cast<double>(Settings::video().mWindowMode.get()));
        json.key("screen").value(static_cast<double>(Settings::video().mScreen));
        json.key("displays").value(static_cast<double>(std::max(0, SDL_GetNumVideoDisplays())));
        json.key("refresh_hz").value(static_cast<double>(mode.refresh_rate));
        json.key("dpi").value(diagonalDpi);
        json.endObject();
        json.endObject();
        return json.text();
    }

    std::string postShaderJson(const Fx::Technique& technique)
    {
        Diagnostics::Json json;
        json.beginObject();
        json.pair("name", technique.getName());
        json.pair("path", technique.getFileName().value());
        if (!technique.getVersion().empty())
            json.pair("version", technique.getVersion());
        json.pair("source_hash", technique.getSourceHash());
        json.key("passes").beginArray();
        for (const auto& pass : technique.getPasses())
            json.value(pass->getName());
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::string CaptureManager::configJson()
    {
        const CommandLine& commandLine = Diagnostics::runtime().mCommandLineSettings;
        Diagnostics::Json json;
        json.beginObject();

        json.key("settings").beginArray();
        for (const auto& [key, value] : Settings::Manager::mDefaultSettings)
        {
            json.beginObject();
            json.pair("category", key.first);
            json.pair("name", key.second);
            const auto user = Settings::Manager::mUserSettings.find(key);
            const std::string* const overridden = commandLineValue(key.first, key.second, commandLine);
            std::string_view shown = user == Settings::Manager::mUserSettings.end() ? value : user->second;
            if (overridden != nullptr)
                shown = *overridden;
            json.pair("value", shown);
            json.pair("source", settingSource(key.first, key.second, commandLine));
            json.endObject();
        }
        json.endArray();

        json.key("data_directories").beginArray();
        for (const std::filesystem::path& directory : mEnvironment.mDataDirectories)
            json.value(Diagnostics::maskHome(Files::pathToUnicodeString(directory)));
        json.endArray();

        json.key("content_files").beginArray();
        for (const std::filesystem::path& file : mEnvironment.mContentFiles)
        {
            std::error_code error;
            const std::uintmax_t size = std::filesystem::file_size(file, error);
            json.beginObject();
            json.pair("name", Files::pathToUnicodeString(file.filename()));
            json.pair("path", Diagnostics::maskHome(Files::pathToUnicodeString(file)));
            json.key("bytes").value(error ? 0.0 : static_cast<double>(size));
            json.pair("header_hash", headerHash(file));
            json.endObject();
        }
        json.endArray();

        json.key("omwscripts").beginArray();
        for (const std::filesystem::path& file : mEnvironment.mContentFiles)
            if (file.extension() == ".omwscripts")
                json.value(Files::pathToUnicodeString(file.filename()));
        json.endArray();

        json.key("post_processing").beginObject();
        PostProcessor* const post = MWBase::Environment::get().getWorld()->getPostProcessor();
        json.key("enabled").value(post != nullptr && post->isEnabled());
        json.key("chain").beginArray();
        if (post != nullptr)
            for (const auto& technique : post->getTechniques())
                if (technique != nullptr)
                    json.value(technique->getName());
        json.endArray();
        json.key("techniques").beginArray();
        if (post != nullptr)
            for (const auto& technique : post->getTechniques())
                if (technique != nullptr)
                    json.raw(postShaderJson(*technique));
        json.endArray();
        json.endObject();

        json.key("capture_bindings").beginObject();
        const MWBase::InputManager* const input = MWBase::Environment::get().getInputManager();
        json.pair("snapshot",
            input == nullptr ? std::string()
                             : const_cast<MWBase::InputManager*>(input)->getActionKeyBindingName(MWInput::A_Snapshot));
        json.pair("trace",
            input == nullptr ? std::string()
                             : const_cast<MWBase::InputManager*>(input)->getActionKeyBindingName(MWInput::A_Trace));
        json.endObject();

        json.key("shader_defines").beginObject();
        for (const auto& [name, value] :
            mRendering.getResourceSystem()->getSceneManager()->getShaderManager().getGlobalDefines())
            json.pair(name, value);
        json.endObject();

        json.pair("log_path", Diagnostics::maskHome(Files::pathToUnicodeString(mEnvironment.mLogPath)));
        json.pair("capture_directory", Diagnostics::maskHome(Files::pathToUnicodeString(mEnvironment.mDirectory)));
        json.endObject();
        return json.text();
    }

    std::string CaptureManager::situationJson(unsigned frameNumber, const std::string& note, std::size_t events)
    {
        MWBase::World* const world = MWBase::Environment::get().getWorld();
        const osg::Camera* const camera = mViewer->getCamera();
        const osg::Viewport* const viewport = camera->getViewport();

        Diagnostics::Json json;
        json.beginObject();
        json.key("frame").value(static_cast<double>(frameNumber));
        json.pair("wall_time_utc", Diagnostics::utcTimestamp());
        json.pair("note", note);

        const MWState::Character* const character = MWBase::Environment::get().getStateManager()->getCurrentCharacter();
        json.key("save").beginObject();
        if (character != nullptr)
        {
            const ESM::SavedGame& profile = character->getSignature();
            json.pair("character", profile.mPlayerName);
            json.pair("description", profile.mDescription);
            json.key("level").value(static_cast<double>(profile.mPlayerLevel));
            json.key("playtime").value(profile.mTimePlayed);
        }
        json.endObject();

        const MWWorld::CellStore* const store = playerCell();
        const MWWorld::Ptr player = store == nullptr ? MWWorld::Ptr() : world->getPlayerPtr();
        json.key("cell").beginObject();
        if (store != nullptr)
        {
            const MWWorld::Cell& cell = *store->getCell();
            json.pair("id", cell.getId().toDebugString());
            json.pair("name", cell.getNameId());
            json.pair("worldspace", cell.getWorldSpace().toDebugString());
            json.key("exterior").value(cell.isExterior());
            json.key("grid_x").value(static_cast<double>(cell.getGridX()));
            json.key("grid_y").value(static_cast<double>(cell.getGridY()));
            json.key("water_level").value(cell.getWaterHeight());
        }
        json.endObject();

        json.key("player").beginObject();
        if (!player.isEmpty())
        {
            const ESM::Position& position = player.getRefData().getPosition();
            writeVector(json, "position", osg::Vec3f(position.pos[0], position.pos[1], position.pos[2]));
            writeVector(json, "rotation", osg::Vec3f(position.rot[0], position.rot[1], position.rot[2]));
        }
        json.endObject();

        json.key("camera").beginObject();
        json.key("mode").value(static_cast<double>(static_cast<int>(mRendering.getCamera()->getMode())));
        writeMatrix(json, "view", camera->getViewMatrix());
        writeMatrix(json, "projection", camera->getProjectionMatrix());
        json.key("near").value(mRendering.getNearClipDistance());
        json.key("far").value(mRendering.getViewDistance());
        json.key("field_of_view").value(mRendering.getFieldOfView());
        json.key("viewport_width").value(viewport == nullptr ? 0.0 : viewport->width());
        json.key("viewport_height").value(viewport == nullptr ? 0.0 : viewport->height());
        json.endObject();

        bool underwater = false;
        if (store != nullptr)
        {
            const MWWorld::TimeStamp time = world->getTimeStamp();
            json.key("time").beginObject();
            json.key("hour").value(time.getHour());
            json.key("day").value(static_cast<double>(time.getDay()));
            json.pair("month", world->getTimeManager()->getMonthName());
            json.endObject();

            json.key("weather").beginObject();
            const MWWorld::Weather* const current = world->getCurrentWeather();
            json.pair("current", current == nullptr ? std::string() : current->mId.toDebugString());
            const MWWorld::Weather* const next = world->getNextWeather();
            json.pair("next", next == nullptr ? std::string() : next->mId.toDebugString());
            json.key("transition").value(world->getWeatherTransition());
            json.endObject();

            underwater = world->isUnderwater(player, 0.5f);
        }

        json.key("fog").beginObject();
        json.key("start").value(mFog.getFogStart(underwater));
        json.key("end").value(mFog.getFogEnd(underwater));
        writeVector(json, "colour", mFog.getFogColor(underwater));
        json.key("underwater").value(underwater);
        json.endObject();

        writeVector(json, "sun_light_position", mRendering.getSunLightPosition());

        const MWBase::WindowManager* const windows = MWBase::Environment::get().getWindowManager();
        json.key("gui").beginObject();
        json.key("menu").value(windows != nullptr && windows->isGuiMode());
        json.key("mode").value(static_cast<double>(windows == nullptr ? 0 : static_cast<int>(windows->getMode())));
        json.endObject();

        json.key("views").beginArray();
        for (const std::string& name : mViews)
            json.value(name);
        json.endArray();

        if (events > 0)
            writeEvents(json, mBlackBox.lastEvents(events));
        json.endObject();
        return json.text();
    }

    std::array<std::string, 3> CaptureManager::watermarkLines(
        const std::string& id, const std::string& note, const std::string& wallTime) const
    {
        const Diagnostics::Runtime& facts = Diagnostics::runtime();
        const MWWorld::CellStore* const store = playerCell();
        const std::string cell = store == nullptr ? std::string("menu") : std::string(store->getCell()->getNameId());
        const std::string device = facts.mDeviceName.empty()
            ? facts.mGlRenderer + " " + facts.mGlVersion
            : facts.mDeviceName + " " + facts.mDriver + " " + facts.mApiVersion;
        return { Diagnostics::buildStamp(), facts.mRendererEntry + " " + device,
            cell + " f" + std::to_string(frame()) + " " + wallTime + " cap:" + id + " " + note };
    }

    void CaptureManager::request(const CaptureSchedule::Due& due, unsigned viewerFrame)
    {
        const Diagnostics::Runtime& facts = Diagnostics::runtime();
        auto pending = std::make_unique<PendingCapture>();
        pending->mDue = due;
        Diagnostics::Manifest& manifest = pending->mManifest;
        manifest.mId = due.mId;
        manifest.mKind = due.mKind == CaptureKind::Trace ? "trace" : "snapshot";
        manifest.mNote = due.mOptions.mNote;
        manifest.mQuality = due.mOptions.mDeveloperQuality ? "dev" : "user";
        manifest.mWallTimeUtc = Diagnostics::utcTimestamp();
        manifest.mFrame = frame();
        manifest.mViewerFrame = viewerFrame;
        manifest.mBuild = Diagnostics::buildIdentity();
        manifest.mRenderer = Diagnostics::rendererIdentity();
        manifest.mDevice = facts.mDeviceName.empty() ? facts.mGlRenderer : facts.mDeviceName;
        manifest.mWatermarkLines = watermarkLines(due.mId, due.mOptions.mNote, manifest.mWallTimeUtc);

        // The captured frame is the one RenderDoc records.
        if (triggerRenderDoc())
            event("capture", "renderdoc " + due.mId);
        pending->mRows = due.mKind == CaptureKind::Trace ? mTraceRows.take() : mBlackBox.snapshot().mRows;
        pending->mPreRoll = due.mKind == CaptureKind::Trace ? mTraceRows.preRoll() : 0;
        if (due.mKind == CaptureKind::Trace)
        {
            const std::vector<Diagnostics::ScopeRecord> scopes = mScopes.scopes();
            const std::string verdict = Diagnostics::verdictLine(
                Diagnostics::traceVerdict(pending->mRows, scopes.size(), waitScopes(scopes)), scopes);
            const std::array<std::string, 3> lines = watermarkLines(due.mId, verdict, manifest.mWallTimeUtc);
            mVerdict = lines[0] + "\n" + lines[1] + "\n" + lines[2];
            mVerdictUntil = monotonicSeconds() + sVerdictSeconds;
        }
        manifest.mRows = pending->mRows.size();
        // A snapshot leaves a running trace alone.
        if (due.mKind == CaptureKind::Trace)
        {
            const Diagnostics::TraceResult& trace = pending->mTrace = endRecording();
            if (trace.mDroppedP1 + trace.mDroppedP2 > 0)
                manifest.mMeasures.push_back(
                    std::format("trace queue dropped {} P2 and {} P1 items", trace.mDroppedP2, trace.mDroppedP1));
            if (trace.mFiles.contains("video/video.json") && mVideo.dropped() > 0)
                manifest.mMeasures.push_back(std::format("trace video dropped {} shots over budget", mVideo.dropped()));
        }
        pending->mIdentity = identityJson();
        pending->mConfig = configJson();
        pending->mSituation = situationJson(frame(), due.mOptions.mNote, sSituationEvents);
        CaptureInputs& inputs = pending->mInputs;
        inputs.mWantGui = due.mOptions.mGuiImage;
        inputs.mStamp = mWatermark && Settings::diagnostics().mWatermarkOnCapture;
        inputs.mLossless = due.mOptions.mDeveloperQuality;
        pending->mCensus = censusJson(mRendering.getClockwork(), mRendering.getGpuScene());
#ifdef OPENMW_USE_VULKAN
        if (Clockwork::Renderer* const renderer = mRendering.getClockwork())
        {
            // A capture given up on may still arrive.
            Clockwork::CapturedFrame stale;
            renderer->takeCapture(stale);
            renderer->requestCapture(inputs.mWantGui);
            mPending = std::move(pending);
            return;
        }
#endif
        // OpenGL reads the frame back at once.
        const osg::Viewport* const viewport = mViewer->getCamera()->getViewport();
        const int width = viewport == nullptr ? 0 : static_cast<int>(viewport->width());
        const int height = viewport == nullptr ? 0 : static_cast<int>(viewport->height());
        if (width <= 0 || height <= 0)
            inputs.mImageError = "The window has no viewport";
        else
        {
            inputs.mImage = new osg::Image;
            if (inputs.mWantGui)
                inputs.mGui = new osg::Image;
            mRendering.screenshot(inputs.mImage, width, height, inputs.mGui.get());
        }
        mPending = std::move(pending);
        finish();
    }

    void CaptureManager::progress()
    {
#ifdef OPENMW_USE_VULKAN
        // Only a Vulkan capture waits for its frame.
        Clockwork::Renderer& renderer = *mRendering.getClockwork();
        PendingCapture& pending = *mPending;
        if (!pending.mCopied)
        {
            // The captured frame's cull has just run.
            pending.mCopied = true;
            noteViews(renderer.viewNames());
            if (GpuScene* const scene = mRendering.getGpuScene())
            {
                pending.mRendererState = rendererStateJson(*scene, renderer.presentState());
                pending.mOcclusion = occlusionJson(*scene);
                pending.mDraw = scene->drawTables();
                pending.mMaterials = scene->materialTables();
                pending.mScene = scene->sceneTables();
                pending.mInputs.mTables = scene->copyTableRegistries();
                pending.mInputs.mPipelines = scene->state().mPipelineRecords;
            }
            return;
        }
        // Past this the capture goes without its frame.
        constexpr unsigned waitFrames = 60;
        if (!renderer.takeCapture(pending.mInputs.mFrame) && ++pending.mWaited < waitFrames)
            return;
#endif
        finish();
    }

    void CaptureManager::finish()
    {
        const std::unique_ptr<PendingCapture> pending = std::move(mPending);
        const CaptureSchedule::Due& due = pending->mDue;
        const Diagnostics::Runtime& facts = Diagnostics::runtime();
        CaptureInputs& inputs = pending->mInputs;
        const auto text = [](std::string& value) { return [value = std::move(value)] { return value; }; };

        std::vector<Diagnostics::Section> sections;
        Diagnostics::Section identity = makeSection("identity", "A", Diagnostics::Priority::P0,
            std::size_t{ 256 } * 1024, "identity.json", text(pending->mIdentity));
        // The capture's device, loadable by the Profiles layer.
        if (!facts.mDeviceProfile.empty())
            identity.mEntries.push_back(
                Diagnostics::SectionEntry{ "profile.json", [profile = facts.mDeviceProfile] { return profile; } });
        sections.push_back(std::move(identity));
        sections.push_back(makeSection("config", "B", Diagnostics::Priority::P0, std::size_t{ 160 } * 1024,
            "config.json", text(pending->mConfig)));
        Diagnostics::Section situation = makeSection("situation", "C", Diagnostics::Priority::P0,
            std::size_t{ 32 } * 1024, "situation.json", text(pending->mSituation));
        situation.mEntries.push_back(Diagnostics::SectionEntry{ "census.json", text(pending->mCensus) });
        sections.push_back(std::move(situation));
#ifdef OPENMW_USE_VULKAN
        GpuScene* const scene = mRendering.getGpuScene();
        Clockwork::Renderer* const renderer = mRendering.getClockwork();
        if (scene == nullptr || renderer == nullptr || inputs.mTables == nullptr)
            sections.push_back(absentSection("renderer_state", "D", Diagnostics::Priority::P1));
        else
        {
            scene->takeTableRows(*inputs.mTables);
            Diagnostics::Section state = makeSection("renderer_state", "D", Diagnostics::Priority::P1,
                std::size_t{ 2 } * 1024 * 1024, "renderer_state.json", text(pending->mRendererState));
            state.mEntries.push_back(Diagnostics::SectionEntry{ "occlusion.json", text(pending->mOcclusion) });
            state.mEntries.push_back(Diagnostics::SectionEntry{ "tables/draw.json", text(pending->mDraw) });
            state.mEntries.push_back(Diagnostics::SectionEntry{ "tables/materials.json", text(pending->mMaterials) });
            state.mEntries.push_back(Diagnostics::SectionEntry{ "tables/scene.json", text(pending->mScene) });
            state.mEntries.push_back(
                Diagnostics::SectionEntry{ "tables/lights.json", [lights = scene->lightTables()] { return lights; } });
            state.mEntries.push_back(Diagnostics::SectionEntry{
                "tables/commands.json", [tables = inputs.mTables] { return tables->commandTables(); } });
            inputs.mStateAt = sections.size();
            sections.push_back(std::move(state));
        }
#else
        sections.push_back(absentSection("renderer_state", "D", Diagnostics::Priority::P1));
#endif

        inputs.mImagesAt = sections.size();
        sections.push_back(emptySection("images", "E", Diagnostics::Priority::P1));

#ifdef OPENMW_USE_VULKAN
        inputs.mShadows = mRendering.takeShadowState();
        if (renderer != nullptr)
        {
            inputs.mClockwork = true;
            inputs.mSlotGrid = scene != nullptr ? scene->slotGridWords() : std::vector<std::uint32_t>();
            inputs.mPyramid = scene != nullptr ? scene->takePyramid() : std::vector<Clockwork::PyramidLevel>();
            inputs.mTargets = renderer->takeTargets();
            inputs.mProjection = mViewer->getCamera()->getProjectionMatrix();
            inputs.mFar = mRendering.getViewDistance();
            inputs.mPlayer = playerPosition();
            inputs.mKeep = std::move(pending->mTrace.mTouched);
        }
        inputs.mShadowsAt = sections.size();
        sections.push_back(emptySection("shadows", "J", Diagnostics::Priority::P1));
#else
        sections.push_back(absentSection("shadows", "J", Diagnostics::Priority::P1));
#endif

#ifdef OPENMW_USE_VULKAN
        if (scene == nullptr || renderer == nullptr)
        {
            sections.push_back(absentSection("shaders", "F", Diagnostics::Priority::P1));
            sections.push_back(absentSection("shader_sources", "F", Diagnostics::Priority::P2));
        }
        else
        {
            inputs.mShaderManager = &mRendering.getResourceSystem()->getSceneManager()->getShaderManager();
            inputs.mCache = &renderer->pipelineCache();
            inputs.mShadersAt = sections.size();
            sections.push_back(emptySection("shaders", "F", Diagnostics::Priority::P1, std::size_t{ 64 } * 1024));
            inputs.mSourcesAt = sections.size();
            sections.push_back(emptySection("shader_sources", "F", Diagnostics::Priority::P2));
        }
#else
        sections.push_back(absentSection("shaders", "F", Diagnostics::Priority::P1));
        sections.push_back(absentSection("shader_sources", "F", Diagnostics::Priority::P2));
#endif

        Diagnostics::Section timings = emptySection(
            "timings", "G", Diagnostics::Priority::P0, pending->mRows.size() * sizeof(Diagnostics::TimingRow));
        timings.mEntries.push_back(
            Diagnostics::SectionEntry{ "scopes.json", [scopes = mScopes.toJson()] { return scopes; } });
        timings.mEntries.push_back(Diagnostics::SectionEntry{ "timings.jsonl",
            [rows = std::move(pending->mRows), preRoll = pending->mPreRoll, scopes = mScopes.scopes(),
                counters = mCounters.names()] {
                return Diagnostics::timingsToJsonl(rows, scopes, counters, preRoll);
            } });
        sections.push_back(std::move(timings));

        Diagnostics::Section logs = makeSection(
            "logs", "H", Diagnostics::Priority::P0, sLogLimit, "logs/openmw.log", [path = mEnvironment.mLogPath] {
                std::string tail(sLogLimit, '\0');
                tail.resize(Diagnostics::readTail(path, std::span<char>(tail.data(), tail.size())));
                return Diagnostics::maskHome(tail);
            });
#ifdef OPENMW_USE_VULKAN
        if (renderer != nullptr)
            logs.mEntries.push_back(Diagnostics::SectionEntry{ "logs/messages.json",
                [messages = renderer->device().instance().messageLog().toJson()] { return messages; } });
#endif
        sections.push_back(std::move(logs));
        if (due.mKind == CaptureKind::Trace)
        {
            Diagnostics::Section traced = emptySection("trace", "I", Diagnostics::Priority::P1);
            for (auto& [path, contents] : pending->mTrace.mFiles)
                addBlob(traced, path, std::move(contents));
            sections.push_back(std::move(traced));
        }
        else
            sections.push_back(absentSection("trace", "I", Diagnostics::Priority::P1, "a snapshot"));

        // Encoding runs on the writer thread.
        mWriter.submit(mEnvironment.mDirectory, pending->mManifest, std::move(sections), Diagnostics::Budget{},
            [inputs = std::move(inputs)](
                Diagnostics::Manifest& manifest, std::vector<Diagnostics::Section>& built) mutable {
                addFrameImages(inputs, manifest, built[inputs.mImagesAt]);
#ifdef OPENMW_USE_VULKAN
                addRendererSections(inputs, manifest, built);
#endif
            });
        mSubmitted = true;
        std::erase(mExitWaits, due.mId);
        event("capture", "written " + due.mId);
    }
}
