#include "gpuscenevk.hpp"

#include "../frame/framedriver.hpp"
#include "../frame/preparation.hpp"
#include "foggloom.hpp"
#include <components/nifosg/particle.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <limits>
#include <span>
#include <typeinfo>
#include <utility>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/diagnostics/tracerecorder.hpp>
#include <components/misc/thread.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include "../../ripples.hpp"

namespace MWRender
{
    namespace
    {
        using namespace GpuRecords;

        constexpr VkDeviceSize sMinArena = 1 << 16;

        // Gameplay keeps a lagging stage; preparation rebuilds it.
        bool rebuildsStage(std::uint64_t built, std::uint64_t generation, bool samplesDiffer)
        {
            if (built != generation)
                return Clockwork::CompileScope::allowed();
            return samplesDiffer;
        }

        constexpr std::array sStageNames = {
            "gpuscene_cull.comp",
            "gpuscene_commands.comp",
            "gpuscene_skin.comp",
            "gpuscene_particles.comp",
            "gpuscene_simulate.comp",
            "gpuscene_particleview.comp",
            "gpuscene_particlebounds.comp",
            "gpuscene_pose.comp",
            "gpuscene_raycast.comp",
            "gpuscene_downsample.comp",
            "gpuscene_ambient.comp",
            "gpuscene_ambientblur.comp",
            "gpuscene_fogfill.comp",
            "gpuscene_fogintegrate.comp",
            "gpuscene_fogfill.comp",
            "gpuscene_fogintegrate.comp",
            "gpuscene_fogspread.comp",
            "gpuscene_sun.comp",
            "gpuscene_reflection.comp",
            "gpuscene_compact.comp",
            "gpuscene_worldroom.comp",
            "gpuscene_worldbounds.comp",
            "gpuscene_bounce.comp",
            "gpuscene_bounce.comp",
            "gpuscene_bounce.comp",
            "gpuscene_bounce.comp",
            "gpuscene_voxelinject.comp",
            "gpuscene_worldsoft.comp",
            "gpuscene_layerlight.comp",
            "gpuscene_slotshade.comp",
            "gpuscene_slabs.comp",
            "gpuscene_slabpack.comp",
            "gpuscene_waterrect.comp",
            "gpuscene_layerreset.comp",
            "gpuscene_simulate.comp",
            "gpuscene_orderedstream.comp",
        };

        /// The light stages live outside compatibility/.
        constexpr std::array sLightStageNames = {
            "core/lighting/cluster.comp",
            "core/lighting/cull.comp",
            "core/lighting/slots.comp",
            "core/lighting/bound.comp",
        };

        constexpr std::array sRippleStageNames = {
            "core/ripples_blobber.comp",
            "core/ripples_simulate.comp",
        };

        /// Texels one ripple group covers along each axis.
        constexpr std::uint32_t sRippleGroup = 16;

        VkDeviceSize nextCapacity(VkDeviceSize capacity, VkDeviceSize required)
        {
            VkDeviceSize result = std::max<VkDeviceSize>(capacity, sMinArena);
            while (result < required)
                result += std::max<VkDeviceSize>(result / 2, sMinArena);
            // Fills take whole words.
            return (result + 15) / 16 * 16;
        }

        static_assert(sizeof(DownsampleParams) <= Vulkan::sPushBlockBytes);

        /// ripples_blobber.comp's push block.
        struct RippleParams
        {
            float mOffset[2];
            std::int32_t mCount;
            float mTime;
        };
        static_assert(sizeof(RippleParams) <= Vulkan::sPushBlockBytes);

        /// Units the occlusion reaches, then its fade.
        constexpr float sAmbientRadius = 48.f;
        constexpr float sAmbientFadeStart = 4096.f;
        constexpr float sAmbientFadeEnd = 6144.f;
        /// Threads one occlusion group runs.
        constexpr std::uint32_t sAmbientGroup = 8;

        static_assert(sizeof(AmbientParams) <= Vulkan::sPushBlockBytes);

        /// Occlusion radius, strength, then its fade.
        void occlusionTuning(float (&tuning)[4], float strength)
        {
            tuning[0] = sAmbientRadius;
            tuning[1] = strength;
            tuning[2] = sAmbientFadeStart;
            tuning[3] = sAmbientFadeEnd;
        }

        /// Pixels a unit spans one unit away.
        float occlusionScale(std::uint32_t width, const osg::Matrixd& projection)
        {
            return static_cast<float>(0.5 * width * projection(0, 0));
        }

        static_assert(sizeof(SunParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(AmbientBlurParams) <= Vulkan::sPushBlockBytes);

        /// gpuscene_bounce.comp's push block.
        struct BounceParams
        {
            float mInverseProjection[16];
            /// Target size, then the depth size.
            float mShape[4];
            /// Occlusion radius, strength, fade start, fade end.
            float mAmbientTuning[4] = {};
            /// View direction toward the sun; w zero turns rays off.
            float mToSun[4] = {};
            /// Occlusion pixels one unit spans at unit depth.
            float mAmbientScale = 0.f;
            /// Nonzero blurs the traced rays: its level, from one.
            std::uint32_t mBlurring = 0;
            /// Sun-filled far level, then the receiver index.
            std::uint32_t mFarFilled = 0;
            /// Group rows from here on run the occlusion.
            std::uint32_t mAmbientFrom = 0;
        };
        static_assert(sizeof(BounceParams) <= Vulkan::sPushBlockBytes);
        /// gpuscene_bounce.comp's blur levels.
        constexpr std::uint32_t sBounceLevels = 4;
        /// Its point table head, the count's word, words per point.
        constexpr std::uint32_t sBounceHead = 8;
        constexpr std::uint32_t sPointCountWord = 3;
        constexpr VkDeviceSize sPointWords = 8;
        /// Table slots, whatever the target's size.
        constexpr std::uint32_t sPointSlotsLeast = 1u << 16;
        constexpr std::uint32_t sPointSlotsMost = 1u << 22;

        /// gpuscene_worldsoft.comp's push block.
        struct WorldSoftParams
        {
            float mInverseProjection[16];
            /// Target size, then the depth size.
            float mShape[4];
            /// Nonzero blurs the shares the first pass found.
            std::uint32_t mBlurring = 0;
        };
        static_assert(sizeof(WorldSoftParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(SlotShadeParams) <= Vulkan::sPushBlockBytes);

        /// Surface records and particle RGB for 96^3 voxels.
        constexpr VkDeviceSize sVoxelCount = VkDeviceSize{ 96 } * 96 * 96;
        constexpr VkDeviceSize sVoxelBytes = sVoxelCount * 12 * sizeof(std::uint32_t);
        /// Near voxels of 32 units, then far ones of 128.
        constexpr std::uint32_t sVoxelLevels = 2;
        /// Occupancy and glow bits, glow bricks, glide bits, the share.
        constexpr VkDeviceSize sOccupancyBytes
            = sVoxelCount * sVoxelLevels * 4 / 8 + sVoxelCount * sVoxelLevels / 64 / 8 + 16;
        /// gpuscene_voxelinject.comp's groups per light: 32x32 samples per face.
        constexpr std::uint32_t sVoxelInjectGroups = 6 * 32 * 32 / 256;
        /// gpuscene_voxelinject.comp's sun rays per lattice side, and its tile.
        constexpr std::uint32_t sSunLattice = 352;
        /// gpuscene_voxelinject.comp's push block for sun rays.
        struct SunRayParams
        {
            std::uint32_t mClearing = 0;
            /// Sun rays near or far; glowing patches from three.
            std::uint32_t mSunRays = 1;
            /// Emitter tasks, and the levels their points reach.
            std::uint32_t mTasks = 0;
            std::uint32_t mLevels = 0;
            float mSpace[16] = {};
            float mToward[3] = {};
            /// The eye on the lattice, in near rays.
            float mEyeX = 0.f;
            std::uint32_t mAlbedoHalf = 0;
            float mEyeY = 0.f;
            VkDeviceAddress mGlow = 0;
            VkDeviceAddress mTaskList = 0;
            VkDeviceAddress mPoints = 0;
        };
        static_assert(offsetof(SunRayParams, mGlow) == 104 && sizeof(SunRayParams) <= Vulkan::sPushBlockBytes);
        /// The replaced GI map; sun rays read it through mPoints.
        struct GlideParams
        {
            float mSpace[16] = {};
            /// Toward its sun, then the new map's share.
            float mToward[4] = {};
            float mEye[4] = {};
        };
        static_assert(sizeof(GlideParams) == 96);
        /// gpuscene_voxelinject.comp's first glowing patch mode.
        constexpr std::uint32_t sGlowRays = 3;
        /// Its particle point modes, then the gather.
        constexpr std::uint32_t sGlowPoints = 5;
        constexpr std::uint32_t sPointGather = 7;
        /// Its point cap, after the dispatch and count.
        constexpr VkDeviceSize sPointRecords = 16384;
        constexpr VkDeviceSize sPointHead = 16;
        /// lib/light/gialbedo.glsl's cells.
        constexpr VkDeviceSize sAlbedoBytes = VkDeviceSize{ Clockwork::sAlbedoCells } * sizeof(std::uint32_t);
        constexpr std::uint32_t sSunTileX = 32;
        constexpr std::uint32_t sSunTileY = 8;
        static_assert(sSunLattice % sSunTileX == 0 && sSunLattice % sSunTileY == 0);

        static_assert(sizeof(WorldRoomParams) <= Vulkan::sPushBlockBytes);
        static_assert(sizeof(WorldBoundsParams) <= Vulkan::sPushBlockBytes);

        /// Room map texels per face side.
        constexpr std::uint32_t sWorldRoomSize = 32;
        /// Texels one room dispatch group covers per side.
        constexpr std::uint32_t sWorldRoomGroup = 8;
        /// A cleared room reaches past every light.
        constexpr float sWorldRoomFar = 60000.f;

        static_assert(sizeof(LightBoundParams) <= Vulkan::sPushBlockBytes);

        /// Fog volume cells: low, medium, high.
        constexpr std::array<std::array<std::uint32_t, 3>, 3> sFogSizes{ {
            { 128, 72, 48 },
            { 160, 90, 64 },
            { 192, 108, 96 },
        } };
        /// Fog's medium cells, then 16 slices out to far.
        constexpr std::array<std::uint32_t, 3> sLayerLightSize{ 160, 90, 80 };
        /// Threads one fog group runs across.
        constexpr std::uint32_t sFogGroup = 8;
        /// Words the fill spreads its cap tally over.
        constexpr std::uint32_t sFogTallyWords = 64;
        /// Fine cells per spread cell, as lib/light/fogvolume.glsl.
        constexpr std::uint32_t sFogSpreadStep = 4;
        /// Spread cells gpuscene_fogspread.comp holds per slice.
        constexpr std::uint32_t sFogSpreadCells = 1296;
        static_assert(std::ranges::all_of(sFogSizes, [](const std::array<std::uint32_t, 3>& size) {
            return ((size[0] + sFogSpreadStep - 1) / sFogSpreadStep) * ((size[1] + sFogSpreadStep - 1) / sFogSpreadStep)
                <= sFogSpreadCells;
        }));

        static_assert(sizeof(FogLightParams) <= Vulkan::sPushBlockBytes);

        /// The glow's energy per scale, linear falloff and fade included.
        double fogGlowEnergy(double scale)
        {
            // Core over radius, as the fill's kernel.
            const double core = 0.125 * scale;
            constexpr int steps = 256;
            double sum = 0;
            for (int step = 0; step < steps; ++step)
            {
                const double at = (step + 0.5) / steps;
                double fade = std::clamp((at - 0.75) / 0.25, 0.0, 1.0);
                fade = 1.0 - fade * fade;
                sum += at * fade * fade / (at * at + core * core);
            }
            return sum / steps / (1.0 - core * std::atan(1.0 / core));
        }

        /// Horizon tiles one frame uploads; the rest wait.
        constexpr std::size_t sHorizonTilesPerFrame = 16;

        /// Every level of the first layer.
        VkImageMemoryBarrier2 makeImageBarrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
            VkImageLayout to, VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess,
            VkPipelineStageFlags2 targetStage, VkAccessFlags2 targetAccess)
        {
            return Vulkan::imageBarrier(image, { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1 }, from, to, sourceStage,
                sourceAccess, targetStage, targetAccess);
        }

        /// Hands the depth attachment to compute reads.
        VkImageMemoryBarrier2 openDepth(const Vulkan::ImageHandle& depth)
        {
            return makeImageBarrier(depth.mImage, Vulkan::depthAspects(depth.mFormat),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        /// Returns the depth to the next depth tests.
        VkImageMemoryBarrier2 closeDepth(const Vulkan::ImageHandle& depth)
        {
            return makeImageBarrier(depth.mImage, Vulkan::depthAspects(depth.mFormat),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        }

        /// The depth-corrected inverse projection, as floats.
        void packInverse(float (&target)[16], const osg::Matrixd& projection)
        {
            const osg::Matrixd inverse = osg::Matrixd::inverse(projection * Clockwork::depthCorrection(true));
            for (int index = 0; index < 16; ++index)
                target[index] = static_cast<float>(inverse.ptr()[index]);
        }

        /// Binds the compute set and the level set.
        void bindComputeSets(
            VkCommandBuffer commands, VkPipelineLayout layout, VkDescriptorSet compute, VkDescriptorSet levels)
        {
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &compute, 0, nullptr);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 3, 1, &levels, 0, nullptr);
        }

        /// Clears a fresh colour target for fragment reads.
        void clearFresh(
            const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage image, const VkClearColorValue& value)
        {
            dispatch.barrier(commands,
                makeImageBarrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT));
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
            dispatch.barrier(commands,
                makeImageBarrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
        }

        void bufferBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkPipelineStageFlags2 source,
            VkAccessFlags2 read, VkPipelineStageFlags2 target, VkAccessFlags2 write)
        {
            dispatch.barrier(commands, Vulkan::memoryBarrier(source, read, target, write));
        }

        /// Casters, samples and copies of colour cells take turns.
        void albedoBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands)
        {
            constexpr VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            constexpr VkAccessFlags2 access = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bufferBarrier(dispatch, commands, stages, access, stages, access);
        }

        constexpr const char* sFogFillPath = "compatibility/gpuscene_fogfill.comp";
        constexpr const char* sLayerLightPath = "compatibility/gpuscene_layerlight.comp";
        constexpr const char* sBouncePath = "compatibility/gpuscene_bounce.comp";
        constexpr const char* sVoxelInjectPath = "compatibility/gpuscene_voxelinject.comp";
        constexpr const char* sWorldSoftPath = "compatibility/gpuscene_worldsoft.comp";
        constexpr const char* sSlotShadePath = "compatibility/gpuscene_slotshade.comp";
        constexpr const char* sCullPath = "compatibility/gpuscene_cull.comp";

        /// Shadows without upgrades hide cubes from surfaces only.
        Shader::ShaderManager::DefineMap readCubes(Shader::ShaderManager::DefineMap defines)
        {
            if (Settings::vulkanShading().mWorldCubes)
            {
                defines["localShadows"] = "1";
                defines["localWorldShadows"] = "1";
            }
            return defines;
        }

        Shader::ShaderManager::DefineMap fogFillDefines()
        {
            return readCubes({ { "reverseZ", "1" }, { "fogLights", "1" }, { "lightingMethodClustered", "1" } });
        }

        /// @param pass Texels, point collection, point trace, blur.
        Shader::ShaderManager::DefineMap bounceDefines(VkSampleCountFlagBits samples, bool cubes, int pass)
        {
            return readCubes({
                { "reverseZ", "1" },
                { "multisample", samples != VK_SAMPLE_COUNT_1_BIT ? "1" : "0" },
                { "lightingMethodClustered", "1" },
                { "cubeVoxels", cubes ? "1" : "0" },
                { "bouncePass", std::to_string(pass) },
            });
        }

        Shader::ShaderManager::DefineMap worldSoftDefines(VkSampleCountFlagBits samples)
        {
            return {
                { "reverseZ", "1" },
                { "multisample", samples != VK_SAMPLE_COUNT_1_BIT ? "1" : "0" },
                { "lightingMethodClustered", "1" },
            };
        }

        Shader::ShaderManager::DefineMap slotShadeDefines(VkSampleCountFlagBits samples)
        {
            Shader::ShaderManager::DefineMap defines = worldSoftDefines(samples);
            // Slots read the instanced receivers' flags.
            defines["gpuInstanced"] = "1";
            return defines;
        }
    }

    GpuScene::Vk::Vk(GpuScene& scene, const Clockwork::SceneDevice& device)
        : mDevice(device)
        , mFogGlowShape(1.f - 0.125f * std::atan(8.f))
    {
        // Twins compiled before the first frame use these defines.
        mTwinGeneration = scene.mShaderManager.getDefineGeneration();
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device.mDevice->physical(), &properties);
        mStorageLimit = properties.limits.maxStorageBufferRange;
        mStorageAlignment = properties.limits.minStorageBufferOffsetAlignment;
        // Integrated and other devices test coarser sweeps.
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            mSweepSegments = 8;
        else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            mSweepSegments = 4;

        constexpr VkBufferUsageFlags addressed = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
            | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        constexpr VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | addressed;

        const auto name = [&](Arena& arena, const char* label, VkBufferUsageFlags usage) {
            arena.mName = label;
            arena.mUsage = usage;
        };
        name(mVertex, "gpu vertices", addressed | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        name(mIndex, "gpu indices", addressed | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        name(mInstance, "gpu instances", storage);
        name(mBatch, "gpu batches", storage);
        name(mMaterial, "gpu materials", storage);
        name(mOcclusion, "gpu occlusion", storage);
        name(mSkinSource, "gpu skin source", storage);
        name(mOrder, "gpu ordered instances", storage);
        grow(mOrder, sizeof(GpuOrder));
        name(mStreamWork, "ordered stream work", storage);
        for (Arena& arena : mOrderedStreams)
            name(arena, "ordered blend stream",
                storage | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        name(mSkinGroup, "gpu skin groups", storage);
        name(mSkinRange, "gpu skin ranges", storage);
        name(mSkinInfluence, "gpu skin influences", storage);
        name(mSkinTask, "gpu skin tasks", storage);
        name(mSkinMatrix, "gpu skin matrices", storage);
        // Vertex stages bind the poses before any exist.
        grow(mSkinMatrix, sizeof(GpuSkinMatrix));
        name(mRigRecord, "gpu rig records", storage);
        name(mRigBone, "gpu rig bones", storage);
        name(mPoseTask, "gpu pose tasks", storage);
        name(mPoseSource, "gpu pose source", storage);
        name(mParticles, "gpu particles", storage);
        name(mParticleSteps, "gpu particle steps", storage);
        name(mParticleViews, "gpu particle views", storage);
        name(mParticleBounds, "gpu particle bounds", storage);
        for (ParticleFeedback& feedback : mParticleFeedback)
        {
            feedback.mReadback.mName = "particle bounds readback";
            feedback.mReadback.mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            feedback.mReadback.mHost = true;
        }
        name(mRay, "gpu rays", storage);
        name(mRayTask, "gpu ray tasks", storage);
        name(mHit, "gpu ray hits", storage);
        mHit.mHost = true;
        name(mCount, "gpu counts", storage);
        name(mVisible, "gpu visible", storage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        name(mCommand, "gpu commands", storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        name(mBucketSpan, "gpu bucket spans", storage);
        name(mDepthSpan, "gpu depth bucket spans", storage);
        name(mDepthBatch, "gpu depth batches", storage);
        name(mView, "gpu views", storage);
        name(mDynamicInstance, "gpu dynamic instances", storage);
        name(mDynamicVisible, "gpu dynamic visible", storage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        name(mDynamicCommand, "gpu dynamic commands", storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        name(mActorTopology, "gpu actor topology", storage);
        // Dynamic draws bind the topology before any exists.
        grow(mActorTopology, sizeof(std::uint32_t));
        name(mLightMask, "gpu light masks", storage);
        name(mLocalSlot, "gpu shadow slots", storage);
        // Receivers bind the slots before any exist.
        grow(mLocalSlot, sizeof(SceneUtil::LocalShadowManager::SlotData));
        name(mCluster, "gpu clusters", storage);
        name(mPointLight, "gpu point lights", storage);
        name(mLightGrid, "gpu light grid", storage);
        name(mClusterIndex, "gpu cluster indices", storage);
        name(mLightCounter, "gpu light counter", storage);
        name(mSlotGrid, "gpu slot grid", storage);
        name(mCapsuleGrid, "gpu actor capsules", storage);
        name(mReflectionLights.mPointLight, "gpu reflection point lights", storage);
        name(mReflectionLights.mLightGrid, "gpu reflection light grid", storage);
        name(mReflectionLights.mClusterIndex, "gpu reflection cluster indices", storage);
        name(mReflectionLights.mLightCounter, "gpu reflection light counter", storage);
        mViewLights.resize(Clockwork::sOnDemandViews);
        for (ReflectionLights& lights : mViewLights)
        {
            name(lights.mPointLight, "gpu view point lights", storage);
            name(lights.mLightGrid, "gpu view light grid", storage);
            name(lights.mClusterIndex, "gpu view cluster indices", storage);
            name(lights.mLightCounter, "gpu view light counter", storage);
        }
        // Draws bind the capsules before any exist.
        grow(mCapsuleGrid, sCapsuleHead);
        name(mClusterBound, "gpu cluster bounds", storage);
        name(mVoxelOccupancy, "gpu voxel occupancy", storage);
        name(mVoxelLight, "gpu voxel light", storage);
        name(mGiAlbedo, "gpu GI albedo cells", storage);
        name(mActorBounce, "gpu actor bounce", storage);
        grow(mActorBounce, 32);
        name(mBouncePoints, "gpu bounce points", storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        for (Arena& arena : mPointTally)
        {
            name(arena, "gpu bounce point tally", storage);
            arena.mHost = true;
            grow(arena, 2 * sizeof(std::uint32_t));
        }
        // Only discrete GPUs gather through the voxels.
        const bool voxels = mDevice.mDevice->caps().mDiscrete && Settings::shaders().mIndirectLight > 0.f;
        grow(mVoxelOccupancy, voxels ? sOccupancyBytes : sizeof(std::uint32_t));
        grow(mVoxelLight, voxels ? sVoxelLevels * sVoxelBytes : sizeof(std::uint32_t));
        grow(mGiAlbedo, voxels ? sAlbedoBytes : sizeof(std::uint32_t));
        mAlbedoFresh = mGiAlbedo.mCapacity >= sAlbedoBytes;
        name(mBoundWork, "gpu bound work", storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        name(mLayerSlots, "gpu layer slots", storage);
        // Other views bind the empty record before the main ones.
        mBoundHead = (sizeof(SceneUtil::ClusterBound) + mStorageAlignment - 1) / mStorageAlignment * mStorageAlignment;
        grow(mClusterBound, mBoundHead + sizeof(SceneUtil::ClusterBound));
        for (Arena& arena : mMutableVertices)
            name(arena, "gpu mutable vertices", addressed | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        for (Arena& arena : mMutableIndices)
            name(arena, "gpu mutable indices", addressed | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        name(mUniform, "gpu uniforms", VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | addressed);
        mUniform.mHost = true;
        for (Arena& arena : mSurfaceRegions)
        {
            name(arena, "gpu surface regions", addressed);
            arena.mHost = true;
        }
        for (Arena& arena : mGlowRegions)
        {
            name(arena, "gpu glow patches", addressed);
            arena.mHost = true;
        }
        name(mGlowPoints, "gpu glow points", storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        grow(mUniform, sFootprintOffset + sizeof(Clockwork::Footprints) * Vulkan::sFramesInFlight);
        name(mBucket, "gpu bucket blocks",
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        mBucket.mHost = true;
        for (std::size_t index = 0; index < mPlacements.size(); ++index)
            name(mPlacements[index], "gpu placements", storage);
        for (Arena& arena : mReflectionSamples)
            name(arena, "reflection samples", storage);
        for (Arena& arena : mWaterRects)
            name(arena, "water rectangle", storage);
        for (Arena& arena : mSunCounts)
        {
            name(arena, "gpu sun counts", storage);
            arena.mHost = true;
            grow(arena, 2 * sizeof(std::uint32_t));
        }
        for (Arena& arena : mFogTally)
        {
            name(arena, "gpu fog tally", storage);
            arena.mHost = true;
            grow(arena, sFogTallyWords * sizeof(std::uint32_t));
        }
        for (Arena& arena : mFogCount)
        {
            name(arena, "gpu fog cap counts", storage);
            grow(arena, sFogTallyWords * sizeof(std::uint32_t));
        }
        for (Arena& arena : mSlotOverflow)
        {
            name(arena, "gpu slot overflow", storage);
            arena.mHost = true;
            grow(arena, sizeof(std::uint32_t));
        }
        for (Arena& arena : mSlotOverflowCount)
        {
            name(arena, "gpu slot overflow count", storage);
            grow(arena, sizeof(std::uint32_t));
        }

        resizePyramid(1, 1);

        Vulkan::TargetOptions target;
        target.mFormat = VK_FORMAT_D32_SFLOAT;
        target.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        // A cleared placeholder reads as no blocker.
        target.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        target.mWidth = 1;
        target.mHeight = 1;
        mShadowMap = Vulkan::createTarget(*device.mDevice, target, "gpu shadow placeholder");

        target.mLayers = Vulkan::Bindings::sShadowPasses;
        mLocalPlaceholder = Vulkan::createTarget(*device.mDevice, target, "gpu slot placeholder");

        VkSamplerCreateInfo shadowInfo{};
        shadowInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        shadowInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        shadowInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        shadowInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        shadowInfo.compareEnable = VK_TRUE;
        // Always passing keeps every fragment lit.
        shadowInfo.compareOp = VK_COMPARE_OP_ALWAYS;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &shadowInfo, nullptr, &mShadowSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mShadowSampler), VK_OBJECT_TYPE_SAMPLER, "gpu shadow sampler");

        // OSG's own shadow compare, on stored depth.
        shadowInfo.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        shadowInfo.magFilter = VK_FILTER_LINEAR;
        shadowInfo.minFilter = VK_FILTER_LINEAR;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &shadowInfo, nullptr, &mCascadeSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mCascadeSampler), VK_OBJECT_TYPE_SAMPLER, "gpu cascade sampler");

        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mPyramidSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mPyramidSampler), VK_OBJECT_TYPE_SAMPLER, "gpu pyramid sampler");

        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mOrthoSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mOrthoSampler), VK_OBJECT_TYPE_SAMPLER, "gpu ortho sampler");

        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mSkySampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mSkySampler), VK_OBJECT_TYPE_SAMPLER, "gpu sky sampler");

        // A border would fade the one-texel placeholder.
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mAmbientSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mAmbientSampler), VK_OBJECT_TYPE_SAMPLER, "gpu occlusion sampler");

        // The noise tiles the world.
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mFogNoiseSampler), "vkCreateSampler");
        device.mDevice->setName(
            Vulkan::objectHandle(mFogNoiseSampler), VK_OBJECT_TYPE_SAMPLER, "gpu fog noise sampler");

        // Cloud cover tiles the world through every level.
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mCloudSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mCloudSampler), VK_OBJECT_TYPE_SAMPLER, "gpu cloud sampler");
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;

        // Like the classic ripple texture: linear, zero past the edge.
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        Vulkan::check(
            vkCreateSampler(device.mDevice->handle(), &samplerInfo, nullptr, &mRippleSampler), "vkCreateSampler");
        device.mDevice->setName(Vulkan::objectHandle(mRippleSampler), VK_OBJECT_TYPE_SAMPLER, "gpu ripple sampler");

        Vulkan::TargetOptions white;
        white.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        white.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        white.mWidth = 1;
        white.mHeight = 1;
        mAmbientWhite = Vulkan::createTarget(*device.mDevice, white, "gpu occlusion placeholder");
        mRipplePlaceholder = Vulkan::createTarget(*device.mDevice, white, "gpu ripple placeholder");
        Vulkan::TargetOptions shares = white;
        shares.mFormat = VK_FORMAT_R32G32B32A32_UINT;
        mWorldSoftPlaceholder = Vulkan::createTarget(*device.mDevice, shares, "gpu world soft placeholder");

        Vulkan::TargetOptions fog;
        fog.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        fog.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        fog.mType = VK_IMAGE_TYPE_3D;
        fog.mWidth = 1;
        fog.mHeight = 1;
        mFogPlaceholder = Vulkan::createTarget(*device.mDevice, fog, "gpu fog placeholder");

        Vulkan::TargetOptions cloud;
        cloud.mFormat = VK_FORMAT_R8G8_UNORM;
        cloud.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        cloud.mWidth = Clockwork::sCloudSide;
        cloud.mHeight = Clockwork::sCloudSide;
        cloud.mLevels = Clockwork::sCloudLevels;
        mCloudCover = Vulkan::createTarget(*device.mDevice, cloud, "gpu cloud cover");

        // The main, record and audio threads, then the optional ones.
        const std::size_t reserved = 3
            + static_cast<std::size_t>(std::max(Settings::physics().mAsyncNumThreads.get(), 0))
            + static_cast<std::size_t>(std::max(Settings::lua().mLuaNumThreads.get(), 0))
            + Settings::navigator().mAsyncNavMeshUpdaterThreads;
        const std::size_t workers
            = Clockwork::compileWorkers(Misc::getUsableThreadCount(), reserved, Misc::getPhysicalMemoryBytes());
        mGraphics
            = std::make_unique<Clockwork::PipelineTable>(*device.mDevice, *device.mLayouts, *device.mCache, workers);
        Log(Debug::Info) << "Pipeline workers: " << workers << " of " << Misc::getUsableThreadCount() << " threads"
                         << (mGraphics->libraries() ? ", linking stage libraries" : "");

        Clockwork::CompileScope::require("fixed compute");
        std::vector<ComputeJob> jobs;
        planFixed(scene, jobs);
        const VkSampleCountFlagBits samples = device.mDevice->caps().mSamples;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            for (const Stage stage : { StageDownsample, StageAmbient, StageSun, StageLightBound })
                planDepth(scene, stage, samples, jobs);
        buildFixedJobs(scene, jobs);
        mPacks = mDevice.mDevice->caps().mCountedDraws && mRunnable[StageCompact];
    }

    void GpuScene::Vk::buildFixed(GpuScene& scene)
    {
        Clockwork::CompileScope::require("fixed compute");
        std::vector<ComputeJob> jobs;
        planFixed(scene, jobs);
        buildFixedJobs(scene, jobs);
        mPacks = mDevice.mDevice->caps().mCountedDraws && mRunnable[StageCompact];
    }

    void GpuScene::Vk::planFixed(GpuScene& scene, std::vector<ComputeJob>& jobs)
    {
        mFixedGeneration = scene.mShaderManager.getDefineGeneration();
        for (std::size_t stage = 0; stage < StageDownsampleSamples; ++stage)
        {
            // The lit fill and the bounce passes build at first use.
            if (stage == StageFogFillLights || stage == StageBounce || stage == StageBouncePoints
                || stage == StageBounceTrace || stage == StageBounceBlur || stage == StageVoxelInject
                || stage == StageWorldSoft || stage == StageLayerLight || stage == StageSlotShade)
                continue;
            if (stage == StageWorldBounds && !mDevice.mDevice->caps().mStorageExtended)
                continue;
            Shader::ShaderManager::DefineMap defines;
            // The device always stores reversed depth.
            defines["reverseZ"] = "1";
            if (stage == StageDownsample || stage == StageAmbient || stage == StageSun || stage == StageLightBound)
                defines["multisample"] = "0";
            // Lamp contact reads the clustered lights.
            if (stage == StageAmbient)
                defines["lightingMethodClustered"] = "1";
            if (stage == StageFogFill || stage == StageFogIntegrate)
                defines["fogLights"] = "0";
            else if (stage == StageSimulate || stage == StageSortParticles)
                defines["gridSort"] = stage == StageSortParticles ? "1" : "0";
            else if (stage == StageFogIntegrateLights)
            {
                defines["fogLights"] = "1";
                defines["lightingMethodClustered"] = "1";
            }
            // Only the lit stages read the local light terms.
            if (stage == StageFogFill || stage == StageFogIntegrate)
                defines["fogLights"] = "0";
            std::string path;
            if (stage >= StageRippleBlob)
                path = sRippleStageNames[stage - StageRippleBlob];
            else if (stage >= StageLightCluster)
            {
                path = sLightStageNames[stage - StageLightCluster];
                defines["lightCullWrite"] = "1";
                defines["workGroupSize"] = std::to_string(sClusterWorkGroup);
                defines["maxLightsPerCluster"] = std::to_string(sClusterLights);
            }
            else
                path = std::string("compatibility/") + sStageNames[stage];
            planFixedStage(scene, static_cast<Stage>(stage), path, defines, jobs);
        }
    }

    GpuScene::Vk::Stage GpuScene::Vk::depthStage(GpuScene& scene, Stage stage, VkSampleCountFlagBits samples)
    {
        std::vector<ComputeJob> jobs;
        const Stage twin = planDepth(scene, stage, samples, jobs);
        buildFixedJobs(scene, jobs);
        return twin;
    }

    GpuScene::Vk::Stage GpuScene::Vk::planDepth(
        GpuScene& scene, Stage stage, VkSampleCountFlagBits samples, std::vector<ComputeJob>& jobs)
    {
        if (samples == VK_SAMPLE_COUNT_1_BIT)
            return stage;
        Stage twin = StageSunSamples;
        if (stage == StageDownsample)
            twin = StageDownsampleSamples;
        else if (stage == StageAmbient)
            twin = StageAmbientSamples;
        else if (stage == StageLightBound)
            twin = StageLightBoundSamples;
        const std::uint64_t generation = scene.mShaderManager.getDefineGeneration();
        if (mBuildTried[twin] && mDepthGenerations[twin - StageDownsampleSamples] == generation)
        {
            if (!mRunnable[twin])
                Clockwork::CompileScope::require("depth compute");
            return twin;
        }
        // Gameplay keeps the installed twin; preparation rebuilds it.
        if (mRunnable[twin] && !Clockwork::CompileScope::allowed())
            return twin;
        Clockwork::CompileScope::require("depth compute");
        mDepthGenerations[twin - StageDownsampleSamples] = generation;
        Shader::ShaderManager::DefineMap defines{ { "reverseZ", "1" }, { "multisample", "1" } };
        std::string path;
        if (stage == StageLightBound)
        {
            path = sLightStageNames[stage - StageLightCluster];
            defines["lightCullWrite"] = "1";
            defines["workGroupSize"] = std::to_string(sClusterWorkGroup);
            defines["maxLightsPerCluster"] = std::to_string(sClusterLights);
        }
        else
            path = std::string("compatibility/") + sStageNames[stage];
        if (stage == StageAmbient)
            defines["lightingMethodClustered"] = "1";
        planFixedStage(scene, twin, path, defines, jobs);
        return twin;
    }

    void GpuScene::Vk::planFixedStage(GpuScene& scene, Stage stage, const std::string& path,
        const Shader::ShaderManager::DefineMap& defines, std::vector<ComputeJob>& jobs)
    {
        mBuildTried[stage] = true;
        std::optional<std::string> source = scene.mShaderManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE);
        if (source.has_value() && mRunnable[stage] && mComputeSources[stage] == *source)
            return;
        mRunnable[stage] = false;
        if (!source.has_value())
        {
            Log(Debug::Error) << "No source for " << path;
            return;
        }
        ComputeJob& job = jobs.emplace_back();
        job.mStage = stage;
        job.mPath = path;
        job.mSource = std::move(*source);
    }

    void GpuScene::Vk::buildFixedJobs(GpuScene& scene, std::vector<ComputeJob>& jobs)
    {
        std::atomic<std::size_t> next{ 0 };
        const auto work = [&] {
            for (std::size_t index = next++; index < jobs.size(); index = next++)
            {
                ComputeJob& job = jobs[index];
                job.mBuilt = createCompute(scene, job.mPath, job.mSource, job.mPath.c_str());
            }
        };
        std::exception_ptr error;
        {
            std::vector<std::future<void>> helpers;
            const std::size_t threads = std::min<std::size_t>(jobs.size(), Misc::getUsableThreadCount());
            for (std::size_t i = 1; i < threads; ++i)
                helpers.push_back(std::async(std::launch::async, work));
            try
            {
                work();
            }
            catch (...)
            {
                error = std::current_exception();
            }
            for (std::future<void>& helper : helpers)
            {
                try
                {
                    helper.get();
                }
                catch (...)
                {
                    if (error == nullptr)
                        error = std::current_exception();
                }
            }
        }
        for (ComputeJob& job : jobs)
        {
            if (!job.mBuilt.has_value())
                continue;
            ++mCompiles;
            if (*job.mBuilt == VK_NULL_HANDLE)
                continue;
            installStage(job.mStage, *job.mBuilt);
            mComputeSources[job.mStage] = std::move(job.mSource);
        }
        if (error != nullptr)
            std::rethrow_exception(error);
    }

    VkPipeline GpuScene::Vk::buildCompute(
        GpuScene& scene, const std::string& path, const Shader::ShaderManager::DefineMap& defines, const char* name)
    {
        Clockwork::CompileScope::require("compute pipeline");
        const std::optional<std::string> source
            = scene.mShaderManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE);
        if (!source.has_value())
        {
            Log(Debug::Error) << "No source for " << path;
            return VK_NULL_HANDLE;
        }
        return compileCompute(scene, path, *source, name);
    }

    VkPipeline GpuScene::Vk::compileCompute(
        GpuScene& scene, const std::string& path, const std::string& source, const char* name)
    {
        const std::optional<VkPipeline> built = createCompute(scene, path, source, name);
        if (built.has_value())
            ++mCompiles;
        return built.value_or(VK_NULL_HANDLE);
    }

    std::optional<VkPipeline> GpuScene::Vk::createCompute(
        GpuScene& scene, const std::string& path, const std::string& source, const char* name) const
    {
        Clockwork::CompileScope::require("compute pipeline");
        const Vulkan::Device& device = *mDevice.mDevice;
        const std::optional<std::vector<std::uint32_t>> code
            = scene.mShaderManager.compileSpirv(Shader::SpirvStage::Compute, mDevice.mTarget, source, path);
        if (!code.has_value())
        {
            Log(Debug::Error) << "No pipeline for " << path;
            return std::nullopt;
        }

        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = code->size() * sizeof(std::uint32_t);
        moduleInfo.pCode = code->data();
        VkShaderModule module = VK_NULL_HANDLE;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, name);
        Vulkan::check(vkCreateShaderModule(device.handle(), &moduleInfo, nullptr, &module), "vkCreateShaderModule");
        device.setName(Vulkan::objectHandle(module), VK_OBJECT_TYPE_SHADER_MODULE, name);

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkComputePipelineCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = mDevice.mLayouts->pipeline();
        VkPipeline pipeline = VK_NULL_HANDLE;
        const VkResult result = mDevice.mCache->create(pipelineInfo, pipeline);
        vkDestroyShaderModule(device.handle(), module, nullptr);
        if (result != VK_SUCCESS)
        {
            Log(Debug::Error) << "No pipeline for " << path;
            return VK_NULL_HANDLE;
        }
        device.setName(Vulkan::objectHandle(pipeline), VK_OBJECT_TYPE_PIPELINE, name);
        return pipeline;
    }

    void GpuScene::Vk::prepareImages()
    {
        // Nothing writes the placeholders after their first clear.
        if (!std::exchange(mPlaceholdersReady, true))
        {
            const VkCommandBuffer commands = mDevice.mRing->commands();
            const VkImageSubresourceRange colour{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            const VkImageSubresourceRange plane{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            const VkImageSubresourceRange layers{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, mLocalPlaceholder.mLayers };
            const std::array<std::pair<VkImage, VkImageSubresourceRange>, 6> images{ {
                { mAmbientWhite.mImage, colour },
                { mShadowMap.mImage, plane },
                { mLocalPlaceholder.mImage, layers },
                { mFogPlaceholder.mImage, colour },
                { mRipplePlaceholder.mImage, colour },
                { mWorldSoftPlaceholder.mImage, colour },
            } };
            std::array<VkImageMemoryBarrier2, images.size()> barriers;
            for (std::size_t index = 0; index < images.size(); ++index)
                barriers[index] = Vulkan::imageBarrier(images[index].first, images[index].second,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE,
                    VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            mDevice.mDevice->commands().barrier(commands, barriers);

            const VkClearColorValue value{};
            vkCmdClearColorImage(
                commands, mRipplePlaceholder.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &colour);
            vkCmdClearColorImage(
                commands, mWorldSoftPlaceholder.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &colour);

            VkClearColorValue lit{};
            for (float& channel : lit.float32)
                channel = 1.f;
            vkCmdClearColorImage(
                commands, mAmbientWhite.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &lit, 1, &colour);

            // A negative depth marks no volume.
            VkClearColorValue unfilled{};
            unfilled.float32[3] = -1.f;
            vkCmdClearColorImage(
                commands, mFogPlaceholder.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &unfilled, 1, &colour);

            VkClearDepthStencilValue far{};
            far.depth = 1.f;
            vkCmdClearDepthStencilImage(
                commands, mShadowMap.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &plane);
            vkCmdClearDepthStencilImage(
                commands, mLocalPlaceholder.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &layers);

            constexpr VkPipelineStageFlags2 readers
                = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            for (std::size_t index = 0; index < images.size(); ++index)
                barriers[index] = Vulkan::imageBarrier(images[index].first, images[index].second,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, readers,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            mDevice.mDevice->commands().barrier(commands, barriers);
        }
        // Bound before the frame decides whether it builds.
        if (std::exchange(mPyramidFresh, false))
            clearPyramid();
    }

    void GpuScene::Vk::clearPyramid()
    {
        if (std::exchange(mPyramidClear, true))
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 };
        constexpr VkPipelineStageFlags2 readers
            = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mDevice.mDevice->commands().barrier(commands,
            Vulkan::imageBarrier(mPyramid.mImage, range, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT));
        const VkClearColorValue value{};
        vkCmdClearColorImage(commands, mPyramid.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
        mDevice.mDevice->commands().barrier(commands,
            Vulkan::imageBarrier(mPyramid.mImage, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
    }

    void GpuScene::resizeDepthPyramid(const Vulkan::ImageHandle& depth, bool slots, bool reach, std::uint32_t divisor)
    {
        if (mVk == nullptr || depth.mWidth <= 1 || depth.mHeight <= 1)
            return;
        const Shader::ShaderManager::DefineMap defines = mShaderManager.getGlobalDefines();
        const auto contact = defines.find("sunContact");
        mVk->mSunContact = contact != defines.end() && contact->second == "1";
        const auto lamps = defines.find("pointContact");
        mVk->mPointContact = mVk->mSunContact && lamps != defines.end() && lamps->second == "1";
        // World shares never run finer than the pyramid.
        mVk->mSoftDivisor = std::max(divisor, 2u);
        mVk->resizePyramid(depth.mWidth / 2, depth.mHeight / 2);
        if (mVk->mWorldSoft.mImage != VK_NULL_HANDLE && !mVk->softFits(depth))
        {
            mVk->mDevice.mDevice->waitIdle();
            mVk->resizeWorldSoft(
                Settings::upgradeExtent(depth.mWidth, 2, divisor), Settings::upgradeExtent(depth.mHeight, 2, divisor));
            mVk->writeLevelSet();
        }
        // Before any dispatch binds the level set; kept once made.
        const bool wanted = Clockwork::slotSurfaceWanted(mVk->mDevice.mDevice->caps())
            && (slots || mVk->mSlotShares.mImage != VK_NULL_HANDLE);
        mVk->mSlotDivisor = divisor;
        const std::uint32_t width = wanted ? Settings::upgradeExtent(depth.mWidth, 1, divisor) : 0;
        const std::uint32_t height = wanted ? Settings::upgradeExtent(depth.mHeight, 1, divisor) : 0;
        // Without extended reach one texel stands in.
        const bool extra = wanted && reach;
        if (mVk->mSlotShares.mWidth != width || mVk->mSlotShares.mHeight != height
            || (wanted && (mVk->mSlotExtra.mWidth == width) != extra))
            mVk->resizeSlotShade(width, height, extra);
    }

    bool GpuScene::buildPyramid(const Vulkan::ImageHandle& depth)
    {
        Vk& vk = *mVk;
        if (!isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        const Vk::Stage stage = vk.depthStage(*this, Vk::StageDownsample, depth.mSamples);
        if (!vk.mRunnable[stage])
            return false;
        if (depth.mWidth <= 1 || depth.mHeight <= 1 || vk.mPyramid.mWidth != depth.mWidth / 2
            || vk.mPyramid.mHeight != depth.mHeight / 2)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        vk.mPyramidClear = false;
        vk.mPyramidFresh = false;
        const std::array open{
            openDepth(depth),
            makeImageBarrier(vk.mPyramid.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, open);

        vk.mDevice.mRing->beginTimestamp("gpu.hiz");
        vk.bindDepth(depth);
        std::uint32_t width = vk.mPyramid.mWidth;
        std::uint32_t height = vk.mPyramid.mHeight;
        for (std::uint32_t level = 0; level < vk.mPyramid.mLevels; level += Vulkan::Bindings::sHizStep)
        {
            const std::uint32_t count = std::min(Vulkan::Bindings::sHizStep, vk.mPyramid.mLevels - level);
            DownsampleParams params{};
            params.mFirstLevel = static_cast<std::int32_t>(level);
            params.mLevelCount = static_cast<std::int32_t>(count);
            params.mSourceSamples = static_cast<std::int32_t>(depth.mSamples);
            vk.dispatch(stage, &params, sizeof(params), (width + 15) / 16, (height + 15) / 16);
            if (level + count < vk.mPyramid.mLevels)
                bufferBarrier(vk.mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            for (std::uint32_t step = 0; step < count; ++step)
            {
                width = std::max(width / 2, 1u);
                height = std::max(height / 2, 1u);
            }
        }
        vk.mDevice.mRing->endTimestamp();

        if (mWantPyramid.exchange(false, std::memory_order_relaxed))
            vk.copyPyramid();

        const std::array close{
            closeDepth(depth),
            makeImageBarrier(vk.mPyramid.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, close);
        return true;
    }

    void GpuScene::measureSun(const Vulkan::ImageHandle& depth, const std::array<osg::Vec4f, 3>& clip,
        const std::array<std::uint32_t, 8>& mask)
    {
        Vk& vk = *mVk;
        Vk::Arena& counts = vk.mSunCounts[vk.mSlotIndex];
        if (!isEnabled() || !mSupported.load(std::memory_order_relaxed) || counts.mAddress == 0)
            return;
        const Vk::Stage stage = vk.depthStage(*this, Vk::StageSun, depth.mSamples);
        if (!vk.mRunnable[stage])
            return;

        SunParams params{};
        for (int axis = 0; axis < 4; ++axis)
        {
            params.mCentre[axis] = clip[0][axis];
            params.mRight[axis] = clip[1][axis];
            params.mUp[axis] = clip[2][axis];
        }
        std::copy(mask.begin(), mask.end(), params.mMask);
        params.mCounts = counts.mAddress;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        vk.mDevice.mDevice->commands().barrier(commands, openDepth(depth));

        vk.mDevice.mRing->beginTimestamp("gpu.sun");
        vk.bindDepth(depth);
        vk.mSunMeasured[vk.mSlotIndex] = vk.dispatch(stage, &params, sizeof(params), 1, 1);
        vk.mDevice.mRing->endTimestamp();

        vk.mDevice.mDevice->commands().barrier(commands, closeDepth(depth));
    }

    void GpuScene::prepareCompute(std::uint32_t samples)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        if (Settings::vulkanShading().mIndirectLight > 0.f)
        {
            const bool voxels = vk.mDevice.mDevice->caps().mDiscrete && vk.mVoxelLight.mCapacity < sVoxelBytes;
            const bool bounce = vk.mPyramid.mImage != VK_NULL_HANDLE && (vk.mBounce.mImage == VK_NULL_HANDLE || voxels);
            if (voxels || bounce)
            {
                vk.mDevice.mDevice->waitIdle();
                if (voxels
                    && (!vk.grow(vk.mVoxelOccupancy, sOccupancyBytes, 0, false)
                        || !vk.grow(vk.mVoxelLight, sVoxelLevels * sVoxelBytes, 0, false)
                        || !vk.grow(vk.mGiAlbedo, sAlbedoBytes, 0, false)))
                    throw Clockwork::PreparationError{};
                vk.mAlbedoFresh = vk.mAlbedoFresh || voxels;
                if (bounce)
                {
                    vk.resizeBounce(vk.mPyramid.mWidth, vk.mPyramid.mHeight);
                    vk.writeLevelSet();
                }
            }
        }
        const std::uint64_t generation = mShaderManager.getDefineGeneration();
        if (vk.mFixedGeneration != generation)
            vk.buildFixed(*this);
        for (std::size_t stage = 0; stage < Vk::StageDownsampleSamples; ++stage)
            if (vk.mBuildTried[stage] && !vk.mRunnable[stage])
                throw Clockwork::PreparationError{};
        const auto count = static_cast<VkSampleCountFlagBits>(samples);
        for (const Vk::Stage stage : { Vk::StageDownsample, Vk::StageAmbient, Vk::StageSun, Vk::StageLightBound })
            if (!vk.mRunnable[vk.depthStage(*this, stage, count)])
                throw Clockwork::PreparationError{};
        // Loading frames keep presenting while a helper compiles.
        const bool async = vk.mComputeAsync.load(std::memory_order_relaxed);
        if (!vk.finishCompute(!async))
            return;
        if (async)
        {
            vk.planCompute(*this, count);
            if (!vk.mComputeJobs.empty())
            {
                vk.mComputeBusy.store(true, std::memory_order_release);
                vk.mComputeBuilt = std::async(std::launch::async, [&vk, this] {
                    for (Vk::ComputeJob& job : vk.mComputeJobs)
                        if (!job.mSource.empty())
                            job.mBuilt = vk.createCompute(*this, job.mPath, job.mSource, job.mName);
                });
                return;
            }
        }
        if (vk.mFogLightWanted && vk.mFogFillGeneration != generation)
            vk.rebuildFogFill(*this);
        if (vk.layersPossible() && vk.mLayerLightGeneration != generation)
            vk.rebuildLayerLight(*this);
        if (Settings::vulkanShading().mIndirectLight > 0.f
            && (vk.mBounceGeneration != generation || vk.mBounceSamples != count))
            vk.rebuildBounce(*this, count);
        if (Settings::vulkanShading().mLocalWorldShadows
            && (vk.mWorldSoftGeneration != generation || vk.mWorldSoftSamples != count))
            vk.rebuildWorldSoft(*this, count);
        const bool slots = Clockwork::slotSurfaceWanted(vk.mDevice.mDevice->caps());
        if (slots && (vk.mSlotShadeGeneration != generation || vk.mSlotShadeSamples != count))
            vk.rebuildSlotShade(*this, count);
        if ((slots && !vk.mRunnable[Vk::StageSlotShade])
            || (vk.mFogLightWanted && !vk.mRunnable[Vk::StageFogFillLights])
            || (Settings::vulkanShading().mIndirectLight > 0.f
                && (std::ranges::any_of(Vk::sBounceStages, [&](Vk::Stage stage) { return !vk.mRunnable[stage]; })
                    || !vk.mRunnable[Vk::StageVoxelInject]))
            || (Settings::vulkanShading().mLocalWorldShadows && !vk.mRunnable[Vk::StageWorldSoft])
            || !vk.buildReasons(*this))
            throw Clockwork::PreparationError{};
    }

    void GpuScene::Vk::rebuildFogFill(GpuScene& scene)
    {
        Clockwork::CompileScope::require("fog compute");
        mRunnable[StageFogFillLights] = false;
        mFogFillGeneration = scene.mShaderManager.getDefineGeneration();
        const VkPipeline built = buildCompute(scene, sFogFillPath, fogFillDefines(), sFogFillPath);
        if (built == VK_NULL_HANDLE)
            throw Clockwork::PreparationError{};
        installStage(StageFogFillLights, built);
    }

    void GpuScene::Vk::rebuildLayerLight(GpuScene& scene)
    {
        mLayerLightGeneration = scene.mShaderManager.getDefineGeneration();
        const Shader::ShaderManager::DefineMap defines{ { "reverseZ", "1" } };
        std::optional<std::string> source
            = scene.mShaderManager.getUnifiedSource(sLayerLightPath, defines, osg::Shader::COMPUTE);
        // Most define changes leave this source alone.
        if (source.has_value() && mRunnable[StageLayerLight] && mComputeSources[StageLayerLight] == *source)
            return;
        const VkPipeline built = buildCompute(scene, sLayerLightPath, defines, sLayerLightPath);
        if (built == VK_NULL_HANDLE)
            return;
        installStage(StageLayerLight, built);
        mComputeSources[StageLayerLight] = std::move(source).value_or(std::string{});
    }

    void GpuScene::Vk::installStage(Stage stage, VkPipeline built)
    {
        if (mPipelines[stage] != VK_NULL_HANDLE)
        {
            const VkDevice device = mDevice.mDevice->handle();
            const VkPipeline old = mPipelines[stage];
            mDevice.mRing->retire([device, old] { vkDestroyPipeline(device, old, nullptr); }, pending());
        }
        else
            ++mPipelineCount;
        mPipelines[stage] = built;
        mRunnable[stage] = true;
    }

    void GpuScene::Vk::rebuildWorldSoft(GpuScene& scene, VkSampleCountFlagBits samples)
    {
        Clockwork::CompileScope::require("world shadow compute");
        mRunnable[StageWorldSoft] = false;
        mWorldSoftGeneration = scene.mShaderManager.getDefineGeneration();
        mWorldSoftSamples = samples;
        const VkPipeline built = buildCompute(scene, sWorldSoftPath, worldSoftDefines(samples), sWorldSoftPath);
        if (built == VK_NULL_HANDLE)
            throw Clockwork::PreparationError{};
        installStage(StageWorldSoft, built);
    }

    bool GpuScene::Vk::rebuildSlotShade(GpuScene& scene, VkSampleCountFlagBits samples)
    {
        Clockwork::CompileScope::require("slot shadow compute");
        mRunnable[StageSlotShade] = false;
        mSlotShadeGeneration = scene.mShaderManager.getDefineGeneration();
        mSlotShadeSamples = samples;
        const VkPipeline built = buildCompute(scene, sSlotShadePath, slotShadeDefines(samples), sSlotShadePath);
        if (built == VK_NULL_HANDLE)
            throw Clockwork::PreparationError{};
        installStage(StageSlotShade, built);
        return true;
    }

    void GpuScene::Vk::rebuildBounce(GpuScene& scene, VkSampleCountFlagBits samples)
    {
        Clockwork::CompileScope::require("bounce compute");
        for (const Stage stage : sBounceStages)
            mRunnable[stage] = false;
        mRunnable[StageVoxelInject] = false;
        mBounceGeneration = scene.mShaderManager.getDefineGeneration();
        mBounceSamples = samples;
        // Discrete GPUs with bounce on allocate the grid.
        const bool cubes = mVoxelLight.mCapacity >= sVoxelBytes;
        for (std::size_t pass = 0; pass <= sBounceStages.size(); ++pass)
        {
            const bool inject = pass == sBounceStages.size();
            const char* const name = inject ? sVoxelInjectPath : sBouncePath;
            const VkPipeline built
                = buildCompute(scene, name, bounceDefines(samples, cubes, inject ? 0 : static_cast<int>(pass)), name);
            if (built == VK_NULL_HANDLE)
                throw Clockwork::PreparationError{};
            installStage(inject ? StageVoxelInject : sBounceStages[pass], built);
        }
    }

    void GpuScene::Vk::planCompute(GpuScene& scene, VkSampleCountFlagBits samples)
    {
        const std::uint64_t generation = scene.mShaderManager.getDefineGeneration();
        const auto plan
            = [&](Stage stage, const char* path, const Shader::ShaderManager::DefineMap& defines, const char* name) {
                  if (stage != StageCount)
                      mRunnable[stage] = false;
                  ComputeJob& job = mComputeJobs.emplace_back();
                  job.mStage = stage;
                  job.mPath = path;
                  job.mName = name;
                  job.mSource = scene.mShaderManager.getUnifiedSource(path, defines, osg::Shader::COMPUTE).value_or("");
                  if (job.mSource.empty())
                      Log(Debug::Error) << "No source for " << path;
              };
        // The same conditions as the record thread's builds.
        if (mFogLightWanted && mFogFillGeneration != generation)
        {
            mFogFillGeneration = generation;
            plan(StageFogFillLights, sFogFillPath, fogFillDefines(), sFogFillPath);
        }
        if (layersPossible() && mLayerLightGeneration != generation)
        {
            mLayerLightGeneration = generation;
            plan(StageLayerLight, sLayerLightPath, { { "reverseZ", "1" } }, sLayerLightPath);
        }
        if (Settings::vulkanShading().mIndirectLight > 0.f
            && (mBounceGeneration != generation || mBounceSamples != samples))
        {
            mBounceGeneration = generation;
            mBounceSamples = samples;
            const bool cubes = mVoxelLight.mCapacity >= sVoxelBytes;
            for (std::size_t pass = 0; pass < sBounceStages.size(); ++pass)
                plan(sBounceStages[pass], sBouncePath, bounceDefines(samples, cubes, static_cast<int>(pass)),
                    sBouncePath);
            plan(StageVoxelInject, sVoxelInjectPath, bounceDefines(samples, cubes, 0), sVoxelInjectPath);
        }
        if (Settings::vulkanShading().mLocalWorldShadows
            && (mWorldSoftGeneration != generation || mWorldSoftSamples != samples))
        {
            mWorldSoftGeneration = generation;
            mWorldSoftSamples = samples;
            plan(StageWorldSoft, sWorldSoftPath, worldSoftDefines(samples), sWorldSoftPath);
        }
        if (Clockwork::slotSurfaceWanted(mDevice.mDevice->caps())
            && (mSlotShadeGeneration != generation || mSlotShadeSamples != samples))
        {
            mSlotShadeGeneration = generation;
            mSlotShadeSamples = samples;
            plan(StageSlotShade, sSlotShadePath, slotShadeDefines(samples), sSlotShadePath);
        }
        if (mReasonPipeline == VK_NULL_HANDLE && !mReasonFailed)
            plan(StageCount, sCullPath, { { "reverseZ", "1" }, { "cullReason", "1" } }, "gpu cull reasons");
    }

    bool GpuScene::Vk::finishCompute(bool wait)
    {
        if (!mComputeBuilt.valid())
            return true;
        if (!wait && mComputeBuilt.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
        mComputeBuilt.wait();
        const std::vector<ComputeJob> jobs = std::exchange(mComputeJobs, {});
        const VkDevice device = mDevice.mDevice->handle();
        try
        {
            mComputeBuilt.get();
        }
        catch (...)
        {
            for (const ComputeJob& job : jobs)
                if (job.mBuilt.value_or(VK_NULL_HANDLE) != VK_NULL_HANDLE)
                    vkDestroyPipeline(device, *job.mBuilt, nullptr);
            mComputeBusy.store(false, std::memory_order_release);
            throw;
        }
        for (const ComputeJob& job : jobs)
        {
            const VkPipeline built = job.mBuilt.value_or(VK_NULL_HANDLE);
            if (job.mBuilt.has_value())
                ++mCompiles;
            // A newer record-thread build wins; the helper's is unused.
            const bool taken
                = job.mStage == StageCount ? mReasonPipeline != VK_NULL_HANDLE || mReasonFailed : mRunnable[job.mStage];
            if (taken)
            {
                if (built != VK_NULL_HANDLE)
                    vkDestroyPipeline(device, built, nullptr);
            }
            else if (job.mStage == StageCount)
            {
                mReasonPipeline = built;
                mReasonFailed = built == VK_NULL_HANDLE;
            }
            else if (built != VK_NULL_HANDLE)
                installStage(job.mStage, built);
        }
        mComputeBusy.store(false, std::memory_order_release);
        return true;
    }

    void GpuScene::asyncCompute(bool enabled)
    {
        if (mVk != nullptr)
            mVk->mComputeAsync.store(enabled, std::memory_order_relaxed);
    }

    bool GpuScene::compilingCompute() const
    {
        return mVk != nullptr && mVk->mComputeBusy.load(std::memory_order_acquire);
    }

    void GpuScene::Vk::readFogTally(GpuScene& scene)
    {
        // The ring's slot fence covers the fill.
        const std::optional<unsigned int> frame = std::exchange(mFogTallied[mSlotIndex], std::nullopt);
        if (!frame.has_value())
            return;
        const auto* const words = static_cast<const std::uint32_t*>(mFogTally[mSlotIndex].mMapped);
        std::uint64_t capped = 0;
        for (std::uint32_t word = 0; word < sFogTallyWords; ++word)
            capped += words[word];
        scene.mStats->setAttribute(*frame, "fog_light_capped", static_cast<double>(capped));
    }

    void GpuScene::Vk::readSun(GpuScene& scene)
    {
        // The ring's slot fence covers the dispatch.
        float ratio = 0.f;
        if (std::exchange(mSunMeasured[mSlotIndex], false))
        {
            const auto* counts = static_cast<const std::uint32_t*>(mSunCounts[mSlotIndex].mMapped);
            if (counts[1] != 0)
                ratio = static_cast<float>(counts[0]) / static_cast<float>(counts[1]);
        }
        scene.mSunVisibility.store(ratio, std::memory_order_relaxed);
    }

    bool GpuScene::buildAmbient(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection, const osg::Vec4f& sun)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        vk.mAmbientReady = false;
        if (!vk.mAmbientWanted || vk.mAmbientStrength <= 0.f || !isEnabled()
            || !mSupported.load(std::memory_order_relaxed))
            return false;
        const Vk::Stage stage = vk.depthStage(*this, Vk::StageAmbient, depth.mSamples);
        if (!vk.mRunnable[stage] || !vk.mRunnable[Vk::StageAmbientBlur])
            return false;
        if (depth.mWidth <= 1 || depth.mHeight <= 1 || vk.mAmbient.mWidth != depth.mWidth / 2
            || vk.mAmbient.mHeight != depth.mHeight / 2)
            return false;
        // Lamp rays read the frame's lights.
        if (vk.mPointContact && vk.mComputeSet == VK_NULL_HANDLE)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const std::array open{
            openDepth(depth),
            makeImageBarrier(vk.mAmbient.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mAmbientBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, open);
        AmbientParams params{};

        packInverse(params.mInverseProjection, projection);
        params.mShape[0] = static_cast<float>(vk.mAmbient.mWidth);
        params.mShape[1] = static_cast<float>(vk.mAmbient.mHeight);
        params.mShape[2] = static_cast<float>(depth.mWidth);
        params.mShape[3] = static_cast<float>(depth.mHeight);
        occlusionTuning(params.mTuning, vk.mAmbientStrength);
        params.mScale[0] = occlusionScale(vk.mAmbient.mWidth, projection);
        for (int axis = 0; axis < 4; ++axis)
            params.mToSun[axis] = sun[axis];

        const std::uint32_t groupsX = (vk.mAmbient.mWidth + sAmbientGroup - 1) / sAmbientGroup;
        const std::uint32_t groupsY = (vk.mAmbient.mHeight + sAmbientGroup - 1) / sAmbientGroup;
        vk.mDevice.mRing->beginTimestamp("gpu.ambient");
        if (vk.mPointContact)
            vk.bindLights(depth);
        else
            vk.bindDepth(depth);
        vk.dispatch(stage, &params, sizeof(params), groupsX, groupsY);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();

        AmbientBlurParams blur{};
        blur.mSize[0] = params.mShape[0];
        blur.mSize[1] = params.mShape[1];
        vk.mDevice.mRing->beginTimestamp("gpu.ambient.blur");
        vk.dispatch(Vk::StageAmbientBlur, &blur, sizeof(blur), groupsX, groupsY);
        vk.mDevice.mRing->endTimestamp();

        const std::array close{
            closeDepth(depth),
            makeImageBarrier(vk.mAmbientBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, close);
        vk.mAmbientReady = true;
        return true;
    }

    void GpuScene::prepareWorldBounds(const Vulkan::ImageHandle& depth)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        vk.mWorldBoundsFrame = 0;
        vk.mWorldBoundsReady = false;
        const bool wanted = vk.mFogLightWanted && vk.mWorldWanted && vk.mDevice.mDevice->caps().mStorageExtended;
        const VkImage source = wanted ? depth.mImage : VK_NULL_HANDLE;
        if (source == vk.mWorldBoundsSource
            && (vk.mWorldBounds.mImage == VK_NULL_HANDLE
                || (vk.mWorldBounds.mWidth == (depth.mWidth + 15) / 16
                    && vk.mWorldBounds.mHeight == (depth.mHeight + 15) / 16
                    && vk.mWorldBounds.mLayers == depth.mLayers)))
            return;
        const Vulkan::Device& device = *vk.mDevice.mDevice;
        if (vk.mWorldBounds.mImage != VK_NULL_HANDLE)
            device.waitIdle();
        Vulkan::resetTarget(device, vk.mWorldBounds);
        vk.mWorldBoundsSource = source;
        vk.mWorldBoundsFresh = true;
        vk.mSetStale = true;
        if (source == VK_NULL_HANDLE)
            return;
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(device.physical(), VK_FORMAT_R32G32_SFLOAT, &properties);
        constexpr VkFormatFeatureFlags required
            = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((properties.optimalTilingFeatures & required) != required)
            return;
        Vulkan::TargetOptions options;
        options.mWidth = (depth.mWidth + 15) / 16;
        options.mHeight = (depth.mHeight + 15) / 16;
        options.mLayers = depth.mLayers;
        options.mFormat = VK_FORMAT_R32G32_SFLOAT;
        options.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        vk.mWorldBounds = Vulkan::createTarget(device, options, "world depth bounds");
        if (options.mLayers == 1)
        {
            const VkImageView view = Vulkan::createView(device, vk.mWorldBounds.mImage, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                options.mFormat, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
            vkDestroyImageView(device.handle(), vk.mWorldBounds.mView, nullptr);
            vk.mWorldBounds.mView = view;
            vk.mWorldBounds.mSampleView = view;
        }
        VkImageMemoryBarrier2 ready = makeImageBarrier(vk.mWorldBounds.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE,
            VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        ready.subresourceRange.layerCount = options.mLayers;
        device.commands().barrier(vk.mDevice.mRing->commands(), ready);
        vk.writeLevelSet();
    }

    void GpuScene::buildWorldBounds(std::span<const Clockwork::WorldFaceWrite> writes)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        vk.mWorldBoundsFrame = 0;
        vk.mWorldBoundsReady = false;
        const Vulkan::ImageHandle& bounds = vk.mWorldBounds;
        if (bounds.mImage == VK_NULL_HANDLE || !vk.mRunnable[Vk::StageWorldBounds] || vk.mComputeSet == VK_NULL_HANDLE
            || vk.mLevelSet == VK_NULL_HANDLE || writes.size() < bounds.mLayers)
        {
            vk.mWorldBoundsFresh = true;
            return;
        }
        const auto changed = [&](std::uint32_t layer) {
            return vk.mWorldBoundsFresh || (writes[layer].mWritten && writes[layer].mFrame == mDispatchFrame);
        };
        bool dirty = vk.mWorldBoundsFresh;
        for (std::uint32_t layer = 0; layer < bounds.mLayers && !dirty; ++layer)
            dirty = changed(layer);
        if (dirty)
        {
            const VkCommandBuffer commands = vk.mDevice.mRing->commands();
            vk.mDevice.mRing->beginTimestamp("gpu.fog.bounds");
            VkImageMemoryBarrier2 open = makeImageBarrier(bounds.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            open.subresourceRange.layerCount = bounds.mLayers;
            vk.mDevice.mDevice->commands().barrier(commands, open);
            bindComputeSets(commands, vk.mDevice.mLayouts->pipeline(), vk.mComputeSet, vk.mLevelSet);
            for (std::uint32_t layer = 0; layer < bounds.mLayers; ++layer)
                if (changed(layer))
                {
                    const WorldBoundsParams params{ layer };
                    vk.dispatch(Vk::StageWorldBounds, &params, sizeof(params), bounds.mWidth, bounds.mHeight);
                }
            VkImageMemoryBarrier2 close = makeImageBarrier(bounds.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            close.subresourceRange.layerCount = bounds.mLayers;
            vk.mDevice.mDevice->commands().barrier(commands, close);
            vk.mDevice.mRing->endTimestamp();
        }
        vk.mWorldBoundsFresh = false;
        vk.mWorldBoundsReady = true;
        vk.mWorldBoundsFrame = mDispatchFrame;
    }

    void GpuScene::buildWorldRooms(
        std::span<const Clockwork::WorldRoomJob> drawn, std::span<const Clockwork::WorldRoomJob> all, float tangent)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        const std::span<const Clockwork::WorldRoomJob> jobs = vk.mWorldRoomsFresh ? all : drawn;
        if (jobs.empty())
            return;
        if (!vk.mRunnable[Vk::StageWorldRoom] || vk.mWorldRoom.mImage == VK_NULL_HANDLE
            || vk.mComputeSet == VK_NULL_HANDLE || vk.mLevelSet == VK_NULL_HANDLE)
            return;
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        std::array<VkImageMemoryBarrier2, 2> open{};
        std::array<VkImageMemoryBarrier2, 2> close{};
        for (std::size_t index = 0; index < open.size(); ++index)
        {
            const Vulkan::ImageHandle& room = index == 0 ? vk.mWorldRoom : vk.mWorldFineRoom;
            open[index] = makeImageBarrier(room.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            open[index].subresourceRange.layerCount = room.mLayers;
            close[index] = makeImageBarrier(room.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            close[index].subresourceRange.layerCount = room.mLayers;
        }
        vk.mDevice.mDevice->commands().barrier(commands, open);
        bindComputeSets(commands, vk.mDevice.mLayouts->pipeline(), vk.mComputeSet, vk.mLevelSet);
        vk.mDevice.mRing->beginTimestamp("gpu.worldroom");
        constexpr std::uint32_t groups = (sWorldRoomSize + sWorldRoomGroup - 1) / sWorldRoomGroup;
        for (const Clockwork::WorldRoomJob& job : jobs)
        {
            WorldRoomParams params{};
            params.mDepth[0] = job.mDepthScale;
            params.mDepth[1] = job.mDepthBias;
            params.mDepth[2] = tangent;
            params.mCube[0] = job.mLayer;
            params.mCube[1] = job.mOpen;
            params.mCube[2] = job.mFine ? 1u : 0u;
            params.mCube[3] = sWorldRoomSize;
            vk.dispatch(
                Vk::StageWorldRoom, &params, sizeof(params), groups, groups, SceneUtil::WorldShadowManager::sFaces);
        }
        vk.mDevice.mRing->endTimestamp();
        vk.mDevice.mDevice->commands().barrier(commands, close);
        vk.mWorldRoomsFresh = false;
    }

    VkDescriptorImageInfo GpuScene::bounceView(bool ready) const
    {
        return { mVk->mPyramidSampler, ready ? mVk->mBounce.mView : mVk->mWorldSoftPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }

    bool GpuScene::buildBounce(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection,
        const std::optional<osg::Vec4f>& toSun, std::uint32_t receiver)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        if (vk.mBounce.mImage == VK_NULL_HANDLE || vk.mComputeSet == VK_NULL_HANDLE || vk.mLevelSet == VK_NULL_HANDLE
            || !isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        if (depth.mWidth <= 3 || depth.mHeight <= 3 || vk.mBounce.mWidth != depth.mWidth / 4
            || vk.mBounce.mHeight / 2 != depth.mHeight / 4)
            return false;
        // The lights and cubes follow the shader defines.
        if (rebuildsStage(
                vk.mBounceGeneration, mShaderManager.getDefineGeneration(), vk.mBounceSamples != depth.mSamples))
            vk.rebuildBounce(*this, depth.mSamples);
        if (std::ranges::any_of(Vk::sBounceStages, [&](Vk::Stage stage) { return !vk.mRunnable[stage]; })
            || vk.mBounceSamples != depth.mSamples)
            return false;
        // The voxel trace needs its point table.
        if (vk.mBounceRays.mImage != VK_NULL_HANDLE && vk.mPointSlots == 0)
            return false;
        // The occlusion runs in its own group rows.
        const bool ambient = toSun.has_value() && vk.mAmbientWanted && vk.mAmbientStrength > 0.f
            && vk.mAmbient.mWidth == depth.mWidth / 2 && vk.mAmbient.mHeight == depth.mHeight / 2;
        if (toSun.has_value())
            vk.mAmbientReady = false;
        // The pipeline binds the occlusion images, run or not.
        const std::size_t images = vk.mAmbient.mImage != VK_NULL_HANDLE ? 2 : 0;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const std::array open{
            openDepth(depth),
            makeImageBarrier(vk.mBounce.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                receiver != 0 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mAmbient.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                receiver != 0 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mAmbientBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                receiver != 0 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(
            commands, std::span<const VkImageMemoryBarrier2>(open).first(2 + images));
        BounceParams params{};

        packInverse(params.mInverseProjection, projection);
        params.mShape[0] = static_cast<float>(vk.mBounce.mWidth);
        params.mShape[1] = static_cast<float>(vk.mBounce.mHeight / 2);
        params.mShape[2] = static_cast<float>(depth.mWidth);
        params.mShape[3] = static_cast<float>(depth.mHeight);

        bindComputeSets(commands, vk.mDevice.mLayouts->pipeline(), vk.mComputeSet, vk.mLevelSet);
        // The depth and the main view's cluster block.
        const VkDescriptorImageInfo source{ vk.mPyramidSampler, depth.mSampleView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorBufferInfo cluster{ vk.mUniform.mBuffer, vk.uniformBase(0) + Vk::sClusterOffset,
            Vk::sBlockBytes };
        // The sun block and the GI sun map's raw depth.
        const VkDescriptorBufferInfo sunBlock{ vk.mUniform.mBuffer, vk.uniformBase(0) + Vk::sSunOffset,
            Vk::sWideBlockBytes };
        const bool sunDrawn = vk.mGiSun != VK_NULL_HANDLE;
        const VkDescriptorImageInfo sunDepth{ vk.mPyramidSampler, sunDrawn ? vk.mGiSun : vk.mShadowMap.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const bool gliding = sunDrawn && vk.mGiOld != VK_NULL_HANDLE;
        const VkDescriptorImageInfo oldDepth{ vk.mPyramidSampler, gliding ? vk.mGiOld : sunDepth.imageView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &source),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockCluster, &cluster, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockSun, &sunBlock, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sFirstShadowMap, &sunDepth),
            Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sFirstShadowMap + 1, &oldDepth) };
        vk.bindPassWrites(writes);
        // Exteriors with a whole GI sun map trace sun rays.
        const bool sunRays = vk.mSunBounce && sunDrawn;
        params.mFarFilled = (sunRays ? 1u : 0u) | (receiver << 1)
            | (vk.mGlowFrame == mDispatchFrame && !vk.mEmitters.empty() ? 0x80000000u : 0u);

        const std::uint32_t groupWidth = vk.mVoxelLight.mCapacity >= sVoxelBytes ? 16 : sAmbientGroup;
        const auto box = receiver != 0
            ? vk.mReceivers[receiver - 1].mBox
            : std::array<std::uint32_t, 4>{ 0, 0, vk.mBounce.mWidth, vk.mBounce.mHeight / 2 };
        const std::uint32_t groupsX = (box[2] + groupWidth - 1) / groupWidth;
        const std::uint32_t groupsY = (box[3] + sAmbientGroup - 1) / sAmbientGroup;
        std::uint32_t ambientRows = 0;
        if (ambient)
        {
            occlusionTuning(params.mAmbientTuning, vk.mAmbientStrength);
            params.mAmbientScale = occlusionScale(vk.mAmbient.mWidth, projection);
            for (int axis = 0; axis < 4; ++axis)
                params.mToSun[axis] = (*toSun)[axis];
            const std::uint32_t tiles = ((vk.mAmbient.mWidth + groupWidth - 1) / groupWidth)
                * ((vk.mAmbient.mHeight + sAmbientGroup - 1) / sAmbientGroup);
            ambientRows = (tiles + groupsX - 1) / groupsX;
        }
        params.mAmbientFrom = groupsY;
        if (receiver == 0)
            vk.mDevice.mRing->beginTimestamp("gpu.bounce");
        if (receiver == 0 && vk.mVoxelLight.mCapacity >= sVoxelBytes)
        {
            // The cubes' surfaces, voxelised afresh after the last gather.
            vk.mDevice.mRing->beginTimestamp("gpu.bounce.voxels");
            vk.barrier();
            vk.emptyAlbedo();
            // Casters' colour cells reach the samples.
            bufferBarrier(vk.mDevice.mDevice->commands(), commands,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            if (sunRays)
            {
                ++vk.mSunRayFrames;
                // The map's depth writes reach compute.
                bufferBarrier(vk.mDevice.mDevice->commands(), commands,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                        | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            vk.zero(vk.mVoxelOccupancy, 0, vk.mVoxelOccupancy.mCapacity);
            // Glowing patches of this frame, then particle systems.
            vk.mGlowInjected = 0;
            Vk::Arena& glow = vk.mGlowRegions[vk.mSlotIndex];
            const bool fresh = vk.mGlowFrame == mDispatchFrame;
            const std::size_t glowBytes = fresh ? vk.mGlow.size() * sizeof(Vk::GlowRecord) : 0;
            std::size_t taskBytes = fresh ? vk.mEmitters.size() * sizeof(Vk::EmitterTask) : 0;
            if (taskBytes != 0
                && !vk.grow(vk.mGlowPoints, sPointHead + sPointRecords * sizeof(Vk::GlowRecord), 0, false))
                taskBytes = 0;
            // The replaced map's space follows the tasks.
            const std::size_t glideBytes = gliding && sunRays ? sizeof(GlideParams) : 0;
            VkDeviceAddress glideAddress = 0;
            SunRayParams points;
            if (glowBytes + taskBytes + glideBytes != 0 && vk.grow(glow, glowBytes + taskBytes + glideBytes, 0, false))
            {
                auto* const mapped = static_cast<std::byte*>(glow.mMapped);
                if (glowBytes != 0)
                    std::memcpy(mapped, vk.mGlow.data(), glowBytes);
                if (taskBytes != 0)
                    std::memcpy(mapped + glowBytes, vk.mEmitters.data(), taskBytes);
                if (glideBytes != 0)
                {
                    GlideParams glide;
                    std::copy_n(vk.mGiOldSpace.ptr(), 16, glide.mSpace);
                    std::copy_n(vk.mGiOldToSun.ptr(), 3, glide.mToward);
                    glide.mToward[3] = vk.mGiShare;
                    glide.mEye[0] = vk.mGiOldEyeRays.x();
                    glide.mEye[1] = vk.mGiOldEyeRays.y();
                    std::memcpy(mapped + glowBytes + taskBytes, &glide, sizeof(glide));
                    glideAddress = glow.mAddress + glowBytes + taskBytes;
                }
                vk.mGlowInjected = static_cast<std::uint32_t>(glowBytes / sizeof(Vk::GlowRecord));
                points.mTasks = static_cast<std::uint32_t>(taskBytes / sizeof(Vk::EmitterTask));
            }
            if (points.mTasks != 0)
            {
                // Bright particles become points, counted on the GPU.
                vk.mDevice.mRing->retire([held = std::move(vk.mEmitterStorage)] {}, vk.pending());
                points.mSunRays = sPointGather;
                points.mLevels = sunRays ? sVoxelLevels : 1;
                points.mTaskList = glow.mAddress + glowBytes;
                points.mPoints = vk.mGlowPoints.mAddress;
                vk.zero(vk.mGlowPoints, 0, sPointHead);
                vk.barrier();
                vk.dispatch(Vk::StageVoxelInject, &points, sizeof(points), vk.mEmitterGroups, 1);
                vk.barrier();
            }
            // Lights without a cube leave; the first pass empties voxels.
            for (const std::uint32_t clearing : { 1u, 0u })
            {
                const std::array<std::uint32_t, 2> cubes{ clearing, 0u };
                vk.dispatch(Vk::StageVoxelInject, cubes.data(), sizeof(cubes), vk.mLightSpan, sVoxelInjectGroups);
                // The near level's rays, then the far level's.
                for (std::uint32_t level = 1; sunRays && level <= sVoxelLevels; ++level)
                {
                    SunRayParams sun;
                    sun.mClearing = clearing;
                    sun.mSunRays = level;
                    std::copy_n(vk.mGiSpace.ptr(), 16, sun.mSpace);
                    std::copy_n(vk.mGiToSun.ptr(), 3, sun.mToward);
                    sun.mAlbedoHalf = vk.mGiAlbedoHalf;
                    sun.mEyeX = vk.mGiEyeRays.x();
                    sun.mEyeY = vk.mGiEyeRays.y();
                    // A task count marks the glide.
                    sun.mTasks = glideAddress != 0 ? 1 : 0;
                    sun.mPoints = glideAddress;
                    vk.dispatch(
                        Vk::StageVoxelInject, &sun, sizeof(sun), sSunLattice / sSunTileX, sSunLattice / sSunTileY);
                }
                // A group per patch; far voxels only beside sun rays.
                for (std::uint32_t level = 0; vk.mGlowInjected != 0 && level < (sunRays ? sVoxelLevels : 1); ++level)
                {
                    SunRayParams patches;
                    patches.mClearing = clearing;
                    patches.mSunRays = sGlowRays + level;
                    patches.mGlow = glow.mAddress;
                    vk.dispatch(Vk::StageVoxelInject, &patches, sizeof(patches), vk.mGlowInjected, 1);
                }
                // The gather sized the points' groups.
                for (std::uint32_t level = 0; points.mTasks != 0 && level < points.mLevels; ++level)
                {
                    points.mClearing = clearing;
                    points.mSunRays = sGlowPoints + level;
                    vk.dispatchIndirect(Vk::StageVoxelInject, &points, sizeof(points), vk.mGlowPoints);
                }
                vk.barrier();
            }
            vk.mDevice.mRing->endTimestamp();
        }
        if (vk.mBounceRays.mImage != VK_NULL_HANDLE)
        {
            std::array<VkImageMemoryBarrier2, 2> fresh{};
            for (std::size_t index = 0; index < fresh.size(); ++index)
                fresh[index] = makeImageBarrier(index == 0 ? vk.mBounceRays.mImage : vk.mBounceSwap.mImage,
                    VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            vk.mDevice.mDevice->commands().barrier(commands, fresh);
        }
        // Each scope starts once the work before it completes.
        if (vk.mBounceRays.mImage != VK_NULL_HANDLE)
        {
            const Vulkan::Commands& dispatch = vk.mDevice.mDevice->commands();
            // An empty table per pass: no point outlives its frame.
            bufferBarrier(dispatch, commands,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
                    | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const std::array<std::uint32_t, sBounceHead> head{ 0, 1, 1, 0, 0, vk.mPointSlots, vk.mPointCap, 0 };
            vkCmdUpdateBuffer(commands, vk.mBouncePoints.mBuffer, 0, sizeof(head), head.data());
            vkCmdFillBuffer(commands, vk.mBouncePoints.mBuffer, sizeof(head),
                VkDeviceSize{ vk.mPointSlots } * sizeof(std::uint32_t), 0xffffffffu);
            bufferBarrier(dispatch, commands, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            if (receiver == 0)
                vk.mDevice.mRing->continueTimestamp("gpu.bounce.table");
            vk.dispatch(Vk::StageBouncePoints, &params, sizeof(params), groupsX, groupsY);
            vk.barrier();
            if (receiver == 0)
            {
                vk.mDevice.mRing->endTimestamp();
                vk.mDevice.mRing->continueTimestamp("gpu.bounce.trace");
            }
            // The table counted the trace's groups.
            vk.dispatchIndirect(Vk::StageBounceTrace, &params, sizeof(params), vk.mBouncePoints);
            vk.barrier();
            if (receiver == 0)
            {
                vk.mDevice.mRing->endTimestamp();
                // Read after the slot fence.
                const VkBufferCopy tally{ sPointCountWord * sizeof(std::uint32_t), 0, 2 * sizeof(std::uint32_t) };
                vkCmdCopyBuffer(commands, vk.mBouncePoints.mBuffer, vk.mPointTally[vk.mSlotIndex].mBuffer, 1, &tally);
                vk.mPointCounted[vk.mSlotIndex] = mDispatchFrame;
            }
        }
        if (receiver == 0)
            vk.mDevice.mRing->continueTimestamp("gpu.bounce.texel");
        vk.dispatch(Vk::StageBounce, &params, sizeof(params), groupsX, groupsY + ambientRows);
        if (receiver == 0)
            vk.mDevice.mRing->endTimestamp();
        // Levels alternate images, taps twice as far each time.
        const std::uint32_t levels = vk.mBounceRays.mImage != VK_NULL_HANDLE ? sBounceLevels : 0;
        if (levels != 0 || ambient)
        {
            // Without levels the occlusion blurs alone.
            params.mAmbientFrom = levels != 0 ? groupsY : 0;
            if (receiver == 0)
                vk.mDevice.mRing->continueTimestamp("gpu.bounce.blur");
            for (std::uint32_t level = 0; level < std::max(levels, 1u); ++level)
            {
                vk.barrier();
                params.mBlurring = level + 1;
                // The first level also blurs the occlusion.
                vk.dispatch(Vk::StageBounceBlur, &params, sizeof(params), groupsX,
                    params.mAmbientFrom + (level == 0 ? ambientRows : 0));
            }
            if (receiver == 0)
                vk.mDevice.mRing->endTimestamp();
        }
        if (receiver == 0)
            vk.mDevice.mRing->endTimestamp();

        const std::array close{
            closeDepth(depth),
            makeImageBarrier(vk.mBounce.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeImageBarrier(vk.mAmbientBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(
            commands, std::span<const VkImageMemoryBarrier2>(close).first(2 + images / 2));
        if (receiver != 0)
            bufferBarrier(vk.mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        if (toSun.has_value())
            vk.mAmbientReady = ambient;
        return true;
    }

    bool GpuScene::albedoReady() const
    {
        return mVk != nullptr && mVk->mGiAlbedo.mCapacity >= sAlbedoBytes;
    }

    bool GpuScene::clearAlbedo(std::uint32_t first, std::uint32_t count)
    {
        if (!albedoReady() || VkDeviceSize{ first } + count > Clockwork::sAlbedoCells)
            return false;
        Vk& vk = *mVk;
        vk.emptyAlbedo();
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        albedoBarrier(vk.mDevice.mDevice->commands(), commands);
        constexpr std::uint32_t empty = 0xffffffffu;
        vkCmdFillBuffer(commands, vk.mGiAlbedo.mBuffer, VkDeviceSize{ first } * sizeof(std::uint32_t),
            VkDeviceSize{ count } * sizeof(std::uint32_t), empty);
        albedoBarrier(vk.mDevice.mDevice->commands(), commands);
        return true;
    }

    bool GpuScene::copyAlbedo(std::uint32_t from, std::uint32_t to, std::uint32_t count)
    {
        if (!albedoReady() || VkDeviceSize{ std::max(from, to) } + count > Clockwork::sAlbedoCells)
            return false;
        Vk& vk = *mVk;
        vk.emptyAlbedo();
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        albedoBarrier(vk.mDevice.mDevice->commands(), commands);
        const VkBufferCopy region{ VkDeviceSize{ from } * sizeof(std::uint32_t),
            VkDeviceSize{ to } * sizeof(std::uint32_t), VkDeviceSize{ count } * sizeof(std::uint32_t) };
        vkCmdCopyBuffer(commands, vk.mGiAlbedo.mBuffer, vk.mGiAlbedo.mBuffer, 1, &region);
        albedoBarrier(vk.mDevice.mDevice->commands(), commands);
        return true;
    }

    bool GpuScene::buildWorldSoft(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        if (vk.mWorldSoft.mImage == VK_NULL_HANDLE || vk.mComputeSet == VK_NULL_HANDLE || vk.mLevelSet == VK_NULL_HANDLE
            || !isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        if (depth.mWidth <= 1 || depth.mHeight <= 1 || !vk.softFits(depth))
            return false;
        if (rebuildsStage(
                vk.mWorldSoftGeneration, mShaderManager.getDefineGeneration(), vk.mWorldSoftSamples != depth.mSamples))
            vk.rebuildWorldSoft(*this, depth.mSamples);
        if (!vk.mRunnable[Vk::StageWorldSoft] || vk.mWorldSoftSamples != depth.mSamples)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const std::array open{
            openDepth(depth),
            makeImageBarrier(vk.mWorldSoft.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mWorldSoftBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, open);
        WorldSoftParams params{};

        packInverse(params.mInverseProjection, projection);
        params.mShape[0] = static_cast<float>(vk.mWorldSoft.mWidth);
        params.mShape[1] = static_cast<float>(vk.mWorldSoft.mHeight);
        params.mShape[2] = static_cast<float>(depth.mWidth);
        params.mShape[3] = static_cast<float>(depth.mHeight);

        bindComputeSets(commands, vk.mDevice.mLayouts->pipeline(), vk.mComputeSet, vk.mLevelSet);
        // The depth and the main view's cluster and sun blocks.
        const VkDescriptorImageInfo source{ vk.mPyramidSampler, depth.mSampleView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorBufferInfo cluster{ vk.mUniform.mBuffer, vk.uniformBase(0) + Vk::sClusterOffset,
            Vk::sBlockBytes };
        const VkDescriptorBufferInfo sunBlock{ vk.mUniform.mBuffer, vk.uniformBase(0) + Vk::sSunOffset,
            Vk::sWideBlockBytes };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &source),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockCluster, &cluster, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockSun, &sunBlock, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        vk.bindPassWrites(writes);

        const std::uint32_t groupsX = (vk.mWorldSoft.mWidth + sAmbientGroup - 1) / sAmbientGroup;
        const std::uint32_t groupsY = (vk.mWorldSoft.mHeight + sAmbientGroup - 1) / sAmbientGroup;
        vk.mDevice.mRing->beginTimestamp("gpu.worldsoft");
        vk.dispatch(Vk::StageWorldSoft, &params, sizeof(params), groupsX, groupsY);
        const VkImageMemoryBarrier2 found
            = makeImageBarrier(vk.mWorldSoft.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        vk.mDevice.mDevice->commands().barrier(commands, found);
        params.mBlurring = 1;
        vk.mDevice.mRing->beginTimestamp("gpu.worldsoft.blur");
        vk.dispatch(Vk::StageWorldSoft, &params, sizeof(params), groupsX, groupsY);
        vk.mDevice.mRing->endTimestamp();
        vk.mDevice.mRing->endTimestamp();

        const std::array close{
            closeDepth(depth),
            makeImageBarrier(vk.mWorldSoftBlur.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands, close);
        return true;
    }

    bool GpuScene::shadeSlots(const Vulkan::ImageHandle& surface, const osg::Matrixd& projection)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        if (vk.mComputeSet == VK_NULL_HANDLE || vk.mLevelSet == VK_NULL_HANDLE || !isEnabled()
            || !mSupported.load(std::memory_order_relaxed))
            return false;
        if (vk.mSlotShares.mWidth != Settings::upgradeExtent(surface.mWidth, 1, vk.mSlotDivisor)
            || vk.mSlotShares.mHeight != Settings::upgradeExtent(surface.mHeight, 1, vk.mSlotDivisor))
            return false;
        if (rebuildsStage(vk.mSlotShadeGeneration, mShaderManager.getDefineGeneration(),
                vk.mSlotShadeSamples != surface.mSamples))
            vk.rebuildSlotShade(*this, surface.mSamples);
        const Vk::Arena& overflow = vk.mSlotOverflow[vk.mSlotIndex];
        const Vk::Arena& count = vk.mSlotOverflowCount[vk.mSlotIndex];
        if (!vk.mRunnable[Vk::StageSlotShade] || vk.mSlotShadeSamples != surface.mSamples
            || vk.mSlotShares.mImage == VK_NULL_HANDLE || count.mAddress == 0 || overflow.mMapped == nullptr)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        // Count on the device; host memory atomics stall the pass.
        vkCmdFillBuffer(commands, count.mBuffer, 0, sizeof(std::uint32_t), 0);
        // The surface's transition is part of the pass's cost.
        vk.mDevice.mRing->beginTimestamp("gpu.slotshade");
        const std::array open{
            makeImageBarrier(surface.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            // Last frame's draws read what this pass overwrites.
            makeImageBarrier(vk.mSlotShares.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mSlotExtra.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        const VkMemoryBarrier2 cleared = Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_CLEAR_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vk.mDevice.mDevice->commands().barrier(commands, open, std::span(&cleared, 1));
        SlotShadeParams params{};

        packInverse(params.mInverseProjection, projection);
        params.mShape[0] = static_cast<float>(vk.mSlotShares.mWidth);
        params.mShape[1] = static_cast<float>(vk.mSlotShares.mHeight);
        params.mShape[2] = static_cast<float>(surface.mWidth);
        params.mShape[3] = static_cast<float>(surface.mHeight);
        params.mCounter = count.mAddress;

        bindComputeSets(commands, vk.mDevice.mLayouts->pipeline(), vk.mComputeSet, vk.mLevelSet);
        // The surface and the main view's cluster block.
        const VkDescriptorImageInfo source{ vk.mPyramidSampler, surface.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorBufferInfo cluster{ vk.mUniform.mBuffer, vk.uniformBase(0) + Vk::sClusterOffset,
            Vk::sBlockBytes };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &source),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockCluster, &cluster, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        vk.bindPassWrites(writes);

        vk.dispatch(Vk::StageSlotShade, &params, sizeof(params),
            (vk.mSlotShares.mWidth + sAmbientGroup - 1) / sAmbientGroup,
            (vk.mSlotShares.mHeight + sAmbientGroup - 1) / sAmbientGroup);
        vk.mDevice.mRing->endTimestamp();
        // Prepassed opaque draws read the shares.
        const std::array close{
            makeImageBarrier(vk.mSlotShares.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeImageBarrier(vk.mSlotExtra.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        const VkMemoryBarrier2 counted = Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vk.mDevice.mDevice->commands().barrier(commands, close, std::span(&counted, 1));
        // Read after the slot fence.
        const VkBufferCopy word{ 0, 0, sizeof(std::uint32_t) };
        vkCmdCopyBuffer(commands, count.mBuffer, overflow.mBuffer, 1, &word);
        vk.mSlotCounted[vk.mSlotIndex] = mDispatchFrame;
        return true;
    }

    void GpuScene::Vk::readSlotOverflow(GpuScene& scene)
    {
        // The ring's slot fence covers the pass.
        const std::optional<unsigned int> frame = std::exchange(mSlotCounted[mSlotIndex], std::nullopt);
        if (!frame.has_value() || mSlotOverflow[mSlotIndex].mMapped == nullptr)
            return;
        const auto pixels = *static_cast<const std::uint32_t*>(mSlotOverflow[mSlotIndex].mMapped);
        scene.mStats->setAttribute(*frame, "slot_overflow", static_cast<double>(pixels));
    }

    void GpuScene::Vk::readPointTally(GpuScene& scene)
    {
        // The ring's slot fence covers the copy.
        const std::optional<unsigned int> frame = std::exchange(mPointCounted[mSlotIndex], std::nullopt);
        if (!frame.has_value() || mPointTally[mSlotIndex].mMapped == nullptr)
            return;
        const auto* const words = static_cast<const std::uint32_t*>(mPointTally[mSlotIndex].mMapped);
        scene.mStats->setAttribute(*frame, "gi_points", static_cast<double>(words[0]));
        scene.mStats->setAttribute(*frame, "gi_points_lost", static_cast<double>(words[1]));
        if (words[1] != 0 && !std::exchange(mPointWarned, true))
            Log(Debug::Warning) << "GI point table lost " << words[1] << " of " << words[0] << " points";
    }

    bool GpuScene::boundLights(const Vulkan::ImageHandle& depth, const osg::Matrixd& projection)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        // Inside the classic range lists are short; skip the pass.
        if (!vk.mClusterReady || vk.mCapFirst >= vk.mClusterCount || vk.mComputeSet == VK_NULL_HANDLE
            || vk.mBoundWork.mBuffer == VK_NULL_HANDLE || !isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        const Vk::Stage stage = vk.depthStage(*this, Vk::StageLightBound, depth.mSamples);
        if (!vk.mRunnable[stage])
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        vk.mDevice.mDevice->commands().barrier(commands, openDepth(depth));

        double fovy = 0;
        double aspectRatio = 0;
        double near = 0;
        double far = 0;
        vk.mClusterProjection.getPerspective(fovy, aspectRatio, near, far);
        LightBoundParams params{};
        packInverse(params.mInverseProjection, projection);
        for (int axis = 0; axis < 3; ++axis)
            params.mGridSize[axis] = static_cast<float>(vk.mClusterGrid[axis]);
        params.mNear = static_cast<float>(near);
        params.mClusterFar = vk.mClusterFar;
        params.mBoundLights = SceneUtil::sClusterBoundLights;
        params.mLightCount = vk.mLightSpan;
        params.mCapFirst = vk.mCapFirst;
        params.mCap = Vk::sFarClusterLights;

        vk.mDevice.mRing->beginTimestamp("gpu.lightbound");
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, vk.mDevice.mLayouts->pipeline(), 0, 1,
            &vk.mComputeSet, 0, nullptr);
        vk.bindDepth(depth);
        // The light cull queued the tiles with long lists.
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, vk.mPipelines[stage]);
        vkCmdPushConstants(commands, vk.mDevice.mLayouts->pipeline(),
            VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params),
            &params);
        vkCmdDispatchIndirect(commands, vk.mBoundWork.mBuffer, 0);
        vk.mDevice.mRing->endTimestamp();

        vk.mDevice.mDevice->commands().barrier(commands, closeDepth(depth));
        // Draws and the fog read the reordered lists.
        bufferBarrier(vk.mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        return true;
    }

    bool GpuScene::Vk::boundWater(const osg::Vec4f& plane)
    {
        if (!mRunnable[StageWaterRect] || mPyramid.mLevels == 0 || std::abs(plane.z()) < 1e-12f)
            return false;
        Arena& rect = mWaterRects[mSlotIndex];
        if (!grow(rect, 16, 16, false))
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const Vulkan::Commands& calls = mDevice.mDevice->commands();
        // Empty bounds: low corner past the high one.
        bufferBarrier(calls, commands, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdFillBuffer(commands, rect.mBuffer, 0, 8, 0xffffffffu);
        vkCmdFillBuffer(commands, rect.mBuffer, 8, 8, 0u);
        bufferBarrier(calls, commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

        // gpuscene_waterrect.comp's push block.
        struct Params
        {
            osg::Vec4f mPlane;
            VkDeviceAddress mRect;
            std::int32_t mLevel;
        };
        static_assert(offsetof(Params, mRect) == 16 && sizeof(Params) <= Vulkan::sPushBlockBytes);
        // Tiles of sixteen pixels at full size.
        const std::uint32_t level = std::min<std::uint32_t>(3, mPyramid.mLevels - 1);
        const Params params{ plane, rect.mAddress, static_cast<std::int32_t>(level) };
        const std::uint32_t width = std::max(mPyramid.mWidth >> level, 1u);
        const std::uint32_t height = std::max(mPyramid.mHeight >> level, 1u);
        bindPass();
        mDevice.mRing->beginTimestamp("gpu.reflection.rect");
        const bool dispatched
            = dispatch(StageWaterRect, &params, sizeof(params), (width + 15) / 16, (height + 15) / 16);
        mDevice.mRing->endTimestamp();
        bufferBarrier(calls, commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        return dispatched;
    }

    void GpuScene::measureWater(float height)
    {
        if (mVk == nullptr || mVk->mStamp == VK_NULL_HANDLE)
            return;
        Vk& vk = *mVk;
        // The plane in the main view's relative clip space.
        const osg::Vec4d plane = osg::Matrixd::inverse(osg::Matrixd(vk.mWaterClip))
                                     .postMult(osg::Vec4d(0., 0., 1., vk.mWaterOrigin.z() - height));
        if (vk.boundWater(osg::Vec4f(plane)))
            vk.mWaterFrame = mDispatchFrame;
    }

    bool GpuScene::prepareStamp(std::uint32_t colour, std::uint32_t depth)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        if (vk.mStamp != VK_NULL_HANDLE && vk.mStampFormats == std::make_pair(colour, depth))
            return true;
        Clockwork::CompileScope::require("water stamp");
        if (vk.mStampProgram == nullptr)
        {
            vk.mStampProgram = mShaderManager.compileFixedProgram(
                "clockwork/waterstamp.vert", "clockwork/waterstamp.frag", vk.mDevice.mTarget);
            if (vk.mStampProgram == nullptr)
            {
                Log(Debug::Error) << "Reflection stamp has no shader";
                return false;
            }
        }
        Clockwork::PipelineKey key;
        key.mColourFormat = colour;
        key.mDepthFormat = depth;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = true;
        key.mDepthCompare = VK_COMPARE_OP_ALWAYS;
        key.mDepthWrite = true;
        key.mColourMask = 0;
        // The vertex stage places the corners by index.
        key.mPostPass = true;
        const VkPipeline built = Clockwork::buildPipeline(
            *vk.mDevice.mDevice, *vk.mDevice.mLayouts, *vk.mDevice.mCache, key, *vk.mStampProgram);
        if (built == VK_NULL_HANDLE)
            return false;
        vk.mDevice.mDevice->setName(Vulkan::objectHandle(built), VK_OBJECT_TYPE_PIPELINE, "reflection stamp");
        if (vk.mStamp != VK_NULL_HANDLE)
        {
            const VkDevice device = vk.mDevice.mDevice->handle();
            const VkPipeline old = vk.mStamp;
            vk.mDevice.mRing->retire([device, old] { vkDestroyPipeline(device, old, nullptr); }, vk.pending());
        }
        vk.mStamp = built;
        vk.mStampFormats = { colour, depth };
        return true;
    }

    bool GpuScene::prepareBlockerMarks(std::uint32_t depth)
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        if (vk.mBlockerMark != VK_NULL_HANDLE && vk.mMarkFormat == depth)
            return true;
        Clockwork::CompileScope::require("sun blocker marks");
        if (vk.mMarkProgram == nullptr)
        {
            vk.mMarkProgram = mShaderManager.compileFixedProgram(
                "clockwork/postinput.vert", "clockwork/blockermark.frag", vk.mDevice.mTarget);
            if (vk.mMarkProgram == nullptr)
            {
                Log(Debug::Error) << "Sun blocker marks have no shader";
                return false;
            }
        }
        Clockwork::PipelineKey key;
        key.mDepthFormat = depth;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDynamicFrontFace = vk.mDevice.mDevice->caps().mDynamicFrontFace;
        key.mDepthTest = true;
        key.mDepthWrite = true;
        // The blockers' direction keeps their coarse depth culling.
        key.mDepthCompare = VK_COMPARE_OP_LESS;
        // The vertex stage places the corners by index.
        key.mPostPass = true;
        const VkPipeline built = Clockwork::buildPipeline(
            *vk.mDevice.mDevice, *vk.mDevice.mLayouts, *vk.mDevice.mCache, key, *vk.mMarkProgram);
        if (built == VK_NULL_HANDLE)
            return false;
        vk.mDevice.mDevice->setName(Vulkan::objectHandle(built), VK_OBJECT_TYPE_PIPELINE, "sun blocker mark");
        if (vk.mBlockerMark != VK_NULL_HANDLE)
        {
            const VkDevice device = vk.mDevice.mDevice->handle();
            const VkPipeline old = vk.mBlockerMark;
            vk.mDevice.mRing->retire([device, old] { vkDestroyPipeline(device, old, nullptr); }, vk.pending());
        }
        vk.mBlockerMark = built;
        vk.mMarkFormat = depth;
        return true;
    }

    void GpuScene::stampReflection(std::uint32_t width, std::uint32_t height)
    {
        if (mVk == nullptr || mVk->mStamp == VK_NULL_HANDLE || mVk->mWaterFrame != mDispatchFrame)
            return;
        Vk& vk = *mVk;
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        // waterstamp.vert's push block.
        struct Params
        {
            VkDeviceAddress mRect;
            float mExtent[2];
        };
        const Params params{ vk.mWaterRects[vk.mSlotIndex].mAddress,
            { static_cast<float>(width), static_cast<float>(height) } };
        // Rows run down the target, as the rectangle's do.
        Vulkan::setViewport(commands, VkExtent2D{ width, height });
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.mStamp);
        vkCmdPushConstants(commands, vk.mDevice.mLayouts->pipeline(),
            VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params),
            &params);
        // Four bands around the kept rectangle.
        vkCmdDraw(commands, 24, 1, 0, 0);
    }

    void GpuScene::setAmbientOcclusion(bool enabled, float strength)
    {
        if (mVk == nullptr)
            return;
        mVk->mAmbientWanted = enabled;
        mVk->mAmbientStrength = strength;
    }

    void GpuScene::setMaterialValues(const osg::Vec3f& values)
    {
        if (mVk != nullptr)
            mVk->mMaterialValues = values;
    }

    bool GpuScene::buildFog()
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        vk.mFogReady = false;
        if (!vk.mFogWanted || !isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        // The cubes and cones follow the shadow settings.
        if (vk.mFogLightWanted && rebuildsStage(vk.mFogFillGeneration, mShaderManager.getDefineGeneration(), false))
            vk.rebuildFogFill(*this);
        // Local lights take their own passes.
        const bool lights = vk.mFogLightWanted && vk.mFogLight.mImage != VK_NULL_HANDLE
            && vk.mFogCount[vk.mSlotIndex].mAddress != 0 && vk.mFogTally[vk.mSlotIndex].mBuffer != VK_NULL_HANDLE;
        const Vk::Stage fill = lights ? Vk::StageFogFillLights : Vk::StageFogFill;
        const Vk::Stage integrate = lights ? Vk::StageFogIntegrateLights : Vk::StageFogIntegrate;
        if (!vk.mRunnable[fill] || !vk.mRunnable[integrate] || (lights && !vk.mRunnable[Vk::StageFogSpread])
            || vk.mComputeSet == VK_NULL_HANDLE)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        vk.uploadFogNoise();
        const Vk::Arena& count = vk.mFogCount[vk.mSlotIndex];
        if (lights)
            vkCmdFillBuffer(commands, count.mBuffer, 0, sFogTallyWords * sizeof(std::uint32_t), 0);
        // The cascades' writes and the cleared counts reach compute here.
        const std::array memory{
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        const std::array open{
            makeImageBarrier(vk.mFogScatter.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mFogVolume.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            // The sky pass and last frame read it.
            makeImageBarrier(vk.mFogLight.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
            makeImageBarrier(vk.mFogSpread.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(commands,
            std::span<const VkImageMemoryBarrier2>(open).first(lights ? 4 : 2),
            std::span<const VkMemoryBarrier2>(memory).first(lights ? 2 : 1));

        vk.bindFog(lights, vk.mLayerLightFrame == mDispatchFrame);
        const std::array<std::uint32_t, 3>& size = vk.mFogSize;
        const FogLightParams params{ count.mAddress, vk.mFogGlow, vk.mFogGlowMean, vk.mFogGlowShape, vk.mFogFirstPerson,
            vk.mFogMeshlessShadows, vk.mWorldBoundsReady && vk.mWorldBoundsFrame == mDispatchFrame };
        if (lights)
            vk.mFogTallied[vk.mSlotIndex] = mDispatchFrame;
        vk.mDevice.mRing->beginTimestamp("gpu.fog.fill");
        vk.dispatch(fill, lights ? &params : nullptr, lights ? sizeof(params) : 0,
            (size[0] + sFogGroup - 1) / sFogGroup, (size[1] + sFogGroup - 1) / sFogGroup, size[2]);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        if (lights)
        {
            // One group per slice.
            vk.mDevice.mRing->beginTimestamp("gpu.fog.spread");
            vk.dispatch(Vk::StageFogSpread, &vk.mFogGlow, sizeof(vk.mFogGlow), 1, 1, size[2]);
            vk.mDevice.mRing->endTimestamp();
            vk.barrier();
        }
        vk.mDevice.mRing->beginTimestamp("gpu.fog.integrate");
        vk.dispatch(
            integrate, nullptr, 0, (size[0] + sFogGroup - 1) / sFogGroup, (size[1] + sFogGroup - 1) / sFogGroup);
        vk.mDevice.mRing->endTimestamp();
        // Copied after the fill's barrier, read after the slot fence.
        if (lights)
        {
            const VkBufferCopy words{ 0, 0, sFogTallyWords * sizeof(std::uint32_t) };
            vkCmdCopyBuffer(commands, count.mBuffer, vk.mFogTally[vk.mSlotIndex].mBuffer, 1, &words);
        }

        const std::array close{
            makeImageBarrier(vk.mFogVolume.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeImageBarrier(vk.mFogLight.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        vk.mDevice.mDevice->commands().barrier(
            commands, std::span<const VkImageMemoryBarrier2>(close).first(lights ? 2 : 1));
        vk.mFogReady = true;
        return true;
    }

    void GpuScene::setLayerLight(bool read)
    {
        if (mVk != nullptr)
            mVk->mLayerLightRead = read;
    }

    bool GpuScene::buildLayerLight()
    {
        if (mVk == nullptr)
            return false;
        Vk& vk = *mVk;
        vk.mLayerLightDriven = true;
        // This frame's draw sets already chose the volume.
        const bool planned = std::exchange(vk.mLayerLightPlanned, false);
        if (vk.mLayersActive && rebuildsStage(vk.mLayerLightGeneration, mShaderManager.getDefineGeneration(), false))
            vk.rebuildLayerLight(*this);
        if (!planned)
            return false;

        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        // The cascades' writes reach compute here.
        const VkMemoryBarrier2 cascades = Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        // Draws and the fog fill read the last one.
        const VkImageMemoryBarrier2 open = makeImageBarrier(vk.mLayerLight.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vk.mDevice.mDevice->commands().barrier(commands, std::span<const VkImageMemoryBarrier2>(&open, 1),
            std::span<const VkMemoryBarrier2>(&cascades, 1));

        vk.bindFog(false, false);
        vk.mDevice.mRing->beginTimestamp("gpu.layerlight");
        vk.dispatch(Vk::StageLayerLight, nullptr, 0, (sLayerLightSize[0] + sFogGroup - 1) / sFogGroup,
            (sLayerLightSize[1] + sFogGroup - 1) / sFogGroup, sLayerLightSize[2]);
        vk.mDevice.mRing->endTimestamp();

        // The fog fill reads its cascade share next.
        const VkImageMemoryBarrier2 close = makeImageBarrier(vk.mLayerLight.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        vk.mDevice.mDevice->commands().barrier(commands, close);
        vk.mLayerLightFrame = mDispatchFrame;
        return true;
    }

    void GpuScene::setTerrainHorizon(const Clockwork::HorizonFrame& frame)
    {
        if (mVk == nullptr || frame.mCells == 0)
            return;
        Vk::Horizon& horizon = mVk->mHorizon;
        if (frame.mCells != horizon.mCells || frame.mSamples != horizon.mSamples
            || frame.mDirections != horizon.mDirections)
        {
            horizon.mCells = frame.mCells;
            horizon.mSamples = frame.mSamples;
            horizon.mDirections = frame.mDirections;
            horizon.mTiles.clear();
            horizon.mReady.clear();
        }
        horizon.mTiles.insert(horizon.mTiles.end(), frame.mTiles.begin(), frame.mTiles.end());
        if (!frame.mReady.empty())
            horizon.mReady = frame.mReady;
    }

    void GpuScene::Vk::uploadHorizon()
    {
        Horizon& horizon = mHorizon;
        if (horizon.mCells == 0)
            return;
        const Vulkan::Device& device = *mDevice.mDevice;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const std::uint32_t side = horizon.mCells * horizon.mSamples;
        const bool fresh = horizon.mAngles.mWidth != side || horizon.mAngles.mDepth != horizon.mDirections;
        if (fresh)
        {
            device.waitIdle();
            for (Vulkan::ImageHandle* image :
                { &horizon.mAngles, &horizon.mFades, &horizon.mReaches, &horizon.mGround })
                Vulkan::resetTarget(device, *image);
            Vulkan::TargetOptions target;
            target.mFormat = VK_FORMAT_R8_UNORM;
            target.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            // Depth holds the directions, so one fetch blends two.
            target.mType = VK_IMAGE_TYPE_3D;
            target.mWidth = side;
            target.mHeight = side;
            target.mDepth = horizon.mDirections;
            horizon.mAngles = Vulkan::createTarget(device, target, "gpu horizon angles");
            horizon.mReaches = Vulkan::createTarget(device, target, "gpu horizon reaches");
            target.mType = VK_IMAGE_TYPE_2D;
            target.mDepth = 1;
            target.mFormat = VK_FORMAT_R16_SFLOAT;
            horizon.mGround = Vulkan::createTarget(device, target, "gpu horizon ground");
            target.mFormat = VK_FORMAT_R8_UNORM;
            target.mWidth = horizon.mCells;
            target.mHeight = horizon.mCells;
            horizon.mFades = Vulkan::createTarget(device, target, "gpu horizon fades");
            if (horizon.mSampler == VK_NULL_HANDLE)
            {
                // Slots wrap around the camera.
                VkSamplerCreateInfo info{};
                info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                info.magFilter = VK_FILTER_LINEAR;
                info.minFilter = VK_FILTER_LINEAR;
                info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                info.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                // The directions end at both sides of the sky.
                info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                Vulkan::check(vkCreateSampler(device.handle(), &info, nullptr, &horizon.mSampler), "vkCreateSampler");
                device.setName(Vulkan::objectHandle(horizon.mSampler), VK_OBJECT_TYPE_SAMPLER, "gpu horizon sampler");
            }
        }
        if (!fresh && horizon.mTiles.empty() && horizon.mReady.empty())
            return;

        constexpr VkPipelineStageFlags2 readers = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
            | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        const VkImageLayout old = fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkPipelineStageFlags2 source
            = fresh ? VK_PIPELINE_STAGE_2_NONE : readers | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        const VkAccessFlags2 sourceAccess
            = fresh ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        const std::array<VkImage, 4> images{ horizon.mAngles.mImage, horizon.mFades.mImage, horizon.mReaches.mImage,
            horizon.mGround.mImage };
        std::array<VkImageMemoryBarrier2, 4> barriers{};
        for (std::size_t index = 0; index < barriers.size(); ++index)
        {
            barriers[index]
                = makeImageBarrier(images[index], VK_IMAGE_ASPECT_COLOR_BIT, old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    source, sourceAccess, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        mDevice.mDevice->commands().barrier(commands, barriers);
        if (fresh)
        {
            // Zero reads as lit and not yet arrived.
            const VkClearColorValue zero{};
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            for (const VkImage image : images)
                vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
            bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }

        const auto copy
            = [&](VkImage image, const void* data, std::size_t bytes, VkOffset3D offset, VkExtent3D extent) {
                  const Vulkan::StagingAllocation staging = mDevice.mRing->allocate(bytes, 4);
                  if (data != nullptr)
                      std::memcpy(staging.mMapped, data, bytes);
                  else
                      std::memset(staging.mMapped, 0, bytes);
                  mDevice.mDevice->commands().copyBufferToImage(commands, staging.mBuffer, image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      Vulkan::bufferImageCopy(staging.mOffset, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, offset, extent));
                  mUploadBytes += bytes;
              };
        const std::size_t area = static_cast<std::size_t>(horizon.mSamples) * horizon.mSamples;
        const std::size_t tileBytes = area * horizon.mDirections;
        const std::size_t count = std::min(horizon.mTiles.size(), sHorizonTilesPerFrame);
        for (std::size_t index = 0; index < count; ++index)
        {
            const Clockwork::HorizonTile& tile = horizon.mTiles[index];
            const auto end = horizon.mTiles.begin() + static_cast<std::ptrdiff_t>(count);
            const auto newer = std::find_if(horizon.mTiles.begin() + static_cast<std::ptrdiff_t>(index + 1), end,
                [&](const Clockwork::HorizonTile& value) {
                    return value.mSlotX == tile.mSlotX && value.mSlotY == tile.mSlotY;
                });
            if (newer != end)
                continue;
            const VkOffset3D offset{ static_cast<std::int32_t>(tile.mSlotX * horizon.mSamples),
                static_cast<std::int32_t>(tile.mSlotY * horizon.mSamples), 0 };
            const std::uint8_t* const angles = tile.mAngles != nullptr ? tile.mAngles->data() : nullptr;
            const VkExtent3D extent{ horizon.mSamples, horizon.mSamples, horizon.mDirections };
            copy(horizon.mAngles.mImage, angles, tileBytes, offset, extent);
            copy(horizon.mReaches.mImage, angles != nullptr ? angles + tileBytes : nullptr, tileBytes, offset, extent);
            copy(horizon.mGround.mImage, tile.mGround != nullptr ? tile.mGround->data() : nullptr,
                area * sizeof(std::uint16_t), offset, { horizon.mSamples, horizon.mSamples, 1 });
        }
        horizon.mTiles.erase(horizon.mTiles.begin(), horizon.mTiles.begin() + static_cast<std::ptrdiff_t>(count));
        if (!horizon.mReady.empty())
            copy(horizon.mFades.mImage, horizon.mReady.data(), horizon.mReady.size(), { 0, 0, 0 },
                { horizon.mCells, horizon.mCells, 1 });
        horizon.mReady.clear();

        for (VkImageMemoryBarrier2& barrier : barriers)
        {
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstStageMask = readers;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        mDevice.mDevice->commands().barrier(commands, barriers);
    }

    void GpuScene::setVolumetricFog(bool enabled, std::string_view quality, float glow)
    {
        if (mVk == nullptr)
            return;
        mVk->mFogWanted = enabled;
        mVk->mFogLevel = quality == "low" ? 0 : quality == "high" ? 2 : 1;
        mVk->mFogLightWanted = enabled && glow > 0.f;
        if (glow > 0.f && glow != mVk->mFogGlow)
        {
            // A wider glow keeps the default's energy.
            mVk->mFogGlowMean = static_cast<float>(fogGlowEnergy(glow) / fogGlowEnergy(1.0));
            const float core = 0.125f * glow;
            mVk->mFogGlowShape = 1.f - core * std::atan(1.f / core);
            mVk->mFogGlow = glow;
        }
        // Set 3 changes before this frame binds it.
        if (enabled)
            mVk->resizeFog(sFogSizes[mVk->mFogLevel]);
    }

    void GpuScene::setFogLighting(float firstPerson, bool meshlessShadows)
    {
        if (mVk != nullptr)
        {
            mVk->mFogFirstPerson = firstPerson;
            mVk->mFogMeshlessShadows = meshlessShadows;
        }
    }

    bool GpuScene::volumetricLights() const
    {
        return mVk != nullptr && mVk->mFogLightWanted;
    }

    void GpuScene::Vk::resizeAmbient(std::uint32_t width, std::uint32_t height)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::resetTarget(device, mAmbient);
        Vulkan::resetTarget(device, mAmbientBlur);

        Vulkan::TargetOptions target;
        // Occlusion beside the depth it read, then sun contact.
        target.mFormat = mSunContact ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32_SFLOAT;
        target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT;
        target.mWidth = width;
        target.mHeight = height;
        mAmbient = Vulkan::createTarget(device, target, "gpu occlusion");

        // Storage needs a format every device writes.
        target.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        mAmbientBlur = Vulkan::createTarget(device, target, "gpu occlusion blur");
    }

    void GpuScene::Vk::resizeWorldSoft(std::uint32_t width, std::uint32_t height)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::TargetOptions target;
        Vulkan::resetTarget(device, mWorldSoft);
        Vulkan::resetTarget(device, mWorldSoftBlur);
        if (Settings::shadows().mLocalWorldShadows)
        {
            target.mWidth = width;
            target.mHeight = height;
            target.mFormat = VK_FORMAT_R32G32B32A32_UINT;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT;
            mWorldSoft = Vulkan::createTarget(device, target, "gpu world soft");
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            mWorldSoftBlur = Vulkan::createTarget(device, target, "gpu world soft blur");
            mWorldSoftFresh = true;
        }
    }

    void GpuScene::Vk::resizeSlotShade(std::uint32_t width, std::uint32_t height, bool extra)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        // Pending frames may still bind the level set.
        device.waitIdle();
        Vulkan::resetTarget(device, mSlotShares);
        Vulkan::resetTarget(device, mSlotExtra);
        if (width != 0 && height != 0)
        {
            Vulkan::TargetOptions target;
            target.mWidth = width;
            target.mHeight = height;
            target.mFormat = VK_FORMAT_R32G32B32A32_UINT;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            mSlotShares = Vulkan::createTarget(device, target, "gpu slot shares");
            target.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            target.mWidth = extra ? width : 1;
            target.mHeight = extra ? height : 1;
            mSlotExtra = Vulkan::createTarget(device, target, "gpu slot extra");
            mSlotSharesFresh = true;
        }
        if (mLevelSet != VK_NULL_HANDLE)
            writeLevelSet();
    }

    void GpuScene::Vk::resizeBounce(std::uint32_t width, std::uint32_t height)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::TargetOptions target;
        // Bounce changes slowly: half the occlusion's size.
        Vulkan::resetTarget(device, mBounce);
        if (Settings::shaders().mIndirectLight > 0.f)
        {
            target.mWidth = std::max(width / 2, 1u);
            target.mHeight = 2 * std::max(height / 2, 1u);
            // Surface bounce above, particle emission below.
            target.mFormat = VK_FORMAT_R32G32B32A32_UINT;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            mBounce = Vulkan::createTarget(device, target, "gpu bounce");
            mBounceFresh = true;
        }
        Vulkan::resetTarget(device, mBounceRays);
        Vulkan::resetTarget(device, mBounceSwap);
        if (mBounce.mImage != VK_NULL_HANDLE && mVoxelLight.mCapacity >= sVoxelBytes)
        {
            target.mFormat = VK_FORMAT_R32G32B32A32_UINT;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT;
            mBounceRays = Vulkan::createTarget(device, target, "gpu bounce rays");
            mBounceSwap = Vulkan::createTarget(device, target, "gpu bounce swap");
            // Twice the texels in slots; half the slots listed.
            const std::uint32_t texels = target.mWidth * (target.mHeight / 2);
            mPointSlots = std::clamp(std::bit_ceil(2 * texels), sPointSlotsLeast, sPointSlotsMost);
            mPointCap = mPointSlots / 2;
            // Slot words and indices, then two key words a point.
            const VkDeviceSize words
                = sBounceHead + 2 * VkDeviceSize{ mPointSlots } + (2 + sPointWords) * VkDeviceSize{ mPointCap };
            if (!grow(mBouncePoints, words * sizeof(std::uint32_t), 0, false))
            {
                Log(Debug::Warning) << "GI point table does not fit storage";
                mPointSlots = 0;
            }
        }
    }

    void GpuScene::Vk::resizeWorldRooms(std::uint32_t layers, std::uint32_t fineLayers)
    {
        // An array view needs two layers.
        const std::uint32_t coarse = std::max(layers, 2u);
        const std::uint32_t fine = std::max(fineLayers, 2u);
        if (layers == 0 ? mWorldRoom.mImage == VK_NULL_HANDLE
                        : mWorldRoom.mLayers == coarse && mWorldFineRoom.mLayers == fine)
            return;
        const Vulkan::Device& device = *mDevice.mDevice;
        device.waitIdle();
        Vulkan::resetTarget(device, mWorldRoom);
        Vulkan::resetTarget(device, mWorldFineRoom);
        if (layers > 0)
        {
            Vulkan::TargetOptions target;
            // Storage needs a format every device writes.
            target.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            target.mWidth = sWorldRoomSize;
            target.mHeight = sWorldRoomSize;
            target.mLayers = coarse;
            mWorldRoom = Vulkan::createTarget(device, target, "world room map");
            target.mLayers = fine;
            mWorldFineRoom = Vulkan::createTarget(device, target, "world fine room map");

            // A cube not yet measured reaches everywhere.
            const VkCommandBuffer commands = mDevice.mRing->commands();
            std::array<VkImageMemoryBarrier2, 2> open{};
            std::array<VkImageMemoryBarrier2, 2> close{};
            for (std::size_t index = 0; index < open.size(); ++index)
            {
                const Vulkan::ImageHandle& room = index == 0 ? mWorldRoom : mWorldFineRoom;
                open[index] = makeImageBarrier(room.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                open[index].subresourceRange.layerCount = room.mLayers;
                close[index] = makeImageBarrier(room.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                close[index].subresourceRange.layerCount = room.mLayers;
            }
            device.commands().barrier(commands, open);
            VkClearColorValue far{};
            far.float32[0] = sWorldRoomFar;
            far.float32[1] = sWorldRoomFar;
            for (const Vulkan::ImageHandle* room : { &mWorldRoom, &mWorldFineRoom })
            {
                const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, room->mLayers };
                vkCmdClearColorImage(commands, room->mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &range);
            }
            device.commands().barrier(commands, close);
            mWorldRoomsFresh = true;
        }
        if (mLevelSet != VK_NULL_HANDLE || mWorldRoom.mImage != VK_NULL_HANDLE)
            writeLevelSet();
    }

    void GpuScene::Vk::resizePyramid(std::uint32_t width, std::uint32_t height)
    {
        if (mPyramid.mWidth == width && mPyramid.mHeight == height)
            return;
        const Vulkan::Device& device = *mDevice.mDevice;
        if (mPyramid.mImage != VK_NULL_HANDLE)
        {
            device.waitIdle();
            Vulkan::destroyViews(device, mPyramidViews);
            Vulkan::resetTarget(device, mPyramid);
        }
        mPyramidViews.clear();

        Vulkan::TargetOptions target;
        target.mFormat = VK_FORMAT_R32_SFLOAT;
        target.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        target.mWidth = width;
        target.mHeight = height;
        // The cull reads at most eight levels.
        target.mLevels = std::min<std::uint32_t>(
            sPyramidLevels, 1 + static_cast<std::uint32_t>(std::log2(std::max(width, height))));
        mPyramid = Vulkan::createTarget(device, target, "gpu depth pyramid");
        mPyramidFresh = true;
        mPyramidClear = false;

        for (std::uint32_t level = 0; level < mPyramid.mLevels; ++level)
        {
            const VkImageView view = Vulkan::createView(device, mPyramid.mImage, VK_IMAGE_VIEW_TYPE_2D, target.mFormat,
                { VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1 });
            device.setName(Vulkan::objectHandle(view), VK_OBJECT_TYPE_IMAGE_VIEW, "gpu pyramid level");
            mPyramidViews.push_back(view);
        }
        resizeAmbient(width, height);
        resizeWorldSoft(std::max(width * 2 / mSoftDivisor, 1u), std::max(height * 2 / mSoftDivisor, 1u));
        resizeBounce(width, height);
        writeLevelSet();
    }

    bool GpuScene::Vk::softFits(const Vulkan::ImageHandle& depth) const
    {
        return mWorldSoft.mWidth == std::max(depth.mWidth / mSoftDivisor, 1u)
            && mWorldSoft.mHeight == std::max(depth.mHeight / mSoftDivisor, 1u);
    }

    void GpuScene::Vk::writeLevelSet()
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        if (mLevelPool == VK_NULL_HANDLE)
        {
            const std::vector<VkDescriptorPoolSize>& sizes = mDevice.mLayouts->levelSizes();
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
            poolInfo.pPoolSizes = sizes.data();
            Vulkan::check(
                vkCreateDescriptorPool(device.handle(), &poolInfo, nullptr, &mLevelPool), "vkCreateDescriptorPool");
            device.setName(Vulkan::objectHandle(mLevelPool), VK_OBJECT_TYPE_DESCRIPTOR_POOL, "hiz level pool");

            const VkDescriptorSetLayout layout = mDevice.mLayouts->levels();
            VkDescriptorSetAllocateInfo allocateInfo{};
            allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            allocateInfo.descriptorPool = mLevelPool;
            allocateInfo.descriptorSetCount = 1;
            allocateInfo.pSetLayouts = &layout;
            Vulkan::check(
                vkAllocateDescriptorSets(device.handle(), &allocateInfo, &mLevelSet), "vkAllocateDescriptorSets");
        }

        // Slots past the chain repeat its last.
        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sHizLevels> levels{};
        for (std::uint32_t index = 0; index < levels.size() && !mPyramidViews.empty(); ++index)
        {
            levels[index].imageView = mPyramidViews[std::min<std::size_t>(index, mPyramidViews.size() - 1)];
            levels[index].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }

        std::vector<VkWriteDescriptorSet> writes;
        const auto write = [&](std::uint32_t binding, std::uint32_t count, const VkDescriptorImageInfo* images,
                               VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            writes.push_back(Vulkan::imageWrite(mLevelSet, binding, images, count, type));
        };
        if (!mPyramidViews.empty())
        {
            write(Vulkan::Bindings::sHizRead, static_cast<std::uint32_t>(levels.size()), levels.data(),
                VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
            write(Vulkan::Bindings::sHizWrite, static_cast<std::uint32_t>(levels.size()), levels.data());
        }

        const std::array occlusion{
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mAmbient.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mAmbientBlur.mView, VK_IMAGE_LAYOUT_GENERAL },
        };
        if (mAmbientBlur.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sAmbientRaw, 1, &occlusion[0]);
            write(Vulkan::Bindings::sAmbientBlur, 1, &occlusion[1]);
        }

        const std::array rooms{
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mWorldRoom.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mWorldFineRoom.mView, VK_IMAGE_LAYOUT_GENERAL },
        };
        if (mWorldRoom.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sWorldRoomWrite, 1, &rooms[0]);
            write(Vulkan::Bindings::sWorldFineRoomWrite, 1, &rooms[1]);
        }
        const VkDescriptorImageInfo bounds{ VK_NULL_HANDLE, mWorldBounds.mView, VK_IMAGE_LAYOUT_GENERAL };
        if (mWorldBounds.mImage != VK_NULL_HANDLE)
            write(Vulkan::Bindings::sWorldBoundsWrite, 1, &bounds);
        const VkDescriptorImageInfo bounce{ VK_NULL_HANDLE, mBounce.mView, VK_IMAGE_LAYOUT_GENERAL };
        if (mBounce.mImage != VK_NULL_HANDLE)
            write(Vulkan::Bindings::sBounceWrite, 1, &bounce);
        const VkDescriptorImageInfo rays{ VK_NULL_HANDLE, mBounceRays.mView, VK_IMAGE_LAYOUT_GENERAL };
        const VkDescriptorImageInfo swap{ VK_NULL_HANDLE, mBounceSwap.mView, VK_IMAGE_LAYOUT_GENERAL };
        if (mBounceRays.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sBounceRays, 1, &rays);
            write(Vulkan::Bindings::sBounceSwap, 1, &swap);
        }
        const std::array shares{
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mWorldSoft.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mWorldSoftBlur.mView, VK_IMAGE_LAYOUT_GENERAL },
        };
        if (mWorldSoft.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sWorldSoftWrite, 1, &shares[0]);
            write(Vulkan::Bindings::sWorldSoftBlurWrite, 1, &shares[1]);
        }

        // Only the fog passes read these.
        const std::array fog{
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mFogScatter.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mFogVolume.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mFogLight.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mFogSpread.mView, VK_IMAGE_LAYOUT_GENERAL },
        };
        if (mFogVolume.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sFogScatter, 1, &fog[0]);
            write(Vulkan::Bindings::sFogVolume, 1, &fog[1]);
        }
        if (mFogLight.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sFogLight, 1, &fog[2]);
            write(Vulkan::Bindings::sFogSpread, 1, &fog[3]);
        }
        const VkDescriptorImageInfo layerLight{ VK_NULL_HANDLE, mLayerLight.mView, VK_IMAGE_LAYOUT_GENERAL };
        if (mLayerLight.mImage != VK_NULL_HANDLE)
            write(Vulkan::Bindings::sLayerLightWrite, 1, &layerLight);
        const std::array slots{
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mSlotShares.mView, VK_IMAGE_LAYOUT_GENERAL },
            VkDescriptorImageInfo{ VK_NULL_HANDLE, mSlotExtra.mView, VK_IMAGE_LAYOUT_GENERAL },
        };
        if (mSlotShares.mImage != VK_NULL_HANDLE)
        {
            write(Vulkan::Bindings::sSlotSharesWrite, 1, &slots[0]);
            write(Vulkan::Bindings::sSlotExtraWrite, 1, &slots[1]);
        }
        vkUpdateDescriptorSets(device.handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    void GpuScene::Vk::resizeFog(const std::array<std::uint32_t, 3>& size)
    {
        const bool lit = mFogLight.mImage != VK_NULL_HANDLE;
        if (mFogSize == size && mFogVolume.mImage != VK_NULL_HANDLE && lit == mFogLightWanted)
            return;
        const Vulkan::Device& device = *mDevice.mDevice;
        device.waitIdle();
        Vulkan::resetTarget(device, mFogScatter);
        Vulkan::resetTarget(device, mFogVolume);
        Vulkan::resetTarget(device, mFogLight);
        Vulkan::resetTarget(device, mFogSpread);

        Vulkan::TargetOptions target;
        target.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        target.mType = VK_IMAGE_TYPE_3D;
        target.mWidth = size[0];
        target.mHeight = size[1];
        target.mDepth = size[2];
        target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        mFogScatter = Vulkan::createTarget(device, target, "gpu fog cells");
        target.mUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        mFogVolume = Vulkan::createTarget(device, target, "gpu fog volume");
        if (mFogLightWanted)
        {
            target.mUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            mFogLight = Vulkan::createTarget(device, target, "gpu fog light");
            mFogLightFresh = true;
            target.mWidth = (size[0] + sFogSpreadStep - 1) / sFogSpreadStep;
            target.mHeight = (size[1] + sFogSpreadStep - 1) / sFogSpreadStep;
            target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT;
            mFogSpread = Vulkan::createTarget(device, target, "gpu fog spread");
        }
        mFogSize = size;
        if (mFogNoise.mImage == VK_NULL_HANDLE)
        {
            const std::uint32_t side = Clockwork::fogNoiseSide();
            Vulkan::TargetOptions noise;
            noise.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
            noise.mType = VK_IMAGE_TYPE_3D;
            noise.mWidth = side;
            noise.mHeight = side;
            noise.mDepth = side;
            noise.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            mFogNoise = Vulkan::createTarget(device, noise, "gpu fog noise");
            mFogNoiseFresh = true;
            Log(Debug::Info) << "Fog noise: " << side << " texels a side";
            mSetStale = true;
        }
        writeLevelSet();
    }

    void GpuScene::Vk::createLayerLight()
    {
        if (mLayerLight.mImage != VK_NULL_HANDLE)
            return;
        const Vulkan::Device& device = *mDevice.mDevice;
        // Set 3 may be in flight.
        device.waitIdle();
        Vulkan::TargetOptions target;
        target.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        target.mType = VK_IMAGE_TYPE_3D;
        target.mWidth = sLayerLightSize[0];
        target.mHeight = sLayerLightSize[1];
        target.mDepth = sLayerLightSize[2];
        target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        mLayerLight = Vulkan::createTarget(device, target, "gpu layer light");
        writeLevelSet();

        // Until a fill, draws read it as no volume.
        VkClearColorValue unfilled{};
        unfilled.float32[3] = -1.f;
        clearFresh(device.commands(), mDevice.mRing->commands(), mLayerLight.mImage, unfilled);
    }

    void GpuScene::Vk::uploadFogNoise()
    {
        if (!std::exchange(mFogNoiseFresh, false))
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const std::uint32_t side = mFogNoise.mWidth;
        const std::vector<std::uint8_t> texels = Clockwork::makeFogNoise(side);
        const Vulkan::StagingAllocation staging = mDevice.mRing->allocate(texels.size(), 4);
        std::memcpy(staging.mMapped, texels.data(), texels.size());
        VkImageMemoryBarrier2 barrier = makeImageBarrier(mFogNoise.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        mDevice.mDevice->commands().barrier(commands, barrier);
        mDevice.mDevice->commands().copyBufferToImage(commands, staging.mBuffer, mFogNoise.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            Vulkan::bufferImageCopy(staging.mOffset, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {}, { side, side, side }));
        mUploadBytes += texels.size();
        barrier = makeImageBarrier(mFogNoise.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        mDevice.mDevice->commands().barrier(commands, barrier);
    }

    void GpuScene::setCloudCover(std::shared_ptr<const Clockwork::CloudTexels> texels)
    {
        if (mVk != nullptr)
            mVk->mCloudTexels = std::move(texels);
    }

    void GpuScene::Vk::uploadCloudCover()
    {
        const Clockwork::CloudTexels* const texels = mCloudTexels.get();
        const bool usable
            = texels != nullptr && texels->mSide == mCloudCover.mWidth && texels->mLevels == mCloudCover.mLevels;
        if (!mCloudFresh && (!usable || mCloudTexels == mCloudShown))
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        constexpr VkPipelineStageFlags2 readers = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
            | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        const VkImageLayout old
            = std::exchange(mCloudFresh, false) ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageSubresourceRange levels{ VK_IMAGE_ASPECT_COLOR_BIT, 0, mCloudCover.mLevels, 0, 1 };
        VkImageMemoryBarrier2 barrier
            = makeImageBarrier(mCloudCover.mImage, VK_IMAGE_ASPECT_COLOR_BIT, old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                readers, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        mDevice.mDevice->commands().barrier(commands, barrier);
        if (!usable)
        {
            // Zero cover leaves the sun whole.
            const VkClearColorValue zero{};
            vkCmdClearColorImage(commands, mCloudCover.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &levels);
        }
        else
        {
            const Vulkan::StagingAllocation staging = mDevice.mRing->allocate(texels->mBytes.size(), 4);
            std::memcpy(staging.mMapped, texels->mBytes.data(), texels->mBytes.size());
            std::vector<VkBufferImageCopy2> regions(texels->mLevels);
            VkDeviceSize offset = staging.mOffset;
            for (std::uint32_t level = 0; level < texels->mLevels; ++level)
            {
                const std::uint32_t side = std::max(texels->mSide >> level, 1u);
                regions[level] = Vulkan::bufferImageCopy(
                    offset, { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 }, {}, { side, side, 1 });
                offset += VkDeviceSize{ side } * side * 2;
            }
            mDevice.mDevice->commands().copyBufferToImage(
                commands, staging.mBuffer, mCloudCover.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions);
            mUploadBytes += texels->mBytes.size();
            mCloudShown = mCloudTexels;
        }
        barrier = makeImageBarrier(mCloudCover.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        mDevice.mDevice->commands().barrier(commands, barrier);
    }

    void GpuScene::Vk::prepareFogLight()
    {
        if (!std::exchange(mFogLightFresh, false) || mFogLight.mImage == VK_NULL_HANDLE)
            return;
        clearFresh(mDevice.mDevice->commands(), mDevice.mRing->commands(), mFogLight.mImage, {});
    }

    void GpuScene::Vk::prepareWorldSoft()
    {
        if (!std::exchange(mWorldSoftFresh, false) || mWorldSoftBlur.mImage == VK_NULL_HANDLE)
            return;
        clearFresh(mDevice.mDevice->commands(), mDevice.mRing->commands(), mWorldSoftBlur.mImage, {});
    }

    void GpuScene::Vk::prepareSlotShares()
    {
        if (!std::exchange(mSlotSharesFresh, false) || mSlotShares.mImage == VK_NULL_HANDLE)
            return;
        // Draws bind the shares in the pass's layout.
        const std::array open{
            makeImageBarrier(mSlotShares.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeImageBarrier(mSlotExtra.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        mDevice.mDevice->commands().barrier(mDevice.mRing->commands(), open);
    }

    void GpuScene::Vk::prepareBounce()
    {
        if (!std::exchange(mBounceFresh, false) || mBounce.mImage == VK_NULL_HANDLE)
            return;
        clearFresh(mDevice.mDevice->commands(), mDevice.mRing->commands(), mBounce.mImage, {});
    }

    void GpuScene::Vk::bindFog(bool lights, bool swept)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_COMPUTE, mDevice.mLayouts->pipeline(), 0, 1, &mComputeSet, 0, nullptr);
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_COMPUTE, mDevice.mLayouts->pipeline(), 3, 1, &mLevelSet, 0, nullptr);

        // The main view's sun, fog and cluster blocks.
        const std::array blocks{
            VkDescriptorBufferInfo{ mUniform.mBuffer, uniformBase(0) + sSunOffset, sWideBlockBytes },
            VkDescriptorBufferInfo{ mUniform.mBuffer, uniformBase(0) + sFogOffset, sBlockBytes },
            VkDescriptorBufferInfo{ mUniform.mBuffer, uniformBase(0) + sClusterOffset, sBlockBytes },
        };
        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sShadowCascades> cascades{};
        for (std::size_t cascade = 0; cascade < cascades.size(); ++cascade)
        {
            const bool drawn = mCascadeDepth[cascade] != VK_NULL_HANDLE;
            cascades[cascade].sampler = drawn ? mCascadeSampler : mShadowSampler;
            cascades[cascade].imageView = drawn ? mCascadeDepth[cascade] : mShadowMap.mView;
            cascades[cascade].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        const VkDescriptorImageInfo layerSun{ mSkySampler, swept ? mLayerLight.mView : mFogPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

        std::array<VkWriteDescriptorSet, 4 + Vulkan::Bindings::sShadowCascades> writes{};
        writes[0] = Vulkan::bufferWrite(
            VK_NULL_HANDLE, Vulkan::Bindings::sBlockSun, &blocks[0], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        writes[1] = Vulkan::bufferWrite(
            VK_NULL_HANDLE, Vulkan::Bindings::sBlockFog, &blocks[1], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        for (std::size_t cascade = 0; cascade < cascades.size(); ++cascade)
            writes[2 + cascade] = Vulkan::imageWrite(VK_NULL_HANDLE,
                Vulkan::Bindings::sFirstShadowMap + static_cast<std::uint32_t>(cascade), &cascades[cascade]);
        writes[2 + cascades.size()] = Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassFog, &layerSun);
        // Only the lit fill reads the clusters.
        writes.back() = Vulkan::bufferWrite(
            VK_NULL_HANDLE, Vulkan::Bindings::sBlockCluster, &blocks[2], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        bindPassWrites(std::span(writes).first(lights ? writes.size() : writes.size() - 1));
    }

    void GpuScene::Vk::bindPassWrites(std::span<VkWriteDescriptorSet> writes, VkPipelineBindPoint point)
    {
        mDevice.mLayouts->bindPass(*mDevice.mRing, mDevice.mRing->commands(), point, writes);
    }

    void GpuScene::Vk::bindDepth(const Vulkan::ImageHandle& depth)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_COMPUTE, mDevice.mLayouts->pipeline(), 3, 1, &mLevelSet, 0, nullptr);

        VkDescriptorImageInfo source{};
        source.sampler = mPyramidSampler;
        source.imageView = depth.mSampleView;
        source.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write = Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &source);
        bindPassWrites({ &write, 1 });
    }

    void GpuScene::Vk::bindLights(const Vulkan::ImageHandle& depth)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &mComputeSet, 0, nullptr);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 3, 1, &mLevelSet, 0, nullptr);
        // The depth and the main view's cluster and sun blocks.
        const VkDescriptorImageInfo source{ mPyramidSampler, depth.mSampleView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorBufferInfo cluster{ mUniform.mBuffer, uniformBase(0) + sClusterOffset, sBlockBytes };
        const VkDescriptorBufferInfo sunBlock{ mUniform.mBuffer, uniformBase(0) + sSunOffset, sWideBlockBytes };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &source),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockCluster, &cluster, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockSun, &sunBlock, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        bindPassWrites(writes);
    }

    void GpuScene::Vk::simulateRipples()
    {
        if (!mRippleWanted || !mRunnable[StageRippleBlob] || !mRunnable[StageRippleSimulate])
            return;
        if (mRipples[0].mImage == VK_NULL_HANDLE)
            createRipples();
        if (!mRippleStep.mStep)
            return;

        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();
        // Last frame's water read what this step rewrites.
        bufferBarrier(mDevice.mDevice->commands(), commands,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

        const VkDeviceSize offset = uniformBase(0) + sRippleOffset;
        std::memcpy(static_cast<std::byte*>(mUniform.mMapped) + offset, mRippleStep.mPositions.data(),
            mRippleStep.mCount * sizeof(osg::Vec4f));
        const VkDescriptorBufferInfo positions{ mUniform.mBuffer, offset, sRippleBytes };
        VkWriteDescriptorSet write = Vulkan::bufferWrite(
            VK_NULL_HANDLE, Vulkan::Bindings::sBlockFragment, &positions, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        bindPassWrites({ &write, 1 });

        const RippleParams params{ { mRippleStep.mOffset.x(), mRippleStep.mOffset.y() },
            static_cast<std::int32_t>(mRippleStep.mCount), mRippleStep.mTime };
        const std::uint32_t groups = mRipples[0].mWidth / sRippleGroup;
        mDevice.mRing->beginTimestamp("gpu.ripples");
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 3, 1, &mRippleSets[0], 0, nullptr);
        dispatch(StageRippleBlob, &params, sizeof(params), groups, groups);
        bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 3, 1, &mRippleSets[1], 0, nullptr);
        dispatch(StageRippleSimulate, nullptr, 0, groups, groups);
        mDevice.mRing->endTimestamp();
        bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    void GpuScene::Vk::createRipples()
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::TargetOptions target;
        target.mFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        target.mUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        target.mWidth = RipplesSurface::sRTTSize;
        target.mHeight = RipplesSurface::sRTTSize;
        mRipples[0] = Vulkan::createTarget(device, target, "gpu ripples");
        mRipples[1] = Vulkan::createTarget(device, target, "gpu ripples step");

        const std::array layouts{ mDevice.mLayouts->levels(), mDevice.mLayouts->levels() };
        std::vector<VkDescriptorPoolSize> sizes;
        Vulkan::addPoolSizes(sizes, mDevice.mLayouts->levelSizes(), static_cast<std::uint32_t>(layouts.size()));
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = static_cast<std::uint32_t>(layouts.size());
        poolInfo.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
        poolInfo.pPoolSizes = sizes.data();
        Vulkan::check(
            vkCreateDescriptorPool(device.handle(), &poolInfo, nullptr, &mRipplePool), "vkCreateDescriptorPool");
        device.setName(Vulkan::objectHandle(mRipplePool), VK_OBJECT_TYPE_DESCRIPTOR_POOL, "gpu ripple pool");
        VkDescriptorSetAllocateInfo allocateInfo{};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool = mRipplePool;
        allocateInfo.descriptorSetCount = static_cast<std::uint32_t>(layouts.size());
        allocateInfo.pSetLayouts = layouts.data();
        Vulkan::check(
            vkAllocateDescriptorSets(device.handle(), &allocateInfo, mRippleSets.data()), "vkAllocateDescriptorSets");

        // Each set reads one image and writes the other.
        std::array<std::array<VkDescriptorImageInfo, Vulkan::Bindings::sHizLevels>, 2> images{};
        for (std::size_t index = 0; index < images.size(); ++index)
            images[index].fill(VkDescriptorImageInfo{ VK_NULL_HANDLE, mRipples[index].mView, VK_IMAGE_LAYOUT_GENERAL });
        std::array<VkWriteDescriptorSet, 4> writes{};
        for (std::size_t index = 0; index < writes.size(); ++index)
        {
            const std::size_t set = index / 2;
            const bool reads = index % 2 == 0;
            writes[index]
                = Vulkan::imageWrite(mRippleSets[set], reads ? Vulkan::Bindings::sHizRead : Vulkan::Bindings::sHizWrite,
                    images[reads ? set : 1 - set].data(), Vulkan::Bindings::sHizLevels,
                    reads ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        }
        vkUpdateDescriptorSets(device.handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);

        // Both start flat; the first frame samples before a step.
        const VkCommandBuffer commands = mDevice.mRing->commands();
        std::array<VkImageMemoryBarrier2, 2> barriers{};
        for (std::size_t index = 0; index < barriers.size(); ++index)
            barriers[index] = makeImageBarrier(mRipples[index].mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        mDevice.mDevice->commands().barrier(commands, barriers);
        const VkClearColorValue rest{};
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        for (const Vulkan::ImageHandle& ripple : mRipples)
            vkCmdClearColorImage(commands, ripple.mImage, VK_IMAGE_LAYOUT_GENERAL, &rest, 1, &range);
        bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_CLEAR_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    void GpuScene::Vk::bindPass()
    {
        VkDescriptorImageInfo info{};
        info.sampler = mPyramidSampler;
        info.imageView = mPyramid.mView;
        info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write = Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassDepthPyramid, &info);
        bindPassWrites({ &write, 1 });
    }

    GpuScene::Vk::~Vk()
    {
        mReleases.clear();
        const Vulkan::Device& device = *mDevice.mDevice;
        device.waitIdle();
        // A helper may still compile first-use passes.
        if (mComputeBuilt.valid())
            mComputeBuilt.wait();
        for (const ComputeJob& job : mComputeJobs)
            if (job.mBuilt.value_or(VK_NULL_HANDLE) != VK_NULL_HANDLE)
                vkDestroyPipeline(device.handle(), *job.mBuilt, nullptr);
        if (mAmbientSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mAmbientSampler, nullptr);
        if (mPyramidSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mPyramidSampler, nullptr);
        if (mOrthoSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mOrthoSampler, nullptr);
        if (mSkySampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mSkySampler, nullptr);
        if (mFogNoiseSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mFogNoiseSampler, nullptr);
        if (mCloudSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mCloudSampler, nullptr);
        if (mShadowSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mShadowSampler, nullptr);
        if (mCascadeSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mCascadeSampler, nullptr);
        if (mRippleSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mRippleSampler, nullptr);
        if (mRipplePool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(device.handle(), mRipplePool, nullptr);
        for (const Vulkan::ImageHandle& ripple : mRipples)
            Vulkan::destroyTarget(device, ripple);
        Vulkan::destroyViews(device, mPyramidViews);
        if (mLevelPool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(device.handle(), mLevelPool, nullptr);
        for (const Vulkan::ImageHandle* target : { &mPyramid, &mAmbient, &mAmbientBlur, &mAmbientWhite, &mWorldRoom,
                 &mWorldFineRoom, &mWorldBounds, &mBounce, &mBounceRays, &mBounceSwap, &mWorldSoft, &mWorldSoftBlur,
                 &mWorldSoftPlaceholder, &mSlotShares, &mSlotExtra, &mFogScatter, &mFogVolume, &mFogLight, &mFogSpread,
                 &mFogPlaceholder, &mLayerLight, &mFogNoise, &mCloudCover, &mRipplePlaceholder, &mShadowMap,
                 &mLocalPlaceholder, &mHorizon.mAngles, &mHorizon.mFades, &mHorizon.mReaches, &mHorizon.mGround })
            Vulkan::destroyTarget(device, *target);
        if (mHorizon.mSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mHorizon.mSampler, nullptr);
        for (const VkPipeline pipeline : mPipelines)
            if (pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(device.handle(), pipeline, nullptr);
        if (mReasonPipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(device.handle(), mReasonPipeline, nullptr);
        for (const auto& [shape, pipeline] : mComposers)
            if (pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(device.handle(), pipeline, nullptr);
        for (const VkPipeline pipeline : mHeatPipelines)
            if (pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(device.handle(), pipeline, nullptr);
        if (mReflectionQueries != VK_NULL_HANDLE)
            vkDestroyQueryPool(device.handle(), mReflectionQueries, nullptr);
        for (Arena& arena : mSurfaceRegions)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mGlowRegions)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mReflectionSamples)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mWaterRects)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        if (mStamp != VK_NULL_HANDLE)
            vkDestroyPipeline(device.handle(), mStamp, nullptr);
        if (mBlockerMark != VK_NULL_HANDLE)
            vkDestroyPipeline(device.handle(), mBlockerMark, nullptr);
        mGraphics.reset();
        for (Arena* arena : { &mVertex, &mIndex, &mInstance, &mBatch, &mMaterial, &mOcclusion, &mSkinSource, &mOrder,
                 &mSkinGroup, &mSkinRange, &mSkinInfluence, &mSkinTask, &mSkinMatrix, &mRigRecord, &mRigBone,
                 &mPoseTask, &mPoseSource, &mParticles, &mParticleSteps, &mParticleViews, &mParticleBounds, &mRay,
                 &mRayTask, &mHit, &mCount, &mVisible, &mCommand, &mBucketSpan, &mDepthSpan, &mDepthBatch, &mView,
                 &mUniform, &mBucket, &mLightMask, &mLocalSlot, &mDynamicInstance, &mDynamicVisible, &mDynamicCommand,
                 &mActorTopology, &mCluster, &mPointLight, &mLightGrid, &mClusterIndex, &mLightCounter, &mSlotGrid,
                 &mCapsuleGrid, &mClusterBound, &mVoxelOccupancy, &mVoxelLight, &mGiAlbedo, &mActorBounce, &mBoundWork,
                 &mBouncePoints, &mGlowPoints, &mLayerSlots, &mReflectionLights.mPointLight,
                 &mReflectionLights.mLightGrid, &mReflectionLights.mClusterIndex, &mReflectionLights.mLightCounter })
            vmaDestroyBuffer(device.allocator(), arena->mBuffer, arena->mMemory);
        for (ReflectionLights& lights : mViewLights)
            for (Arena* arena :
                { &lights.mPointLight, &lights.mLightGrid, &lights.mClusterIndex, &lights.mLightCounter })
                vmaDestroyBuffer(device.allocator(), arena->mBuffer, arena->mMemory);
        for (Arena& arena : mPlacements)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mOrderedStreams)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        vmaDestroyBuffer(device.allocator(), mStreamWork.mBuffer, mStreamWork.mMemory);
        for (Arena& arena : mMutableVertices)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mMutableIndices)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mSunCounts)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mFogTally)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mFogCount)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mSlotOverflow)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mSlotOverflowCount)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (Arena& arena : mPointTally)
            vmaDestroyBuffer(device.allocator(), arena.mBuffer, arena.mMemory);
        for (ParticleFeedback& feedback : mParticleFeedback)
            vmaDestroyBuffer(device.allocator(), feedback.mReadback.mBuffer, feedback.mReadback.mMemory);
        for (Readback& readback : mReadback)
            Vulkan::destroyBuffer(device.allocator(), readback);
        Vulkan::destroyBuffer(device.allocator(), mPyramidRead);
        Vulkan::destroyBuffer(device.allocator(), mSlotGridRead);
        Vulkan::destroyBuffer(device.allocator(), mCaptureRead);
        for (TraceRead& read : mTraceReads)
            Vulkan::destroyBuffer(device.allocator(), read);
        for (const auto& [key, slot] : mSlots)
        {
            device.commands().destroyView(slot.mHandle.mView, nullptr);
            device.commands().removeImage(slot.mHandle.mImage);
            vmaDestroyImage(device.allocator(), slot.mHandle.mImage, slot.mHandle.mMemory);
        }
    }

    GpuScene::ParticleStorage::~ParticleStorage()
    {
        if (mBuffer != VK_NULL_HANDLE)
            vmaDestroyBuffer(mAllocator, mBuffer, mMemory);
        if (mReserved != nullptr)
        {
            mReserved->mBytes.fetch_sub(mBytes, std::memory_order_relaxed);
            mReserved->mCapacity.fetch_sub(mSimulation->getCapacity(), std::memory_order_relaxed);
        }
    }

    GpuScene::ParticleReadback::~ParticleReadback()
    {
        if (mReadback.mBuffer != VK_NULL_HANDLE)
            vmaDestroyBuffer(mAllocator, mReadback.mBuffer, mReadback.mMemory);
    }

    std::shared_ptr<GpuScene::ParticleStorage> GpuScene::reserveParticles(
        SceneUtil::ParticleSystem& system, const char** fallback)
    {
        const auto refuse = [fallback](const char* reason) {
            if (fallback != nullptr)
                *fallback = reason;
            return std::shared_ptr<ParticleStorage>();
        };
        const auto* nif = dynamic_cast<const NifOsg::ParticleSystem*>(&system);
        unsigned int count = 0;
        if (nif != nullptr && nif->getQuota() > 0)
        {
            count = static_cast<unsigned int>(nif->getQuota());
            if (const unsigned int hint = system.getEmissionCapacity(); hint != 0)
                count = std::min(count, hint);
        }
        else if (typeid(system) == typeid(SceneUtil::ParticleSystem))
            count = system.getEmissionCapacity();
        if (mVk == nullptr || !mVk->mRunnable[Vk::StageSimulate] || !mVk->mRunnable[Vk::StageParticleView]
            || !mVk->mRunnable[Vk::StageParticleBounds] || !mParticleSupported.load(std::memory_order_relaxed))
            return refuse("no particle compute stages");
        if (count == 0 || count > std::bit_floor(std::numeric_limits<unsigned int>::max()))
            return refuse("no particle capacity");
        if (system.getSimulation() != nullptr)
            return refuse("simulated elsewhere");
        if (system.getFreezeOnCull())
            return refuse("frozen while culled");
        mParticleBufferLimit = static_cast<std::size_t>(mVk->mStorageLimit);
        const VkDeviceSize stateBytes = static_cast<VkDeviceSize>(count) * sizeof(SceneUtil::ParticleState);
        const std::uint32_t orderCount = std::bit_ceil(count);
        const VkDeviceSize freeWords = (static_cast<VkDeviceSize>(count) + 1) & ~VkDeviceSize{ 1 };
        const VkDeviceSize slotWords = 4 + freeWords + static_cast<VkDeviceSize>(orderCount) * 2;
        const VkDeviceSize bytes = stateBytes + slotWords * sizeof(std::uint32_t);
        const Vulkan::VulkanCaps& caps = mVk->mDevice.mDevice->caps();
        mTextures->resolve(caps.mBudget, !caps.mDiscrete);
        const std::size_t limit = mTextures->mBudgetBytes / 8;
        const std::size_t used = mVk->mParticleBudget->mBytes.load(std::memory_order_relaxed);
        const std::size_t capacity = mVk->mParticleBudget->mCapacity.load(std::memory_order_relaxed);
        const VkDeviceSize outputLimit = mVk->mStorageLimit / (4 * SceneUtil::sBudgetVertexBytes);
        if (bytes > mVk->mStorageLimit || bytes / sizeof(std::uint32_t) > std::numeric_limits<std::uint32_t>::max()
            || capacity > outputLimit || count > outputLimit - capacity)
            return refuse("particle storage limit reached");
        const VkDeviceSize vertices = (static_cast<VkDeviceSize>(capacity) + count) * 4 * SceneUtil::sBudgetVertexBytes;
        if (limit != 0 && (bytes > limit - std::min(used, limit) || vertices > limit))
            return refuse("particle budget is full");
        auto storage = std::make_shared<ParticleStorage>();
        storage->mInitial.resize(count);
        storage->mInitialSlots.resize(slotWords);
        Vulkan::Device& device = *mVk->mDevice.mDevice;
        storage->mAllocator = device.allocator();
        const Vulkan::BufferOptions options{ .mBytes = bytes,
            .mUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .mMemory = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .mRequired = 0 };
        Vulkan::BufferHandle created;
        if (Vulkan::createBuffer(device, options, "particle state", created) != VK_SUCCESS)
            return refuse("particle allocation failed");
        storage->mBuffer = created.mBuffer;
        storage->mMemory = created.mMemory;
        storage->mAddress = Vulkan::bufferAddress(device, storage->mBuffer);
        if (storage->mAddress == 0)
            return refuse("particle allocation failed");
        const std::weak_ptr<ParticleStorage> weak = storage;
        const auto access = [life = mParticleLife, weak](bool handoff) -> SceneUtil::ParticleSnapshot {
            GpuScene* scene;
            {
                std::lock_guard<std::mutex> lock(life->mMutex);
                scene = life->mScene;
                if (scene == nullptr)
                    throw std::runtime_error("Particle reader is closed");
                ++life->mReaders;
            }
            struct Release
            {
                std::shared_ptr<ParticleLife> mLife;
                ~Release()
                {
                    std::lock_guard<std::mutex> lock(mLife->mMutex);
                    --mLife->mReaders;
                    mLife->mIdle.notify_all();
                }
            } release{ life };
            const auto held = weak.lock();
            if (held == nullptr)
                throw std::runtime_error("Particle storage is unavailable");
            if (held->mFinished.load(std::memory_order_acquire))
                throw std::runtime_error("Particle storage is retired");
            if (handoff)
            {
                scene->restoreParticles(held, true);
                return {};
            }
            auto request = scene->readParticles(held);
            if (request->mSnapshots.size() != 1)
                throw std::runtime_error("Particle storage is detached");
            return std::move(request->mSnapshots.front().mParticles);
        };
        SceneUtil::ParticleInitial initial{ storage->mInitial,
            std::span<std::uint32_t>(storage->mInitialSlots).subspan(4, count) };
        if (!system.startSimulation(
                initial, [access] { return access(false); }, [access] { access(true); }))
            return refuse("unsupported particles");
        std::memcpy(storage->mInitialSlots.data(), &initial.mSlots, sizeof(initial.mSlots));
        storage->mInitialSlots[2] = orderCount;
        const std::size_t orderBase = 4 + freeWords;
        for (std::uint32_t rank = 0; rank < orderCount; ++rank)
            storage->mInitialSlots[orderBase + static_cast<std::size_t>(rank) * 2 + 1]
                = rank < initial.mSlots.mUsed ? rank : std::numeric_limits<std::uint32_t>::max();
        storage->mSimulation = system.getSimulation();
        storage->mBytes = bytes;
        storage->mReserved = mVk->mParticleBudget;
        storage->mReserved->mBytes.fetch_add(bytes, std::memory_order_relaxed);
        storage->mReserved->mCapacity.fetch_add(count, std::memory_order_relaxed);
        return storage;
    }

    void GpuScene::simulateParticles(const std::vector<ParticleCommands>& commands)
    {
        if (commands.empty())
            return;
        Vk& vk = *mVk;
        struct alignas(16) Task
        {
            VkDeviceAddress mState;
            VkDeviceAddress mSteps;
            std::uint32_t mCapacity;
            std::uint32_t mFirst;
            std::uint32_t mCount;
            std::uint32_t mSlots;
        };
        static_assert(sizeof(Task) == 32);
        struct Params
        {
            VkDeviceAddress mTasks;
            std::uint32_t mMode;
            std::uint32_t mPadding = 0;
            VkDeviceAddress mSorted = 0;
        };
        static_assert(sizeof(Params) == 24);
        constexpr std::uint32_t groupSize = 128;
        constexpr std::uint32_t gridBlock = 512;
        constexpr std::uint32_t maxPackedCapacity = 0xffff;
        constexpr std::uint32_t minGridCapacity = 4096;
        constexpr std::uint32_t maxGridCapacity = 65535 * groupSize;
        const auto payloadCount = [](const SceneUtil::ParticleStep& step) -> std::size_t {
            switch (step.mAction)
            {
                case SceneUtil::ParticleAction::Color:
                    return step.mCount / 4 + (step.mCount % 4 != 0);
                case SceneUtil::ParticleAction::SpawnVertices:
                {
                    const std::uint32_t vertices = std::bit_cast<std::uint32_t>(step.mBoxMin.w());
                    return vertices / 13 + (vertices % 13 != 0);
                }
                case SceneUtil::ParticleAction::Wrap:
                case SceneUtil::ParticleAction::SpawnRain:
                    return 1;
                default:
                    return 0;
            }
        };
        const auto endsWithUpdate = [&](std::span<const SceneUtil::ParticleStep> rows) {
            for (std::size_t index = 0; index < rows.size();)
            {
                const std::size_t payload = payloadCount(rows[index]);
                if (payload >= rows.size() - index)
                    return false;
                const std::size_t next = index + payload + 1;
                if (next == rows.size())
                    return rows[index].mAction == SceneUtil::ParticleAction::Update;
                index = next;
            }
            return false;
        };
        std::vector<Task> tasks;
        tasks.reserve(commands.size() + 1);
        std::vector<SceneUtil::ParticleStep> steps;
        std::size_t gridTask = std::numeric_limits<std::size_t>::max();
        std::uint32_t gridCapacity = 0;
        // Each command owns distinct particle storage.
        for (const ParticleCommands& command : commands)
        {
            ParticleStorage& storage = *command.mStorage;
            if (!storage.mRecording)
            {
                vk.mParticlePending.push_back(command.mStorage);
                storage.mRecorded = storage.mExecuted;
                storage.mRecordedBirths = storage.mExecutedBirths;
                storage.mRecording = true;
                storage.mUploaded = false;
            }
            const std::uint64_t end = command.mBatch.mFirst + command.mBatch.mSteps.size();
            if (end <= storage.mRecorded)
                continue;
            assert(storage.mRecorded >= command.mBatch.mFirst);
            const std::uint64_t count = end - storage.mRecorded;
            const VkDeviceSize maxSteps = std::min<VkDeviceSize>(
                vk.mStorageLimit / sizeof(SceneUtil::ParticleStep), std::numeric_limits<std::uint32_t>::max());
            if (count > maxSteps - steps.size())
                throw std::runtime_error("Particle command allocation failed");
            const std::size_t offset = storage.mRecorded - command.mBatch.mFirst;
            const std::span<const SceneUtil::ParticleStep> rows = std::span(command.mBatch.mSteps).subspan(offset);
            const auto capacity = storage.mSimulation->getCapacity();
            if (rows.size() > 1 && capacity >= minGridCapacity && capacity <= maxGridCapacity && capacity > gridCapacity
                && endsWithUpdate(rows))
            {
                gridTask = tasks.size();
                gridCapacity = capacity;
            }
            tasks.push_back({ storage.mAddress, 0, capacity, static_cast<std::uint32_t>(steps.size()),
                static_cast<std::uint32_t>(count),
                static_cast<std::uint32_t>(
                    static_cast<VkDeviceSize>(capacity) * sizeof(SceneUtil::ParticleState) / 4) });
            steps.insert(steps.end(), rows.begin(), rows.end());
        }
        if (gridTask != std::numeric_limits<std::size_t>::max())
        {
            Task update = tasks[gridTask];
            --tasks[gridTask].mCount;
            update.mFirst += update.mCount - 1;
            update.mCount = 1;
            tasks.push_back(update);
        }
        const VkDeviceSize stepBytes = steps.size() * sizeof(SceneUtil::ParticleStep);
        if (tasks.size() > (vk.mStorageLimit - stepBytes) / sizeof(Task))
            throw std::runtime_error("Particle command allocation failed");
        const VkDeviceSize taskBytes = tasks.size() * sizeof(Task);
        // Sorted grid updates sort blocks across workgroups.
        const bool gridSorted = gridTask != std::numeric_limits<std::size_t>::max()
            && steps[tasks.back().mFirst].mCount != 0 && gridCapacity <= maxPackedCapacity
            && vk.mRunnable[Vk::StageSortParticles];
        const std::uint32_t gridBlocks = gridSorted ? (gridCapacity + gridBlock - 1) / gridBlock : 0;
        const VkDeviceSize sortBytes = static_cast<VkDeviceSize>(gridBlocks) * gridBlock * 2 * sizeof(std::uint32_t);
        if (!tasks.empty())
        {
            if (!vk.grow(vk.mParticleSteps, taskBytes + stepBytes + sortBytes))
                throw std::runtime_error("Particle command allocation failed");
            for (Task& task : tasks)
                task.mSteps = vk.mParticleSteps.mAddress + taskBytes;
        }
        vk.uploadBarrier();
        if (!tasks.empty())
        {
            vk.upload(vk.mParticleSteps, 0, tasks.data(), taskBytes);
            vk.upload(vk.mParticleSteps, taskBytes, steps.data(), stepBytes);
        }
        for (const ParticleCommands& command : commands)
        {
            ParticleStorage& storage = *command.mStorage;
            if (!storage.mInitialized && !storage.mUploaded)
            {
                Vk::Arena arena;
                arena.mBuffer = storage.mBuffer;
                arena.mCapacity = storage.mBytes;
                const VkDeviceSize stateBytes = storage.mInitial.size() * sizeof(SceneUtil::ParticleState);
                vk.upload(arena, 0, storage.mInitial.data(), stateBytes);
                vk.upload(arena, stateBytes, storage.mInitialSlots.data(),
                    storage.mInitialSlots.size() * sizeof(std::uint32_t));
                storage.mUploaded = true;
            }
        }
        vk.barrier();
        if (tasks.empty())
            return;
        constexpr std::size_t maxGroups = 65535;
        const std::size_t genericTasks
            = gridTask == std::numeric_limits<std::size_t>::max() ? tasks.size() : tasks.size() - 1;
        const VkDeviceAddress sorted = vk.mParticleSteps.mAddress + taskBytes + stepBytes;
        for (std::size_t first = 0; first < genericTasks; first += maxGroups)
        {
            const Params params{ vk.mParticleSteps.mAddress + first * sizeof(Task), 0 };
            const auto count = static_cast<std::uint32_t>(std::min(genericTasks - first, maxGroups));
            if (!vk.dispatch(Vk::StageSimulate, &params, sizeof(params), count, 1))
                throw std::runtime_error("Particle simulation dispatch failed");
        }
        if (gridTask != std::numeric_limits<std::size_t>::max())
        {
            vk.barrier();
            const VkDeviceAddress address = vk.mParticleSteps.mAddress + genericTasks * sizeof(Task);
            const Params update{ address, 1 };
            const std::uint32_t groups = (gridCapacity + groupSize - 1) / groupSize;
            if (!vk.dispatch(Vk::StageSimulate, &update, sizeof(update), groups, 1))
                throw std::runtime_error("Particle update dispatch failed");
            vk.barrier();
            // The last block-sort workgroup collects dead particles.
            const Params collect{ address, gridSorted ? 3u : 2u, 0, sorted };
            const Vk::Stage stage = gridSorted ? Vk::StageSortParticles : Vk::StageSimulate;
            if (!vk.dispatch(stage, &collect, sizeof(collect), gridBlocks + 1, 1))
                throw std::runtime_error("Particle collection dispatch failed");
            if (gridSorted)
            {
                vk.barrier();
                const Params place{ address, 4, 0, sorted };
                const std::uint32_t placed = (std::bit_ceil(gridCapacity) + groupSize - 1) / groupSize;
                if (!vk.dispatch(Vk::StageSortParticles, &place, sizeof(place), placed, 1))
                    throw std::runtime_error("Particle sort dispatch failed");
            }
        }
        for (const ParticleCommands& command : commands)
        {
            ParticleStorage& storage = *command.mStorage;
            const std::uint64_t end = command.mBatch.mFirst + command.mBatch.mSteps.size();
            if (end > storage.mRecorded)
            {
                assert(command.mBatch.mBirths >= storage.mRecordedBirths);
                storage.mRecorded = end;
                storage.mRecordedBirths = command.mBatch.mBirths;
            }
        }
        vk.barrier();
    }

    void GpuScene::Vk::expandParticleViews(
        std::span<const SceneUtil::ParticleView> views, std::span<ParticleTask> tasks)
    {
        // The tasks follow the views in one upload.
        const std::size_t viewBytes = views.size_bytes();
        std::vector<std::byte> table(viewBytes + tasks.size_bytes());
        if (!grow(mParticleViews, table.size()))
            throw std::runtime_error("Particle view allocation failed");
        std::uint32_t groups = 0;
        for (std::size_t index = 0; index < tasks.size(); ++index)
        {
            ParticleTask& task = tasks[index];
            const std::uint32_t detail = views[index].mDetail;
            const std::uint32_t quads = (task.mCapacity + detail - 1) / detail;
            task.mView = mParticleViews.mAddress + index * sizeof(SceneUtil::ParticleView);
            task.mFirstGroup = groups;
            task.mGroups = std::min((quads + 63) / 64, 65535u);
            groups += task.mGroups;
        }
        // The GPU reads the views as plain bytes.
        const void* const viewData = views.data();
        std::memcpy(table.data(), viewData, viewBytes);
        std::memcpy(table.data() + viewBytes, tasks.data(), tasks.size_bytes());
        upload(mParticleViews, 0, table.data(), table.size());
        barrier();
        mDevice.mRing->beginTimestamp("gpu.particle.views");
        struct Params
        {
            VkDeviceAddress mTasks;
            VkDeviceAddress mQuads;
            std::uint32_t mTaskCount;
            std::uint32_t mFirstGroup;
        };
        Params params{ mParticleViews.mAddress + viewBytes, mParticles.mAddress,
            static_cast<std::uint32_t>(tasks.size()), 0 };
        // One dispatch unless the groups pass the limit.
        while (params.mFirstGroup < groups)
        {
            const std::uint32_t count = std::min(groups - params.mFirstGroup, 65535u);
            if (!dispatch(StageParticleView, &params, sizeof(params), count, 1))
                throw std::runtime_error("Particle view dispatch failed");
            params.mFirstGroup += count;
        }
        barrier();
        mDevice.mRing->endTimestamp();
    }

    void GpuScene::recordParticleBounds(const std::vector<ParticleCommands>& commands, std::size_t slot)
    {
        if (std::none_of(commands.begin(), commands.end(),
                [](const ParticleCommands& command) { return command.mSystem != nullptr; }))
            return;
        Vk& vk = *mVk;
        vk.mDevice.mRing->beginTimestamp("gpu.particle.bounds");
        streamParticleBounds(commands, slot);
        vk.barrier();
        dispatchParticleBounds();
        bufferBarrier(vk.mDevice.mDevice->commands(), vk.mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
        copyParticleBounds();
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
    }

    bool GpuScene::streamParticleBounds(const std::vector<ParticleCommands>& commands, std::size_t slot)
    {
        Vk& vk = *mVk;
        std::vector<Vk::ParticleBound> records;
        records.reserve(commands.size());
        for (const ParticleCommands& command : commands)
            if (command.mSystem != nullptr)
                records.push_back({ command.mSystem, command.mStorage, command.mStorage->mRecorded,
                    command.mStorage->mRecordedBirths });
        if (records.empty())
            return false;
        // The tasks follow the results the readback copies.
        const VkDeviceSize bytes = records.size() * sizeof(osg::Vec4f) * 2;
        struct BoundsTask
        {
            VkDeviceAddress mStates;
            std::uint32_t mCapacity;
            std::uint32_t mPadding;
        };
        static_assert(sizeof(BoundsTask) == 16);
        std::vector<BoundsTask> tasks;
        tasks.reserve(records.size());
        for (const Vk::ParticleBound& record : records)
            tasks.push_back({ record.mStorage->mAddress, record.mStorage->mSimulation->getCapacity(), 0 });
        const VkDeviceSize taskBytes = tasks.size() * sizeof(BoundsTask);
        auto& feedback = vk.mParticleFeedback.at(slot);
        // This frame's copy rewrites every byte the slot reads.
        if (!vk.grow(vk.mParticleBounds, bytes + taskBytes) || !vk.grow(feedback.mReadback, bytes, 0, false))
            throw std::runtime_error("Particle bounds allocation failed");
        vk.upload(vk.mParticleBounds, bytes, tasks.data(), taskBytes);
        vk.mParticleBoundsRecorded = std::move(records);
        vk.mParticleBoundsSlot = slot;
        return true;
    }

    void GpuScene::dispatchParticleBounds()
    {
        Vk& vk = *mVk;
        struct Params
        {
            VkDeviceAddress mTasks;
            VkDeviceAddress mBounds;
            std::uint32_t mFirstTask;
            std::uint32_t mPadding;
        };
        const auto count = static_cast<std::uint32_t>(vk.mParticleBoundsRecorded.size());
        const VkDeviceAddress results = vk.mParticleBounds.mAddress;
        Params params{ results + count * sizeof(osg::Vec4f) * 2, results, 0, 0 };
        while (params.mFirstTask < count)
        {
            const std::uint32_t groups = std::min(count - params.mFirstTask, 65535u);
            if (!vk.dispatch(Vk::StageParticleBounds, &params, sizeof(params), groups, 1))
                throw std::runtime_error("Particle bounds dispatch failed");
            params.mFirstTask += groups;
        }
    }

    void GpuScene::copyParticleBounds()
    {
        Vk& vk = *mVk;
        vk.mDevice.mDevice->commands().copyBuffer(vk.mDevice.mRing->commands(), vk.mParticleBounds.mBuffer,
            vk.mParticleFeedback.at(vk.mParticleBoundsSlot.value()).mReadback.mBuffer,
            Vulkan::bufferCopy(0, 0, vk.mParticleBoundsRecorded.size() * sizeof(osg::Vec4f) * 2));
    }

    void GpuScene::readParticleBounds(std::size_t slot)
    {
        Vk& vk = *mVk;
        auto& feedback = vk.mParticleFeedback.at(slot);
        if (feedback.mValue == 0 || vk.mDevice.mRing->completed() < feedback.mValue)
            return;
        const auto* data = static_cast<const osg::Vec4f*>(feedback.mReadback.mMapped);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (std::size_t i = 0; i < feedback.mRecords.size(); ++i)
            {
                const auto& record = feedback.mRecords[i];
                const auto found = mParticleSystems.find(record.mSystem);
                if (found == mParticleSystems.end() || found->second.mStorage != record.mStorage)
                    continue;
                auto& result = found->second.mFeedback;
                if (result.mValid && result.mEnd >= record.mEnd)
                    continue;
                const osg::Vec4f& lower = data[i * 2];
                const osg::Vec4f& upper = data[i * 2 + 1];
                if (!std::isfinite(lower.w()) || lower.w() < 0.f || !std::isfinite(upper.w()) || upper.w() < lower.w()
                    || upper.w() > record.mStorage->mSimulation->getCapacity())
                    continue;
                osg::BoundingBox bounds;
                if (lower.w() != 0.f)
                {
                    bool finite = true;
                    for (unsigned int axis = 0; axis < 3; ++axis)
                        finite = finite && std::isfinite(lower[axis]) && std::isfinite(upper[axis]);
                    if (!finite)
                        continue;
                    bounds.set(lower.x(), lower.y(), lower.z(), upper.x(), upper.y(), upper.z());
                    if (!bounds.valid())
                        continue;
                }
                result = { bounds, record.mEnd, record.mBirths, static_cast<std::uint32_t>(lower.w()),
                    static_cast<std::uint32_t>(upper.w()), true, false };
            }
        }
        feedback.mRecords.clear();
        feedback.mValue = 0;
    }

    void GpuScene::applyParticleBounds(ParticleEntry& entry)
    {
        if (entry.mStorage == nullptr || !entry.mFeedback.mValid || entry.mFeedback.mApplied)
            return;
        entry.mSystem->setSimulationBounds(entry.mStorage->mSimulation, entry.mFeedback.mBounds, entry.mFeedback.mEnd,
            entry.mFeedback.mBirths, entry.mFeedback.mOccupied);
        entry.mFeedback.mApplied = true;
    }

    bool GpuScene::retireParticles(ParticleEntry& entry, bool force)
    {
        if (entry.mStorage == nullptr || (!force && (!entry.mFeedback.mValid || entry.mFeedback.mAlive != 0)))
            return false;
        std::lock_guard<std::mutex> lock(mParticleLife->mMutex);
        if (mParticleLife->mReaders != 0)
            return false;
        if (force)
            entry.mSystem->discardSimulation();
        else if (!entry.mSystem->retireSimulation(entry.mStorage->mSimulation, entry.mFeedback.mEnd))
            return false;
        entry.mStorage->mFinished.store(true, std::memory_order_release);
        return true;
    }

    void GpuScene::particlesSubmitted(std::uint64_t value)
    {
        if (mVk == nullptr)
            return;
        Vulkan::FrameRing* ring = mVk->mDevice.mRing;
        for (const auto& held : mVk->mParticlePending)
        {
            held->mExecuted = held->mRecorded;
            held->mExecutedBirths = held->mRecordedBirths;
            held->mInitialized = true;
            held->mInitial.clear();
            held->mInitialSlots.clear();
            held->mRecording = false;
            const auto end = held->mExecuted;
            ring->retire(
                [held, ring, end, value] {
                    if (ring->completed() >= value)
                        held->mSimulation->complete(end);
                },
                value);
        }
        mVk->mParticlePending.clear();
        if (mVk->mParticleBoundsSlot.has_value())
        {
            auto& feedback = mVk->mParticleFeedback[*mVk->mParticleBoundsSlot];
            feedback.mRecords = std::move(mVk->mParticleBoundsRecorded);
            feedback.mValue = value;
            mVk->mParticleBoundsSlot.reset();
        }
    }

    void GpuScene::discardParticles()
    {
        if (mVk == nullptr)
            return;
        for (const auto& held : mVk->mParticlePending)
            held->mRecording = false;
        mVk->mParticlePending.clear();
        mVk->mParticleBoundsRecorded.clear();
        mVk->mParticleBoundsSlot.reset();
    }

    void GpuScene::recordParticles(ParticleReadback& request)
    {
        Vk& vk = *mVk;
        assert(vk.mDevice.mRing->recording());
        std::size_t bytes = 0;
        for (const ParticleCommands& command : request.mCommands)
        {
            if (command.mStorage->mBytes > std::numeric_limits<std::size_t>::max() - bytes)
                throw std::runtime_error("Particle readback allocation failed");
            bytes += command.mStorage->mBytes;
        }
        request.mAllocator = vk.mDevice.mDevice->allocator();
        request.mReadback.mName = "particle readback";
        request.mReadback.mHost = true;
        request.mReadback.mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!vk.grow(request.mReadback, bytes))
            throw std::runtime_error("Particle readback allocation failed");
        simulateParticles(request.mCommands);
        bufferBarrier(vk.mDevice.mDevice->commands(), vk.mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
        VkDeviceSize offset = 0;
        for (const ParticleCommands& command : request.mCommands)
        {
            vk.mDevice.mDevice->commands().copyBuffer(vk.mDevice.mRing->commands(), command.mStorage->mBuffer,
                request.mReadback.mBuffer, Vulkan::bufferCopy(0, offset, command.mStorage->mBytes));
            offset += command.mStorage->mBytes;
        }
    }

    void GpuScene::finishParticles(ParticleReadback& request)
    {
        const auto* source = static_cast<const std::byte*>(request.mReadback.mMapped);
        std::vector<ParticleReadback::Snapshot> snapshots(request.mCommands.size());
        for (std::size_t i = 0; i < request.mCommands.size(); ++i)
        {
            const auto& storage = *request.mCommands[i].mStorage;
            const auto capacity = storage.mSimulation->getCapacity();
            const auto* states = reinterpret_cast<const SceneUtil::ParticleState*>(source);
            const auto* slots = reinterpret_cast<const std::uint32_t*>(
                source + static_cast<VkDeviceSize>(capacity) * sizeof(SceneUtil::ParticleState));
            const std::uint32_t used = slots[0];
            const std::uint32_t freeCount = slots[1];
            if (used > capacity || freeCount > used || slots[2] != std::bit_ceil(capacity))
                throw std::runtime_error("Invalid particle slots");
            std::vector<std::uint32_t> ranks(used, std::numeric_limits<std::uint32_t>::max());
            std::vector<bool> reusable(used);
            SceneUtil::ParticleSnapshot snapshot;
            snapshot.mStates.reserve(used);
            snapshot.mFree.reserve(freeCount);
            const std::size_t orderBase = 4 + ((static_cast<std::size_t>(capacity) + 1) & ~std::size_t{ 1 });
            for (std::uint32_t rank = 0; rank < used; ++rank)
            {
                const std::uint32_t slot = slots[orderBase + static_cast<std::size_t>(rank) * 2 + 1];
                if (slot >= used || ranks[slot] != std::numeric_limits<std::uint32_t>::max())
                    throw std::runtime_error("Invalid particle order");
                ranks[slot] = rank;
                snapshot.mStates.push_back(states[slot]);
            }
            for (std::uint32_t index = 0; index < freeCount; ++index)
            {
                const std::uint32_t slot = slots[4 + index];
                if (slot >= used || reusable[slot] || states[slot].mAngleAlive.w() > 0.f)
                    throw std::runtime_error("Invalid particle free slot");
                reusable[slot] = true;
                snapshot.mFree.push_back(ranks[slot]);
            }
            if (i < request.mSnapshots.size())
                snapshots[i].mSystem = request.mSnapshots[i].mSystem;
            snapshots[i].mParticles = std::move(snapshot);
            source += storage.mBytes;
        }
        request.mSnapshots.swap(snapshots);
    }

    std::shared_ptr<GpuScene::ParticleReadback> GpuScene::readParticles(const std::shared_ptr<ParticleStorage>& storage)
    {
        auto request = std::make_shared<ParticleReadback>();
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const auto& [system, entry] : mParticleSystems)
                if (entry.mStorage != nullptr && (storage == nullptr || entry.mStorage == storage))
                {
                    request->mCommands.push_back({ entry.mStorage, entry.mSystem->sealSimulation() });
                    request->mSnapshots.push_back({ entry.mSystem, {} });
                }
        }
        if (request->mCommands.empty())
            return request;
        if (mVk->mDevice.mDriver != nullptr && !mVk->mParticleDriverStopped)
            mVk->mDevice.mDriver->readParticles(*this, request);
        else
        {
            // Standalone renderers own their calling thread.
            Vulkan::FrameRing& ring = *mVk->mDevice.mRing;
            assert(!ring.recording() || mVk->mParticleDriverStopped);
            struct ParticleRollback
            {
                GpuScene& mScene;
                ~ParticleRollback() { mScene.discardParticles(); }
            } rollback{ *this };
            ring.begin(0);
            recordParticles(*request);
            const std::uint64_t value = ring.submit({}, {});
            particlesSubmitted(value);
            if (!ring.finish(value))
            {
                // Pending commands still write the readback buffer.
                ring.retire([request] {}, value);
                throw std::runtime_error("Vulkan device lost");
            }
            ring.waitAll();
            finishParticles(*request);
        }
        return request;
    }

    void GpuScene::releaseParticleDriver(const Clockwork::FrameDriver& driver)
    {
        if (mVk != nullptr && mVk->mDevice.mDriver == &driver)
            mVk->mParticleDriverStopped = true;
    }

    void GpuScene::restoreParticles()
    {
        closeParticleReader();
        if (mVk == nullptr)
            return;
        restoreParticles({});
    }

    void GpuScene::restoreParticles(const std::shared_ptr<ParticleStorage>& storage, bool deny)
    {
        const auto request = readParticles(storage);
        if (deny && request->mSnapshots.size() != 1)
            throw std::runtime_error("Particle storage is detached");
        std::lock_guard<std::mutex> lock(mMutex);
        for (std::size_t i = 0; i < request->mCommands.size(); ++i)
        {
            auto& snapshot = request->mSnapshots[i];
            const auto found = mParticleSystems.find(snapshot.mSystem.get());
            if (found == mParticleSystems.end() || found->second.mStorage != request->mCommands[i].mStorage)
            {
                if (deny)
                    throw std::runtime_error("Particle storage is detached");
                continue;
            }
            snapshot.mSystem->stopSimulation(snapshot.mParticles);
            found->second.mStorage.reset();
            if (deny)
            {
                found->second.mOutputDenied = true;
                found->second.mFeedback = {};
                // A recapture follows a handoff; no log line.
                if (found->second.mWeather)
                    found->second.mFallback = "handed to the CPU";
                for (auto& [key, view] : mViews)
                    if (view.mParticles != nullptr)
                        for (ParticleCapture& capture : *view.mParticles)
                            if (capture.mStorage == storage)
                                capture.mStorage.reset();
            }
        }
    }

    void GpuScene::attachDevice(const Clockwork::SceneDevice& device, bool cacheReady)
    {
        Clockwork::CompileScope::require("scene device");
        if (!cacheReady)
            mShaderManager.setSpirvCache(device.mCachePath);
        mVk = std::make_unique<Vk>(*this, device);
        // Depth-only draws dither fading statics with this.
        constexpr const char* fadeName = "compatibility/gpuscene_prepass.frag";
        const Shader::ShaderManager::DefineMap fadeDefines{ { "gpuInstanced", "1" } };
        if (const std::optional<std::string> source
            = mShaderManager.getUnifiedSource(fadeName, fadeDefines, osg::Shader::FRAGMENT))
        {
            std::optional<std::vector<std::uint32_t>> code
                = mShaderManager.compileSpirv(Shader::SpirvStage::Fragment, mVk->mDevice.mTarget, *source, fadeName);
            if (code.has_value())
                Clockwork::setFadeFragment(std::move(*code));
            else
                Log(Debug::Error) << "Fading statics have no depth shader";
        }
        mTextures->mDecodedBlocks = device.mImages->decodesBlocks();
        mSupported.store(mVk->mRunnable[Vk::StageCull] && mVk->mRunnable[Vk::StageCommands], std::memory_order_relaxed);
        mSkinSupported.store(mVk->mRunnable[Vk::StageSkin], std::memory_order_relaxed);
        mParticleSupported.store(mVk->mRunnable[Vk::StageParticles], std::memory_order_relaxed);
        mRaySupported.store(mVk->mRunnable[Vk::StageRay], std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mParticleLife->mMutex);
        if (!mDisconnected)
            mParticleLife->mScene = this;
    }

    void GpuScene::detachDevice(bool restore)
    {
        if (restore)
            restoreParticles();
        else
        {
            setEnabled(false, false);
            if (mVk != nullptr)
                mVk->mDevice.mRing->waitAll();
        }
        mViews.clear();
        decltype(mParticleSystems) particles;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            particles.swap(mParticleSystems);
        }
        if (!restore)
            for (auto& [system, entry] : particles)
                system->discardSimulation();
        particles.clear();
        mSupported.store(false, std::memory_order_relaxed);
        mRaySupported.store(false, std::memory_order_relaxed);
        mSkinSupported.store(false, std::memory_order_relaxed);
        mParticleSupported.store(false, std::memory_order_relaxed);
        if (mVk != nullptr && mVk->mRayBatch != nullptr)
        {
            const std::shared_ptr<RayBatch> batch = std::move(mVk->mRayBatch);
            finishRay(mRayState, *batch, nullptr, false);
        }
        mVk.reset();
        mTextures->mDecodedBlocks = false;
        mShaderManager.setSpirvCache({});
    }

    GpuScene::GpuView GpuScene::makeView(const ViewRecord& record) const
    {
        GpuView view{};
        for (std::size_t i = 0; i < record.mPlanes.size(); ++i)
            view.mPlanes[i] = record.mPlanes[i];
        view.mPixelSizeVector = record.mPixelSizeVector;
        view.mViewPoint = osg::Vec4f(record.mViewPoint, record.mLodScale);
        view.mParams.x() = record.mSmallFeaturePixelSize;
        view.mFade.x() = mFadeDistance.load(std::memory_order_relaxed);
        // Cached shadow faces keep what they drew; casters cast whole.
        const bool caster = record.mShadow || record.mWorldFace;
        view.mFade.y() = caster ? std::numeric_limits<float>::max() : fadeClock();
        // A switch leaves the last mode's children fading out.
        const unsigned int last = mLastNightDayMode.load(std::memory_order_relaxed);
        if (!caster && last != mNightDayMode.load(std::memory_order_relaxed))
        {
            const float since = fadeClock() - mNightDaySwitched.load(std::memory_order_relaxed);
            view.mFade.z() = static_cast<float>(last);
            view.mFade.w() = std::clamp(1.f - since / sFadeInSeconds, 0.f, 1.f);
        }
        view.mMeta[0] = static_cast<std::uint32_t>(record.mPlanes.size());
        view.mMeta[1] = record.mOcclusion ? 1u : 0u;
        view.mMeta[2] = mNightDayMode.load(std::memory_order_relaxed);
        view.mMeta[3] = record.mShadow ? 1u : 0u;
        for (int column = 0; column < 4; ++column)
        {
            view.mViewProj[column] = osg::Vec4f(record.mViewProj(column, 0), record.mViewProj(column, 1),
                record.mViewProj(column, 2), record.mViewProj(column, 3));
        }
        return view;
    }

    void GpuScene::Vk::publishCounts(const GpuScene& scene)
    {
        mState.mViews.clear();
        for (const auto& [key, record] : scene.mViews)
        {
            if (key.first != scene.mDispatchFrame || !record.mDispatched)
                continue;
            GpuState::View view;
            if (scene.mPrepassCamera == key.second)
                view.mRole = GpuState::Role::Main;
            else if (record.mCascade >= 0)
                view.mRole = GpuState::Role::Cascade;
            else if (record.mWorldFace)
                view.mRole = GpuState::Role::WorldFace;
            else if (record.mShadow)
                view.mRole = GpuState::Role::Slot;
            view.mCascade = record.mCascade;
            view.mChunks = static_cast<std::uint32_t>(record.mChunks.size());
            view.mPlaneCount = static_cast<std::uint32_t>(std::min(record.mPlanes.size(), view.mPlanes.size()));
            std::copy_n(record.mPlanes.begin(), view.mPlaneCount, view.mPlanes.begin());
            view.mOrigin = record.mOrigin;
            view.mDraws = scene.mPrepassCamera == key.second ? mDraws : 0;
            if (record.mViewIndex < mDynamicViews.size())
            {
                view.mDynamic = mDynamicViews[record.mViewIndex].first;
                view.mDynamicCommands = mDynamicViews[record.mViewIndex].second;
            }
            const std::size_t first = std::size_t{ record.mViewIndex } * mCountBatches;
            for (std::size_t batch = 0; batch < mCountBatches && first + batch < mCounts.size(); ++batch)
            {
                const std::uint32_t count = mCounts[first + batch];
                view.mVisible += count;
                const bool ordered = !mOrderFree[record.mViewIndex] && batch < scene.mBatches.size()
                    && scene.mBatches[batch].mBucket < scene.mBuckets.size()
                    && scene.mBuckets[scene.mBatches[batch].mBucket].mOrder != BinOrder::State;
                view.mCommands += ordered ? count : static_cast<std::uint32_t>(count != 0);
                view.mOrdered += ordered ? count : 0;
            }
            // Cull order, as the reason columns are.
            if (mState.mViews.size() <= record.mViewIndex)
                mState.mViews.resize(record.mViewIndex + 1);
            mState.mViews[record.mViewIndex] = view;
        }

        mState.mOcclusion.mSeeded = mOccluded[0];
        mState.mOcclusion.mTested = mOccluded[1];
        mState.mOcclusion.mHidden = mOccluded[2];
        for (std::size_t cascade = 0; cascade < Vulkan::Bindings::sShadowCascades; ++cascade)
        {
            mState.mOcclusion.mCastersTested[cascade] = mOccluded[3 + cascade];
            mState.mOcclusion.mCastersHidden[cascade] = mOccluded[3 + Vulkan::Bindings::sShadowCascades + cascade];
        }
    }

    void GpuScene::Vk::publish(GpuScene& scene)
    {
        const std::lock_guard<std::mutex> lock(scene.mMutex);
        mState.mArenas.clear();
        for (const Arena* arena :
            { &mVertex, &mIndex, &mInstance, &mBatch, &mMaterial, &mOcclusion, &mSkinSource, &mOrder, &mSkinGroup,
                &mSkinRange, &mSkinInfluence, &mSkinTask, &mSkinMatrix, &mRigRecord, &mRigBone, &mPoseTask,
                &mPoseSource, &mParticles, &mParticleSteps, &mParticleViews, &mParticleBounds, &mRay, &mRayTask, &mHit,
                &mCount, &mVisible, &mCommand, &mView, &mDynamicInstance, &mDynamicVisible, &mDynamicCommand,
                &mActorTopology, &mCluster, &mPointLight, &mLightGrid, &mClusterIndex, &mLightCounter, &mSlotGrid,
                &mCapsuleGrid, &mClusterBound, &mActorBounce, &mBouncePoints, &mBoundWork })
            mState.mArenas.push_back(GpuState::Arena{ arena->mName, arena->mCapacity });
        for (const Arena& arena : mPlacements)
            mState.mArenas.push_back(GpuState::Arena{ arena.mName, arena.mCapacity });
        for (const Arena& arena : mMutableVertices)
            mState.mArenas.push_back(GpuState::Arena{ arena.mName, arena.mCapacity });
        for (const Arena& arena : mMutableIndices)
            mState.mArenas.push_back(GpuState::Arena{ arena.mName, arena.mCapacity });
        for (const ParticleFeedback& feedback : mParticleFeedback)
            mState.mArenas.push_back(GpuState::Arena{ feedback.mReadback.mName, feedback.mReadback.mCapacity });

        mState.mArenas.push_back(
            GpuState::Arena{ "gpu particle state", mParticleBudget->mBytes.load(std::memory_order_relaxed) });
        publishCounts(scene);

        mState.mRetired.clear();
        for (const Retired& retired : mRetired)
        {
            if (!mState.mRetired.empty() && mState.mRetired.back().mValue == retired.mValue)
                ++mState.mRetired.back().mCount;
            else
                mState.mRetired.push_back(GpuState::Retired{ retired.mValue, 1 });
        }

        mState.mKinds = mDynamicKinds;
        mState.mProducers = mDynamicProducers;
        mState.mBatches = mBatchCount;
        mState.mPointLights = mPointLightCount;
        mState.mTextures = mSlots.size();
        mState.mTextureEvictions = mEvictions;
        mState.mUploadBytes = mUploadBytes;
        mState.mStagingHigh = mStagingHigh;
        const std::uint64_t pooled = mDevice.mLayouts->pooledSets();
        mState.mPooledSets = pooled - std::exchange(mPooledSeen, pooled);
        mState.mStagedBytes = mDevice.mImages->stagedBytes();
        mState.mPipelines = mPipelineCount;
        mState.mCompiles = mCompiles;
        mState.mPipelinesDrawn = mGraphics->size();
        mState.mSkippedOrdered = mSkippedOrdered;
        mState.mSkippedProgram = mSkippedProgram;
        mState.mPipelineRecords.clear();
        // Captures describe the drawn state, not the prepared one.
        for (const Clockwork::PipelineRecord& record : mGraphics->records())
            if (!mFlipPrograms.contains(record.mProgram))
                mState.mPipelineRecords.push_back(GpuState::Pipeline{ record.mProgram, record.mBuildMicroseconds });
        mState.mTimeline = mDevice.mRing->completed();
        mState.mOcclusion.mEnabled = scene.mOcclusionEnabled;
        mState.mOcclusion.mWidth = mPyramid.mWidth;
        mState.mOcclusion.mHeight = mPyramid.mHeight;
        mState.mOcclusion.mLevels = mPyramid.mLevels;
        mState.mOcclusion.mOccluderPixels = sOccluderPixelSize;
    }

    GpuState GpuScene::state() const
    {
        if (mVk == nullptr)
            return {};
        std::vector<GpuState::Weather> weather = weatherParticles();
        const std::lock_guard<std::mutex> lock(mMutex);
        GpuState state = mVk->mState;
        state.mWeather = std::move(weather);
        for (const Textures::Proxy& proxy : mTextures->mProxies)
        {
            if (proxy.mImage == nullptr)
                continue;
            if (state.mTiers.size() <= proxy.mCurrent)
                state.mTiers.resize(proxy.mCurrent + 1);
            ++state.mTiers[proxy.mCurrent];
        }
        state.mInstances = mInstances.mUsed;
        state.mInstanceExtent = mInstances.mExtent;
        for (const Chunk& chunk : mChunks)
        {
            if (chunk.mGeneration == 0)
                continue;
            ++state.mChunks;
            state.mKinds[static_cast<std::size_t>(GpuKind::Static)] += chunk.mInstanceCount;
            state.mProducers[static_cast<std::size_t>(chunk.mProducer)] += chunk.mInstanceCount;
        }
        state.mMeshes = mMeshIds.size() + mReorderedIds.size() + mWideIds.size();
        state.mBuckets = mBuckets.size();
        state.mLiveBuckets = mBuckets.size() - mFreeBuckets.size();
        state.mMainParticles = mMainParticles;
        state.mMaterials = mActiveMaterials.size();
        state.mTextureBytes = mTextures->mProxyBytes + mTextures->mPendingBytes;
        state.mTextureBudget = mTextures->mBudgetBytes;
        state.mMeshBytes = mVertices.mUsed * sizeof(GpuVertex);
        state.mMeshBudget = mMeshBudgetBytes;
        state.mMeshEvictions = mMeshEvictions;
        state.mMeshRefusals = mMeshRefusals;
        const ViewBytes viewBytes = viewBytesLocked();
        state.mViewCpuBytes = viewBytes.mTotal;
        state.mSealedFrameCpuBytes = viewBytes.mSealed;
        state.mMaterialFrameCpuBytes = viewBytes.mMaterial;
        state.mCaptureBatchCount = viewBytes.mCaptureBatches;
        state.mCaptureBatchCapacity = viewBytes.mCaptureCapacity;
        state.mCaptureEntryCapacity = viewBytes.mCaptureEntries;
        return state;
    }

    std::uint64_t GpuScene::Vk::pending() const
    {
        return mDevice.mRing->submitted() + 1;
    }

    bool GpuScene::Vk::grow(Arena& arena, VkDeviceSize required, VkDeviceSize limit, bool preserve)
    {
        if (arena.mBuffer != VK_NULL_HANDLE && required <= arena.mCapacity)
            return true;
        if ((arena.mUsage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) != 0)
            limit = limit == 0 ? mStorageLimit : std::min(limit, mStorageLimit);
        if (limit != 0 && required > limit)
            return false;
        VkDeviceSize capacity = nextCapacity(arena.mCapacity, required);
        if (limit != 0)
            capacity = std::min(capacity, limit);

        // Mapped writes and reads then need no flush.
        const Vulkan::BufferOptions options{ .mBytes = capacity,
            .mUsage = arena.mUsage,
            .mHost = arena.mHost ? Vulkan::HostAccess::Random : Vulkan::HostAccess::None,
            .mMemory = arena.mHost ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .mRequired = arena.mHost ? VkMemoryPropertyFlags{ VK_MEMORY_PROPERTY_HOST_COHERENT_BIT } : 0u };
        Vulkan::BufferHandle created;
        const Vulkan::Device& device = *mDevice.mDevice;
        {
            const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Allocation, arena.mName, capacity);
            if (Vulkan::createBuffer(device, options, arena.mName, created) != VK_SUCCESS)
                return false;
        }
        const VkDeviceAddress address = (arena.mUsage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0
            ? Vulkan::bufferAddress(device, created.mBuffer)
            : 0;

        if (arena.mBuffer != VK_NULL_HANDLE)
        {
            if (preserve)
            {
                const VkCommandBuffer commands = mDevice.mRing->commands();
                bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                mDevice.mDevice->commands().copyBuffer(
                    commands, arena.mBuffer, created.mBuffer, Vulkan::bufferCopy(0, 0, arena.mCapacity));
                bufferBarrier(mDevice.mDevice->commands(), commands, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            }

            Vulkan::retireBuffer(*mDevice.mRing, device.allocator(), { arena.mBuffer, arena.mMemory }, pending());
        }
        arena.mBuffer = created.mBuffer;
        arena.mMemory = created.mMemory;
        arena.mMapped = created.mMapped;
        arena.mCapacity = capacity;
        arena.mAddress = address;
        mSetStale = true;
        return true;
    }

    void GpuScene::Vk::upload(Arena& arena, VkDeviceSize offset, const void* data, std::size_t bytes)
    {
        if (bytes == 0 || arena.mBuffer == VK_NULL_HANDLE || offset + bytes > arena.mCapacity)
            return;
        const Vulkan::StagingAllocation staging = mDevice.mRing->allocate(bytes, 16);
        std::memcpy(staging.mMapped, data, bytes);
        mUploadBytes += bytes;

        mDevice.mDevice->commands().copyBuffer(mDevice.mRing->commands(), staging.mBuffer, arena.mBuffer,
            Vulkan::bufferCopy(staging.mOffset, offset, bytes));
    }

    VkDeviceSize GpuScene::Vk::stream(Arena& arena, const void* data, std::size_t bytes)
    {
        const std::size_t wanted = std::max<std::size_t>(bytes, 4);
        if (!grow(arena, wanted))
            return 0;
        upload(arena, 0, data, bytes);
        return wanted;
    }

    void GpuScene::Vk::zero(Arena& arena, VkDeviceSize offset, VkDeviceSize bytes)
    {
        if (arena.mBuffer == VK_NULL_HANDLE || bytes == 0 || offset >= arena.mCapacity)
            return;
        vkCmdFillBuffer(mDevice.mRing->commands(), arena.mBuffer, offset, std::min(bytes, arena.mCapacity - offset), 0);
    }

    void GpuScene::Vk::emptyAlbedo()
    {
        if (!std::exchange(mAlbedoFresh, false) || mGiAlbedo.mBuffer == VK_NULL_HANDLE)
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        albedoBarrier(mDevice.mDevice->commands(), commands);
        constexpr std::uint32_t empty = 0xffffffffu;
        vkCmdFillBuffer(commands, mGiAlbedo.mBuffer, 0, VK_WHOLE_SIZE, empty);
        albedoBarrier(mDevice.mDevice->commands(), commands);
    }

    void GpuScene::Vk::drawBarrier()
    {
        bufferBarrier(mDevice.mDevice->commands(), mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT
                | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT
                | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT);
    }

    void GpuScene::Vk::cullBarrier()
    {
        bufferBarrier(mDevice.mDevice->commands(), mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT
                | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT
                | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT
                | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT
                | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    }

    void GpuScene::Vk::packCommands(std::uint32_t views)
    {
        mPackCurrent = false;
        if (!mPacks || mBucketCount == 0 || views == 0 || mBucketSpan.mAddress == 0)
            return;
        struct Params
        {
            VkDeviceAddress mCommands;
            VkDeviceAddress mSpans;
            std::uint32_t mCommandCount;
            std::uint32_t mCompactCommand;
            std::uint32_t mGateCommand;
            std::uint32_t mBucketCount;
            std::uint32_t mMainView;
            std::uint32_t mSourceCommand;
        };
        static_assert(sizeof(Params) == 40);
        mPackMainView = mTally.mMainView;
        // Gate row one belongs to view zero.
        const Params params{ mCommand.mAddress, mBucketSpan.mAddress, mCommandCount, mCompactCommand,
            mGateCommand + mBucketCount, mBucketCount, mPackMainView, 0 };
        barrier();
        dispatch(StageCompact, &params, sizeof(params), mBucketCount, views);
        // Split views pack their fade commands too.
        if (mSplitViews != 0)
        {
            const Params fades{ mCommand.mAddress, mBucketSpan.mAddress, mCommandCount, mFadeCompact, mFadeGate,
                mBucketCount, ~0u, mFadeCommand };
            dispatch(StageCompact, &fades, sizeof(fades), mBucketCount, views);
        }
        packSlabs();
        mPackCurrent = true;
    }

    void GpuScene::Vk::sortSlabs(std::uint32_t chunkCount)
    {
        mSlabsSorted = false;
        mSlabsPacked = false;
        if (mSlabView == ~0u || !slabsReady() || mDepthBatchCount == 0 || mDepthBucketCount == 0
            || mDepthBatch.mAddress == 0 || mDepthSpan.mAddress == 0)
            return;
        // gpuscene_slabs.comp's push block.
        struct SlabParams
        {
            osg::Vec4f mDepthAxis;
            VkDeviceAddress mDepthBatches;
            VkDeviceAddress mSlabKeys;
            std::uint32_t mRegion;
            std::uint32_t mChunkCount;
            std::uint32_t mSlotCount;
            std::uint32_t mBatchCount;
            std::uint32_t mCommandCount;
            std::uint32_t mSlabVisible;
            std::uint32_t mSlabCommand;
            std::uint32_t mSlabGate;
            std::uint32_t mBucketCount;
            std::uint32_t mSlabCount;
            float mSlabNear;
            float mSlabScale;
        };
        static_assert(offsetof(SlabParams, mDepthBatches) == 16 && sizeof(SlabParams) <= Vulkan::sPushBlockBytes);
        const SlabParams slabs{ mSlabAxis, mDepthBatch.mAddress, slabKeys(), mSlabView, chunkCount, mSlotCount,
            mBatchCount, mDepthCommandCount, mSlabVisible, mSlabCommand, mSlabGate, mDepthBucketCount, sSlabs,
            mSlabNear, mSlabScale };
        dispatch(StageSlabs, &slabs, sizeof(slabs), mDepthBatchCount, 1);
        mSlabsSorted = true;
    }

    void GpuScene::Vk::packSlabs()
    {
        if (!mSlabsSorted || mSlabsPacked)
            return;
        static_assert(sizeof(PackParams) <= Vulkan::sPushBlockBytes);
        const PackParams pack{ mCommand.mAddress, mDepthSpan.mAddress, slabKeys(), mDepthCommandCount, mSlabCompact,
            mSlabGate, mDepthBucketCount, mSlabCommand };
        dispatch(StageSlabPack, &pack, sizeof(pack), mDepthBucketCount, sSlabs);
        mSlabsPacked = true;
    }

    void GpuScene::Vk::resolveBarrier()
    {
        bufferBarrier(mDevice.mDevice->commands(), mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }

    void GpuScene::Vk::uploadBarrier()
    {
        bufferBarrier(mDevice.mDevice->commands(), mDevice.mRing->commands(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }

    void GpuScene::Vk::barrier()
    {
        bufferBarrier(mDevice.mDevice->commands(), mDevice.mRing->commands(),
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT
                | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT
                | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    }

    bool GpuScene::Vk::resizeViews(std::uint32_t views, std::uint32_t instances, std::uint32_t ordered, bool tables)
    {
        const std::uint32_t capacity = std::max({ views, mViewCapacity, 8u });
        mFadeCountOffset = capacity * mBatchCount;
        mVisibilityOffset = 2 * capacity * mBatchCount;
        mOrderedVisible = capacity * mSlotCount;
        mOrderedCommand = capacity * mCommandCount;
        mSplitCommand = mOrderedCommand + ordered;
        mSeedCommand = mSplitCommand + mCommandCount;
        mGateCommand = mSeedCommand + mCommandCount;
        const VkDeviceSize visibility = ordered == 0 ? 0 : VkDeviceSize{ capacity } * instances;
        const VkDeviceSize occlusion = VkDeviceSize{ mVisibilityOffset } + visibility;
        mOcclusionOffset = static_cast<std::uint32_t>(occlusion);
        const VkDeviceSize counted = occlusion + sOcclusionWords;
        // A captured frame adds rows, then a reason per view.
        const VkDeviceSize captured = tables ? VkDeviceSize{ instances } * (sCaptureRowWords + capacity) : 0;
        mCaptureOffset = tables ? static_cast<std::uint32_t>(counted) : 0;
        // The slab view sorts into one more slot range.
        const bool slabs = mSlabView != ~0u;
        mSlabVisible = mOrderedVisible + ordered;
        const VkDeviceSize slabSlots = slabs ? mSlotCount : 0;
        bool grown
            = grow(mVisible, (VkDeviceSize{ mOrderedVisible } + ordered + slabSlots) * sizeof(std::uint32_t) + 4);
        grown = grow(mCount, (counted + captured) * sizeof(std::uint32_t) + 4) && grown;
        const VkDeviceSize gates = VkDeviceSize{ capacity + 1 } * mBucketCount;
        mCompactCommand = static_cast<std::uint32_t>(mGateCommand + gates);
        const std::uint32_t perView = capacity * mCommandCount;
        mFadeCommand = mCompactCommand + perView;
        mFadeCompact = mFadeCommand + perView;
        mFadeGate = mFadeCompact + perView;
        mSlabCommand = mFadeGate + capacity * mBucketCount;
        mSlabCompact = mSlabCommand + sSlabs * mDepthCommandCount;
        mSlabGate = mSlabCompact + sSlabs * mDepthCommandCount;
        mSlabKey = mSlabGate + sSlabs * mDepthBucketCount;
        // Keys are words; five fill one command.
        const VkDeviceSize keys = (VkDeviceSize{ sSlabs } * mDepthCommandCount + 4) / 5;
        const VkDeviceSize commands = slabs ? VkDeviceSize{ mSlabKey } + keys : VkDeviceSize{ mSlabCommand };
        grown = grow(mCommand, commands * sizeof(GpuCommand) + 4) && grown;
        if (!grown)
            return false;
        mViewCapacity = capacity;
        return true;
    }

    VkDescriptorSet GpuScene::Vk::writeFrameSet(const Arena& instances, const Arena& skin, const char* name,
        std::size_t drawView, std::optional<std::uint32_t> view)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        const VkDescriptorSet set = mDevice.mRing->allocateSet(mDevice.mLayouts->frame());
        device.setName(Vulkan::objectHandle(set), VK_OBJECT_TYPE_DESCRIPTOR_SET, name);

        // A view with its own grid lights from it.
        const ReflectionLights* own = nullptr;
        if (drawView == Clockwork::sReflectionView && mReflectionLights.mReady)
            own = &mReflectionLights;
        else if (drawView >= Clockwork::sOnDemandViewBase
            && mViewLights[drawView - Clockwork::sOnDemandViewBase].mReady)
            own = &mViewLights[drawView - Clockwork::sOnDemandViewBase];
        const std::uint32_t lightView = own != nullptr ? own->mView : mLightView;
        const LightSlice slice = lightView < mLightSlices.size() ? mLightSlices[lightView] : LightSlice{};
        const Arena& pointLight = own != nullptr ? own->mPointLight : mPointLight;
        const Arena& lightGrid = own != nullptr ? own->mLightGrid : mLightGrid;
        const Arena& lightIndex = own != nullptr ? own->mClusterIndex : mClusterIndex;
        const Arena& lightCounter = own != nullptr ? own->mLightCounter : mLightCounter;
        const std::array<std::pair<std::uint32_t, const Arena*>, 15> bound{ {
            { Vulkan::Bindings::sInstances, &instances },
            { Vulkan::Bindings::sBatches, &mBatch },
            { Vulkan::Bindings::sCounts, &mCount },
            { Vulkan::Bindings::sVisible, &mVisible },
            { Vulkan::Bindings::sCommands, &mCommand },
            { Vulkan::Bindings::sMaterials, &mMaterial },
            { Vulkan::Bindings::sViews, &mView },
            { Vulkan::Bindings::sOcclusion, &mOcclusion },
            { Vulkan::Bindings::sSkinSource, &skin },
            { Vulkan::Bindings::sOrdered, &mOrder },
            { Vulkan::Bindings::sSkinGroups, &mSkinGroup },
            { Vulkan::Bindings::sTasks, &mSkinTask },
            { Vulkan::Bindings::sSkinMatrices, &mSkinMatrix },
            { Vulkan::Bindings::sSkinRanges, &mSkinRange },
            { Vulkan::Bindings::sSkinInfluences, &mSkinInfluence },
        } };

        std::vector<VkDescriptorBufferInfo> buffers;
        std::vector<VkWriteDescriptorSet> writes;
        buffers.reserve(bound.size() + 12);
        writes.reserve(bound.size() + 16);
        // Draws bind one view, dispatches bind all.
        const Arena& placements = mPlacements[mPlacementIndex % mPlacements.size()];
        if (placements.mBuffer != VK_NULL_HANDLE)
        {
            const VkDeviceSize span = VkDeviceSize{ mPlacementStride } * sizeof(GpuPlacement);
            const VkDeviceSize offset = view.has_value() ? VkDeviceSize{ *view } * span : 0;
            const VkDeviceSize bytes = view.has_value() && offset + span <= placements.mCapacity
                ? span
                : placements.mCapacity - std::min(offset, placements.mCapacity);
            buffers.push_back(VkDescriptorBufferInfo{ placements.mBuffer, offset, std::max<VkDeviceSize>(bytes, 1) });
            writes.push_back(Vulkan::bufferWrite(set, Vulkan::Bindings::sPlacements, nullptr));
        }
        for (const auto& [binding, arena] : bound)
        {
            if (arena->mBuffer == VK_NULL_HANDLE)
                continue;
            buffers.push_back(VkDescriptorBufferInfo{ arena->mBuffer, 0, arena->mCapacity });
            writes.push_back(Vulkan::bufferWrite(set, binding, nullptr));
        }
        // The shader reads this run's length.
        const VkDeviceSize pointLights = std::max(
            own != nullptr ? own->mPointLightBytes : mPointLightBytes, VkDeviceSize{ sizeof(SceneUtil::PointLight) });
        // A view with its own lists reads the empty record.
        constexpr VkDeviceSize boundBytes = sizeof(SceneUtil::ClusterBound);
        const VkDeviceSize boundOffset = own != nullptr ? 0 : mBoundHead;
        const VkDeviceSize bounds = own != nullptr ? boundBytes : std::max(mClusterCount, 1u) * boundBytes;
        const std::array<std::tuple<std::uint32_t, const Arena*, VkDeviceSize, VkDeviceSize>, 16> lightBuffers{ {
            { Vulkan::Bindings::sLightMasks, &mLightMask, slice.mMaskOffset, slice.mMaskBytes },
            { Vulkan::Bindings::sLocalSlots, &mLocalSlot, 0, 0 },
            { Vulkan::Bindings::sClusters, &mCluster, 0, 0 },
            { Vulkan::Bindings::sPointLights, &pointLight, 0, pointLights },
            { Vulkan::Bindings::sLightGrid, &lightGrid, 0, 0 },
            { Vulkan::Bindings::sLightIndices, &lightIndex, 0, 0 },
            { Vulkan::Bindings::sLightCounter, &lightCounter, 0, 0 },
            { Vulkan::Bindings::sSlotGrid, &mSlotGrid, 0, 0 },
            { Vulkan::Bindings::sCapsuleGrid, &mCapsuleGrid, 0, 0 },
            { Vulkan::Bindings::sClusterBounds, &mClusterBound, boundOffset, bounds },
            { Vulkan::Bindings::sBoundWork, &mBoundWork, 0, 0 },
            { Vulkan::Bindings::sVoxelOccupancy, &mVoxelOccupancy, 0, 0 },
            { Vulkan::Bindings::sVoxelLight, &mVoxelLight, 0, 0 },
            { Vulkan::Bindings::sGiAlbedo, &mGiAlbedo, 0, 0 },
            { Vulkan::Bindings::sActorBounce, &mActorBounce, 0, 0 },
            { Vulkan::Bindings::sBouncePoints, &mBouncePoints, 0, 0 },
        } };
        for (const auto& [binding, arena, offset, bytes] : lightBuffers)
        {
            if (arena->mBuffer == VK_NULL_HANDLE)
                continue;
            buffers.push_back(
                VkDescriptorBufferInfo{ arena->mBuffer, offset, bytes != 0 ? bytes : arena->mCapacity - offset });
            writes.push_back(Vulkan::bufferWrite(set, binding, nullptr));
        }
        // Growth would move earlier infos.
        for (std::size_t i = 0; i < buffers.size(); ++i)
            writes[i].pBufferInfo = &buffers[i];

        // A casting view never reads its atlas.
        const bool peel = Clockwork::peeling(drawView) && mLocalCaster != VK_NULL_HANDLE;
        const bool reads = !Clockwork::castingView(drawView) && mLocalAtlas != VK_NULL_HANDLE;
        VkDescriptorImageInfo atlas{};
        atlas.sampler = mCascadeSampler;
        atlas.imageView = peel ? mLocalCaster : reads ? mLocalAtlas : mLocalPlaceholder.mView;
        atlas.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sLocalAtlas, &atlas));

        // The main view reads its bounce; others read dark.
        const VkDescriptorImageInfo indirect{ mPyramidSampler,
            drawView == 0 && mBounce.mImage != VK_NULL_HANDLE ? mBounce.mView : mWorldSoftPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sBounce, &indirect));
        // Only the main view's opaque depth made the shares.
        const VkDescriptorImageInfo shares{ mPyramidSampler,
            drawView == 0 && mWorldSoftBlur.mImage != VK_NULL_HANDLE ? mWorldSoftBlur.mView
                                                                     : mWorldSoftPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sWorldSoft, &shares));

        // Casting views and the setting off read placeholders.
        const bool cubeReads = mWorldWanted && !Clockwork::castingView(drawView) && mWorldAtlas != VK_NULL_HANDLE;
        const VkDescriptorImageInfo cubes{ mPyramidSampler, cubeReads ? mWorldAtlas : mLocalPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo fineCubes{ mPyramidSampler,
            cubeReads && mWorldFine != VK_NULL_HANDLE ? mWorldFine : mLocalPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo rooms{ mAmbientSampler,
            cubeReads && mWorldRoom.mImage != VK_NULL_HANDLE ? mWorldRoom.mView : mLocalPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo fineRooms{ mAmbientSampler,
            cubeReads && mWorldFineRoom.mImage != VK_NULL_HANDLE ? mWorldFineRoom.mView : mLocalPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo worldBounds{ mPyramidSampler,
            mWorldBounds.mImage != VK_NULL_HANDLE ? mWorldBounds.mView : mLocalPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        if (!view.has_value())
            writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sWorldBounds, &worldBounds));
        // A flip's first frame records with the previous pipelines.
        for (const auto& [binding, info] :
            { std::pair{ Vulkan::Bindings::sWorldAtlas, &cubes }, std::pair{ Vulkan::Bindings::sWorldFine, &fineCubes },
                std::pair{ Vulkan::Bindings::sWorldRoom, &rooms },
                std::pair{ Vulkan::Bindings::sWorldFineRoom, &fineRooms } })
            writes.push_back(Vulkan::imageWrite(set, binding, info));

        // The receiver reads blocker depth raw.
        VkDescriptorImageInfo stored{};
        stored.sampler = mPyramidSampler;
        stored.imageView = reads ? mLocalAtlas : mLocalPlaceholder.mView;
        stored.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sLocalDepth, &stored));

        // Only the compute sets feed the fill its noise.
        const VkDescriptorImageInfo fogNoise{ mFogNoiseSampler,
            mFogNoise.mImage != VK_NULL_HANDLE ? mFogNoise.mView : mFogPlaceholder.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        if (!view.has_value())
            writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sFogNoise, &fogNoise));

        const VkDescriptorImageInfo clouds{ mCloudSampler, mCloudCover.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sCloudCover, &clouds));

        // Only the main view's draws read the fog's light.
        VkDescriptorImageInfo fogLight{};
        if (view.has_value())
        {
            const bool lit = mFogLightWanted && drawView == 0 && mFogLight.mImage != VK_NULL_HANDLE;
            fogLight = { mSkySampler, lit ? mFogLight.mView : mFogPlaceholder.mView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sFogLightVolume, &fogLight));
        }

        // Only main view draws read the layer light, once driven.
        VkDescriptorImageInfo layerLight{};
        if (view.has_value())
        {
            const bool lit = drawView == 0 && mLayerLightRead && mLayerLightDriven && mLayersActive
                && mRunnable[StageLayerLight] && mLayerLight.mImage != VK_NULL_HANDLE;
            if (drawView == 0)
                mLayerLightPlanned = lit;
            layerLight = { mSkySampler, lit ? mLayerLight.mView : mFogPlaceholder.mView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sLayerLight, &layerLight));
        }

        // Only main view draws read the slot pass.
        const bool slotted = view.has_value() && drawView == 0 && mSlotShares.mImage != VK_NULL_HANDLE;
        const std::array slotInputs{
            VkDescriptorImageInfo{ mPyramidSampler, slotted ? mSlotShares.mView : mWorldSoftPlaceholder.mView,
                slotted ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            VkDescriptorImageInfo{ mPyramidSampler, slotted ? mSlotExtra.mView : mRipplePlaceholder.mView,
                slotted ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        };
        for (const auto& [binding, info] : { std::pair{ Vulkan::Bindings::sSlotShares, &slotInputs[0] },
                 std::pair{ Vulkan::Bindings::sSlotExtra, &slotInputs[1] } })
            writes.push_back(Vulkan::imageWrite(set, binding, info));

        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sFarMaps> far{};
        far[0] = { mFarDepth != VK_NULL_HANDLE ? mCascadeSampler : mShadowSampler,
            mFarDepth != VK_NULL_HANDLE ? mFarDepth : mShadowMap.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        far[1] = far[0];
        if (mFarDepth != VK_NULL_HANDLE && mFarPrevious != VK_NULL_HANDLE)
            far[1].imageView = mFarPrevious;
        writes.push_back(Vulkan::imageWrite(set, Vulkan::Bindings::sFarShadow, far.data(), Vulkan::Bindings::sFarMaps));

        // The soft sun receiver searches this depth.
        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sShadowCascades> cascades{};
        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sShadowCascades> blockers{};
        // A cascade's blocker pass reads its own casters first.
        const bool cascadeView = drawView >= Clockwork::sCascadeViewBase
            && drawView < Clockwork::sCascadeViewBase + Vulkan::Bindings::sShadowCascades;
        for (std::size_t cascade = 0; cascade < cascades.size(); ++cascade)
        {
            const std::size_t read = cascadeView ? drawView - Clockwork::sCascadeViewBase : cascade;
            cascades[cascade].sampler = mPyramidSampler;
            cascades[cascade].imageView
                = mCascadeDepth[read] != VK_NULL_HANDLE ? mCascadeDepth[read] : mShadowMap.mView;
            // The blocker pass also tests against these casters.
            cascades[cascade].imageLayout = cascadeView && mBlockerColour && mCascadeDepth[read] != VK_NULL_HANDLE
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            // Casting views never read the blockers.
            const bool blocked = !Clockwork::castingView(drawView) && mCascadeBlockers[cascade] != VK_NULL_HANDLE;
            blockers[cascade] = { mPyramidSampler, blocked ? mCascadeBlockers[cascade] : mShadowMap.mView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        }
        for (const auto& [binding, images] : { std::pair{ Vulkan::Bindings::sCascadeDepth, cascades.data() },
                 std::pair{ Vulkan::Bindings::sCascadeBlockers, blockers.data() } })
            writes.push_back(Vulkan::imageWrite(set, binding, images, static_cast<std::uint32_t>(cascades.size())));

        // Without a horizon, zero fades read as lit.
        constexpr VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        std::array<VkDescriptorImageInfo, 4> horizon{ {
            { mSkySampler, mFogPlaceholder.mView, read },
            { mSkySampler, mRipplePlaceholder.mView, read },
            { mSkySampler, mFogPlaceholder.mView, read },
            { mSkySampler, mRipplePlaceholder.mView, read },
        } };
        if (mHorizon.mAngles.mImage != VK_NULL_HANDLE)
        {
            horizon[0] = { mHorizon.mSampler, mHorizon.mAngles.mView, read };
            horizon[1] = { mHorizon.mSampler, mHorizon.mFades.mView, read };
            horizon[2] = { mHorizon.mSampler, mHorizon.mReaches.mView, read };
            horizon[3] = { mHorizon.mSampler, mHorizon.mGround.mView, read };
        }
        for (std::size_t index = 0; index < horizon.size(); ++index)
            writes.push_back(Vulkan::imageWrite(
                set, Vulkan::Bindings::sHorizonAngles + static_cast<std::uint32_t>(index), &horizon[index]));

        const std::array<std::pair<std::uint32_t, VkDeviceSize>, 3> blocks{ {
            { Vulkan::Bindings::sView, sViewOffset },
            { Vulkan::Bindings::sScene, sSceneOffset },
            { Vulkan::Bindings::sShadow, sShadowOffset },
        } };
        std::vector<VkDescriptorBufferInfo> uniforms;
        uniforms.reserve(blocks.size());
        for (const auto& [binding, offset] : blocks)
        {
            const VkDeviceSize range = binding == Vulkan::Bindings::sShadow ? sShadowBlockBytes : sWideBlockBytes;
            uniforms.push_back(VkDescriptorBufferInfo{ mUniform.mBuffer, uniformBase(drawView) + offset, range });
            writes.push_back(Vulkan::bufferWrite(set, binding, &uniforms.back(), VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        }

        vkUpdateDescriptorSets(device.handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        return set;
    }

    void GpuScene::Vk::uploadSlots(std::span<const SceneUtil::LocalShadowManager::SlotData> slots)
    {
        const std::size_t bytes = slots.size() * sizeof(SceneUtil::LocalShadowManager::SlotData);
        if (bytes == 0 || !grow(mLocalSlot, bytes))
            return;
        upload(mLocalSlot, 0, slots.data(), bytes);
    }

    void GpuScene::Vk::uploadLights(const std::vector<std::uint32_t>& masks, std::size_t reserve)
    {
        const std::size_t bytes = masks.size() * sizeof(std::uint32_t);
        if (grow(mLightMask, bytes + reserve * sizeof(std::uint32_t)))
            upload(mLightMask, 0, masks.data(), bytes);
        else
        {
            Log(Debug::Warning) << "GPU light buffers exceed the budget";
            mLightSlices.clear();
        }
    }

    void GpuScene::Vk::bindFrame()
    {
        if (!mSetStale)
            return;
        mSetStale = false;
        mComputeSet = writeFrameSet(mInstance, mSkinSource, "scene compute set", 0, std::nullopt);
        vkCmdBindDescriptorSets(mDevice.mRing->commands(), VK_PIPELINE_BIND_POINT_COMPUTE, mDevice.mLayouts->pipeline(),
            0, 1, &mComputeSet, 0, nullptr);
    }

    std::pair<std::uint32_t, std::uint32_t> GpuScene::Vk::dynamicRange(
        std::uint32_t view, Id bucket, DrawSource source) const
    {
        if (bucket >= mDynamicBuckets)
            return {};
        const std::size_t index = std::size_t{ view } * mDynamicBuckets + bucket;
        const auto& ranges = source == DrawSource::Mutable ? mMutableRanges : mDynamicRanges;
        if (index >= ranges.size())
            return {};
        return ranges[index];
    }

    std::uint32_t GpuScene::Vk::dynamicEffects(std::uint32_t view, Id bucket, DrawSource source) const
    {
        if (bucket >= mDynamicBuckets)
            return 0;
        const std::size_t index = std::size_t{ view } * mDynamicBuckets + bucket;
        const auto& effects = source == DrawSource::Mutable ? mMutableEffects : mDynamicEffects;
        return index < effects.size() ? effects[index] : 0;
    }

    std::uint64_t GpuScene::Vk::nextGeneration()
    {
        static std::atomic<std::uint64_t> generations{ 0 };
        return ++generations;
    }

    bool GpuScene::Vk::actorsOnly(std::uint32_t view, Id bucket, DrawSource source) const
    {
        if (bucket >= mDynamicBuckets)
            return false;
        const std::size_t index = std::size_t{ view } * mDynamicBuckets + bucket;
        const auto& world = source == DrawSource::Mutable ? mMutableWorld : mDynamicWorld;
        return index < world.size() && world[index] == 0 && dynamicRange(view, bucket, source).second != 0;
    }

    std::size_t GpuScene::Vk::reservedBytes() const
    {
        std::size_t result = mVertex.mCapacity + mSkinSource.mCapacity + mSkinGroup.mCapacity + mSkinRange.mCapacity
            + mSkinInfluence.mCapacity + mRigRecord.mCapacity + mRigBone.mCapacity + mActorTopology.mCapacity
            + mActorBounce.mCapacity + mIndex.mCapacity + mMaterial.mCapacity + mInstance.mCapacity
            + mOcclusion.mCapacity + mParticles.mCapacity + mParticleBounds.mCapacity + mParticleSteps.mCapacity
            + mParticleViews.mCapacity + mParticleBudget->mBytes.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < mMutableVertices.size(); ++i)
            result += mMutableVertices[i].mCapacity + mMutableIndices[i].mCapacity;
        for (const ParticleFeedback& feedback : mParticleFeedback)
            result += feedback.mReadback.mCapacity;
        return result;
    }

    VkDeviceSize GpuScene::Vk::uniformBase(std::size_t drawView) const
    {
        return sUniformBytes * (mSlotIndex * sDrawViews + drawView);
    }

    VkDeviceSize GpuScene::Vk::recordBase(std::size_t recordView) const
    {
        return VkDeviceSize{ mRecordCount } * Clockwork::sRecordBytes * (mSlotIndex * sRecordViews + recordView);
    }

    const Clockwork::BlockLayout& GpuScene::Vk::blocks(const Shader::SpirvProgram& program)
    {
        const auto found = mBlocks.find(&program);
        if (found != mBlocks.end())
            return found->second;
        return mBlocks.emplace(&program, Clockwork::blockLayout(program.mVertex, program.mFragment)).first->second;
    }

    bool GpuScene::Vk::reads(const Shader::SpirvProgram& program, std::uint32_t binding)
    {
        const auto [found, inserted] = mReads.try_emplace({ &program, binding }, false);
        if (inserted)
            found->second = Clockwork::readsBinding(program.mVertex, 2, binding)
                || Clockwork::readsBinding(program.mFragment, 2, binding);
        return found->second;
    }

    Clockwork::PipelineTable* GpuScene::pipelines() const
    {
        return mVk != nullptr ? mVk->mGraphics.get() : nullptr;
    }

    std::shared_ptr<const Shader::SpirvProgram> GpuScene::Vk::twin(GpuScene& scene, const osg::Program& program,
        bool depthOnly, bool distortion, bool plainAlpha, bool dither, FadePhase fade, std::uint16_t layer,
        bool waterSide, bool clip, bool pull)
    {
        const TwinKey key(&program, depthOnly, distortion, plainAlpha, dither, fade, layer | (pull ? sStreamVertex : 0),
            waterSide, clip);
        const auto found = mTwins.find(key);
        if (found != mTwins.end())
        {
            if (found->second == nullptr && Clockwork::CompileScope::rejected())
                Clockwork::CompileScope::require(program.getName());
            return found->second;
        }
        if (!Clockwork::CompileScope::allowed())
        {
            const auto request = scene.mShaderManager.describeSpirv(
                program, GpuScene::sMaterialMode, mDevice.mTarget, false, depthOnly, twinDefines(key));
            auto compiled = request ? scene.mShaderManager.findSpirvProgram(*request) : nullptr;
            if (compiled != nullptr)
                return mTwins.emplace(key, std::move(compiled)).first->second;
            if (pull)
                return nullptr;
            Clockwork::CompileScope::require(program.getName());
        }
        if (mPostTwins && mGraphics != nullptr)
            return postTwin(scene, program, key);
        // A posted compile of it ends in the shader manager.
        mTwinJobs.erase(key);
        return mTwins
            .emplace(key,
                scene.mShaderManager.getSpirvProgram(
                    program, GpuScene::sMaterialMode, mDevice.mTarget, false, depthOnly, twinDefines(key)))
            .first->second;
    }

    std::shared_ptr<const Shader::SpirvProgram> GpuScene::Vk::postTwin(
        GpuScene& scene, const osg::Program& program, const TwinKey& key)
    {
        Clockwork::CompileScope::require("scene translation");
        std::shared_ptr<TwinJob>& job = mTwinJobs[key];
        if (job != nullptr)
        {
            std::unique_lock<std::mutex> lock(job->mMutex);
            if (job->mDone && job->mGeneration == scene.mShaderManager.getDefineGeneration())
            {
                if (job->mError != nullptr)
                    Clockwork::rethrowPreparation(job->mError);
                std::shared_ptr<const Shader::SpirvProgram> done = std::move(job->mProgram);
                lock.unlock();
                mTwinJobs.erase(key);
                return mTwins.emplace(key, std::move(done)).first->second;
            }
            // Older defines compiled it; compile it again.
            if (job->mDone)
            {
                lock.unlock();
                job = nullptr;
            }
        }
        if (job == nullptr)
        {
            job = std::make_shared<TwinJob>();
            mGraphics->post(
                [job, held = osg::ref_ptr<const osg::Program>(&program), &shaders = scene.mShaderManager,
                    mode = GpuScene::sMaterialMode, target = mDevice.mTarget, depthOnly = std::get<1>(key),
                    defines = twinDefines(key)] {
                    const std::uint64_t generation = shaders.getDefineGeneration();
                    std::shared_ptr<const Shader::SpirvProgram> compiled;
                    std::exception_ptr error;
                    try
                    {
                        compiled = shaders.getSpirvProgram(*held, mode, target, false, depthOnly, defines);
                        if (compiled == nullptr)
                        {
                            Log(Debug::Error) << "A required scene shader did not compile";
                            throw Clockwork::PreparationError{};
                        }
                    }
                    catch (...)
                    {
                        error = std::current_exception();
                    }
                    const std::lock_guard<std::mutex> lock(job->mMutex);
                    job->mProgram = std::move(compiled);
                    job->mError = std::move(error);
                    job->mGeneration = generation;
                    job->mDone = true;
                },
                true);
        }
        ++mTwinWaits;
        return nullptr;
    }

    void GpuScene::postTwins(bool post)
    {
        if (mVk != nullptr)
            mVk->mPostTwins = post;
    }

    std::size_t GpuScene::takeTwinWaits()
    {
        return mVk != nullptr ? std::exchange(mVk->mTwinWaits, 0) : 0;
    }

    bool GpuScene::readsUvSets(const osg::Program& program)
    {
        const auto source = mShaderManager.describeProgram(program);
        return source.has_value() && Shader::ShaderManager::readsUvSets(source->mDefines);
    }

    Shader::ShaderManager::DefineMap GpuScene::Vk::twinDefines(const TwinKey& key)
    {
        Shader::ShaderManager::DefineMap state;
        if ((std::get<6>(key) & sStreamVertex) != 0)
            state["OPENMW_PULL_VERTEX"] = "1";
        if (!std::get<8>(key))
            state["OPENMW_NO_CLIP"] = "1";
        // Classic sets it on the distortion bin's state.
        if (std::get<2>(key))
            state["DISTORTION"] = "1";
        if (std::get<3>(key))
            state["alphaToCoverage"] = "0";
        if (std::get<4>(key))
            state["ditherFade"] = "1";
        if (std::get<5>(key) != FadePhase::None)
            state["fadeBlend"] = "1";
        if (std::get<5>(key) == FadePhase::Layer)
            state["FORCE_OPAQUE"] = "1";
        if (std::get<5>(key) == FadePhase::Cover)
            state["fadeCover"] = "1";
        if ((std::get<6>(key) & sLayerDemote) != 0)
            state["layerDemote"] = "1";
        // The blend kind, then the depth-tested coverage bit.
        if (const std::uint16_t layer = std::get<6>(key) & ~(sLayerDemote | sStreamVertex); (layer & sLayerFront) != 0)
        {
            state["layerFront"] = std::to_string(layer & 7);
            if ((layer & 256) != 0)
                state["layerCoverage"] = "1";
        }
        else if (layer != 0)
        {
            state["orderIndependent"] = std::to_string(layer & 7);
            state["layerCoverage"] = (layer & 256) != 0 ? "1" : ((layer & 64) != 0 ? "2" : "0");
            state["layerDepth"] = (layer & 8) != 0 ? "1" : "0";
            state["layerInterlock"] = (layer & 128) != 0 ? "1" : "0";
        }
        if (std::get<7>(key))
        {
            state["waterSide"] = "1";
            if (std::get<1>(key))
                state["depthAlpha"] = "1";
        }
        return state;
    }

    void GpuScene::Vk::bindDraw(VkDeviceSize record, const Clockwork::DrawPass& pass, bool transparent, bool recordOnly)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const std::size_t drawView = Clockwork::drawView(pass);
        // Pushed descriptors keep the bindings this push leaves out.
        if (recordOnly && mBucket.mBuffer != VK_NULL_HANDLE && mDevice.mLayouts->pushed())
        {
            constexpr std::uint32_t count = Vulkan::Bindings::sLastBlock - Vulkan::Bindings::sBlockVertex + 1;
            std::array<VkDescriptorBufferInfo, count> buffers{};
            std::array<VkWriteDescriptorSet, count> writes{};
            for (std::uint32_t index = 0; index < count; ++index)
            {
                buffers[index] = VkDescriptorBufferInfo{ mBucket.mBuffer,
                    record + VkDeviceSize{ index } * Clockwork::sBlockStride, Clockwork::sBlockStride };
                writes[index] = Vulkan::bufferWrite(VK_NULL_HANDLE, Vulkan::Bindings::sBlockVertex + index,
                    &buffers[index], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
            }
            mDevice.mLayouts->push(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, 2, count, writes.data());
            return;
        }

        VkDescriptorImageInfo image{};
        image.sampler = mPyramidSampler;
        image.imageView = mPyramid.mView;
        image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo shadow{};
        shadow.sampler = mShadowSampler;
        shadow.imageView = mShadowMap.mView;
        shadow.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        std::array<VkDescriptorImageInfo, Vulkan::Bindings::sShadowCascades> cascades{};
        for (std::size_t cascade = 0; cascade < cascades.size(); ++cascade)
        {
            cascades[cascade] = shadow;
            if (pass.mShadows[cascade].mImage == VK_NULL_HANDLE)
                continue;
            cascades[cascade].sampler = mCascadeSampler;
            cascades[cascade].imageView = pass.mShadows[cascade].mImage;
        }

        VkDescriptorImageInfo sky = image;
        if (mSkyView != VK_NULL_HANDLE)
        {
            sky.sampler = mSkySampler;
            sky.imageView = mSkyView;
        }

        VkDescriptorImageInfo opaqueDepth = image;
        if (pass.mOpaqueDepth != VK_NULL_HANDLE)
        {
            opaqueDepth.imageView = pass.mOpaqueDepth;
            opaqueDepth.imageLayout = pass.mOpaqueDepthLayout;
        }

        VkDescriptorImageInfo opaqueColour = image;
        if (pass.mOpaqueColour != VK_NULL_HANDLE)
        {
            opaqueColour.sampler = mSkySampler;
            opaqueColour.imageView = pass.mOpaqueColour;
        }

        VkDescriptorImageInfo reflection = image;
        if (pass.mReflectionMap != VK_NULL_HANDLE)
        {
            reflection.sampler = mSkySampler;
            reflection.imageView = pass.mReflectionMap;
        }

        VkDescriptorImageInfo orthoDepth{};
        orthoDepth.sampler = mOrthoSampler;
        orthoDepth.imageView = mPyramid.mView;
        orthoDepth.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (pass.mOrthoDepth != VK_NULL_HANDLE)
        {
            orthoDepth.imageView = pass.mOrthoDepth;
            orthoDepth.imageLayout = pass.mOrthoDepthLayout;
        }

        // Only the main opaque pass reads it; others read white.
        const bool readsAmbient = mAmbientWanted && mAmbientReady && !transparent && Clockwork::drawView(pass) == 0
            && pass.mPhase != Clockwork::DrawPhase::FirstPerson;
        const VkDescriptorImageInfo ambient{ mAmbientSampler, readsAmbient ? mAmbientBlur.mView : mAmbientWhite.mView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

        // The main view's passes read it, arms included.
        const bool readsFog = mFogWanted && mFogReady && !pass.mSkyOnly && Clockwork::drawView(pass) == 0;
        VkDescriptorImageInfo fog{};
        fog.sampler = mSkySampler;
        fog.imageView = readsFog ? mFogVolume.mView : mFogPlaceholder.mView;
        fog.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo ripple{};
        ripple.sampler = mRippleSampler;
        ripple.imageView = mRipplePlaceholder.mView;
        ripple.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (mRipples[0].mImage != VK_NULL_HANDLE)
        {
            ripple.imageView = mRipples[0].mView;
            ripple.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }

        std::vector<VkWriteDescriptorSet> writes;
        writes.reserve(Vulkan::Bindings::sLastPassSlot + 1);
        for (std::uint32_t binding = 0; binding <= Vulkan::Bindings::sPassDepthPyramid; ++binding)
        {
            VkWriteDescriptorSet write = Vulkan::imageWrite(VK_NULL_HANDLE, binding, nullptr);
            if (binding == Vulkan::Bindings::sPassSky)
                write.pImageInfo = &sky;
            else if (binding == Vulkan::Bindings::sPassOpaqueDepth)
                write.pImageInfo = &opaqueDepth;
            else if (binding == Vulkan::Bindings::sPassOpaqueColor)
                write.pImageInfo = &opaqueColour;
            else if (binding == Vulkan::Bindings::sPassReflection)
                write.pImageInfo = &reflection;
            else if (binding == Vulkan::Bindings::sPassOrthoDepth)
                write.pImageInfo = &orthoDepth;
            else
                write.pImageInfo = &image;
            writes.push_back(write);
        }
        for (std::uint32_t binding = Vulkan::Bindings::sFirstShadowMap; binding <= Vulkan::Bindings::sLastShadowMap;
             ++binding)
        {
            const std::size_t cascade = binding - Vulkan::Bindings::sFirstShadowMap;
            writes.push_back(
                Vulkan::imageWrite(VK_NULL_HANDLE, binding, cascade < cascades.size() ? &cascades[cascade] : &shadow));
        }
        // Pipelines from before a flip may still read it.
        writes.push_back(Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassAmbient, &ambient));
        writes.push_back(Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassFog, &fog));
        writes.push_back(Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassRipple, &ripple));

        std::vector<VkDescriptorBufferInfo> buffers;
        buffers.reserve(Vulkan::Bindings::sLastBlock - Vulkan::Bindings::sFirstBlock + 1);
        for (std::uint32_t binding = Vulkan::Bindings::sFirstBlock; binding <= Vulkan::Bindings::sLastBlock; ++binding)
        {
            if (binding >= Vulkan::Bindings::sBlockVertex && mBucket.mBuffer != VK_NULL_HANDLE)
            {
                const VkDeviceSize block
                    = VkDeviceSize{ binding - Vulkan::Bindings::sBlockVertex } * Clockwork::sBlockStride;
                buffers.push_back(VkDescriptorBufferInfo{ mBucket.mBuffer, record + block, Clockwork::sBlockStride });
            }
            else
            {
                VkDeviceSize offset = sZeroOffset;
                VkDeviceSize bytes = sZeroBytes;
                if (binding == Vulkan::Bindings::sBlockSun)
                    offset = sSunOffset;
                else if (binding == Vulkan::Bindings::sBlockFog)
                    offset = sFogOffset;
                else if (binding == Vulkan::Bindings::sBlockCluster)
                    offset = sClusterOffset;
                if (offset != sZeroOffset)
                    bytes = offset == sSunOffset ? sWideBlockBytes : sBlockBytes;
                buffers.push_back(VkDescriptorBufferInfo{ mUniform.mBuffer, uniformBase(drawView) + offset, bytes });
            }
            writes.push_back(
                Vulkan::bufferWrite(VK_NULL_HANDLE, binding, &buffers.back(), VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        }

        mDevice.mLayouts->bindPass(*mDevice.mRing, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, writes);
    }

    bool GpuScene::Vk::dispatch(
        Stage stage, const void* params, std::size_t bytes, std::uint32_t x, std::uint32_t y, std::uint32_t z)
    {
        if (!mRunnable[stage] || x == 0 || y == 0 || z == 0)
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipelines[stage]);
        if (bytes != 0)
            vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(),
                VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                static_cast<std::uint32_t>(bytes), params);
        vkCmdDispatch(commands, x, y, z);
        return true;
    }

    GpuScene::Vk::SlotKey GpuScene::Vk::slotKey(const osg::Texture& texture, const osg::Sampler& sampler) const
    {
        const osg::Image* const image = texture.getImage(0);
        const auto found = mImageKeys.find(std::make_pair(image, &sampler));
        // A texture given another image keeps its own slot.
        if (image == nullptr || found == mImageKeys.end() || found->second.first->getImage(0) != image)
            return SlotKey(&texture, &sampler);
        return found->second;
    }

    bool GpuScene::Vk::dispatchIndirect(Stage stage, const void* params, std::size_t bytes, const Arena& groups)
    {
        if (!mRunnable[stage] || groups.mBuffer == VK_NULL_HANDLE)
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipelines[stage]);
        vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(),
            VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
            static_cast<std::uint32_t>(bytes), params);
        vkCmdDispatchIndirect(commands, groups.mBuffer, 0);
        return true;
    }

    GpuScene::Vk::Slot& GpuScene::Vk::acquire(
        const SlotKey& key, const std::shared_ptr<Terrain::CompositeMap>& composite)
    {
        auto [found, inserted] = mSlots.try_emplace(key);
        Slot& slot = found->second;
        if (!inserted)
            return slot;

        const osg::Texture& texture = *key.first;
        const auto address = [](osg::Texture::WrapMode mode) {
            switch (mode)
            {
                case osg::Texture::CLAMP:
                case osg::Texture::CLAMP_TO_EDGE:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case osg::Texture::CLAMP_TO_BORDER:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                case osg::Texture::MIRROR:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                default:
                    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            }
        };
        const osg::Sampler& sampler = *key.second;
        Vulkan::ImageOptions options;
        options.mStaging = true;
        options.mSampler.mWrapS = address(sampler.getWrap(osg::Texture::WRAP_S));
        options.mSampler.mWrapT = address(sampler.getWrap(osg::Texture::WRAP_T));
        options.mSampler.mMagFilter = sampler.getFilter(osg::Texture::MAG_FILTER) == osg::Texture::NEAREST
            ? VK_FILTER_NEAREST
            : VK_FILTER_LINEAR;
        const osg::Texture::FilterMode minimum = sampler.getFilter(osg::Texture::MIN_FILTER);
        options.mSampler.mMinFilter = minimum == osg::Texture::NEAREST
                || minimum == osg::Texture::NEAREST_MIPMAP_NEAREST || minimum == osg::Texture::NEAREST_MIPMAP_LINEAR
            ? VK_FILTER_NEAREST
            : VK_FILTER_LINEAR;
        options.mSampler.mMipmaps = minimum == osg::Texture::NEAREST_MIPMAP_NEAREST
                || minimum == osg::Texture::LINEAR_MIPMAP_NEAREST || minimum == osg::Texture::NEAREST
                || minimum == osg::Texture::LINEAR
            ? VK_SAMPLER_MIPMAP_MODE_NEAREST
            : VK_SAMPLER_MIPMAP_MODE_LINEAR;
        // GL samples only level zero for these.
        if (minimum == osg::Texture::NEAREST || minimum == osg::Texture::LINEAR)
            options.mSampler.mMaxLod = 0.25f;
        options.mSampler.mAnisotropy
            = std::clamp(sampler.getMaxAnisotropy(), 1.f, mDevice.mDevice->caps().mMaxAnisotropy);
        const osg::Image* const image = texture.getImage(0);
        if (image == nullptr)
        {
            if (composite != nullptr && composite->mTexture == &texture)
            {
                slot.mHandle
                    = mDevice.mImages->renderTarget(static_cast<std::uint32_t>(composite->mTexture->getTextureWidth()),
                        static_cast<std::uint32_t>(composite->mTexture->getTextureHeight()), options.mSampler);
                mComposites.push_back(PendingComposite{ composite, key, slot.mHandle.mImage });
                return slot;
            }
            Log(Debug::Warning) << "GPU texture has no image: " << texture.getName();
            return slot;
        }
        slot.mHandle = mDevice.mImages->upload(*image, options);
        if (mImageKeys.try_emplace(std::make_pair(image, &sampler), key).second)
            slot.mImage = image;
        return slot;
    }

    void GpuScene::Vk::dropSlot(const SlotKey& key)
    {
        const auto found = mSlots.find(key);
        if (found == mSlots.end() || found->second.mUsers == 0)
            return;
        if (--found->second.mUsers != 0)
            return;
        // Queued frames may still sample it.
        if (found->second.mHandle.mImage != VK_NULL_HANDLE)
            mDevice.mImages->release(found->second.mHandle, pending());
        if (found->second.mImage != nullptr)
            mImageKeys.erase(std::make_pair(found->second.mImage, key.second.get()));
        mSlots.erase(found);
        ++mEvictions;
    }

    void GpuScene::Vk::setMaterial(PendingMaterial& material)
    {
        if (material.mIndex >= mMaterialSlots.size())
            mMaterialSlots.resize(material.mIndex + 1);
        auto& previous = mMaterialSlots[material.mIndex];
        std::array<std::optional<SlotKey>, sSlotCount> next;
        const auto holds = [](const std::array<std::optional<SlotKey>, sSlotCount>& keys, const SlotKey& key) {
            return std::any_of(keys.begin(), keys.end(),
                [&](const std::optional<SlotKey>& item) { return item.has_value() && *item == key; });
        };
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            if (material.mTextures[i] == nullptr || material.mSamplers[i] == nullptr)
            {
                material.mRecord.mMaps[i] = 0;
                continue;
            }
            const SlotKey key = slotKey(*material.mTextures[i], *material.mSamplers[i]);
            std::shared_ptr<Terrain::CompositeMap> composite = material.mComposite;
            if (composite != nullptr && composite->mTexture != material.mTextures[i])
                composite = nullptr;
            Slot& slot = acquire(key, composite);
            material.mRecord.mMaps[i] = slot.mHandle.mImage != VK_NULL_HANDLE ? slot.mHandle.mSlot + 1 : 0;
            next[i] = key;
            const bool duplicate = std::any_of(next.begin(), next.begin() + i,
                [&](const std::optional<SlotKey>& item) { return item.has_value() && *item == key; });
            if (!duplicate && !holds(previous, key))
                ++slot.mUsers;
        }
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            if (!previous[i].has_value() || holds(next, *previous[i]))
                continue;
            const bool duplicate = std::any_of(previous.begin(), previous.begin() + i,
                [&](const std::optional<SlotKey>& item) { return item.has_value() && *item == *previous[i]; });
            if (!duplicate)
                dropSlot(*previous[i]);
        }
        previous = std::move(next);
    }

    void GpuScene::Vk::retireMaterial(PendingRetire&& retired)
    {
        const Id material = retired.mMaterial.mIndex;
        if (retired.mFinal && material < mMaterialSlots.size())
        {
            auto& keys = mMaterialSlots[material];
            for (unsigned int i = 0; i < sSlotCount; ++i)
            {
                if (!keys[i].has_value())
                    continue;
                const bool duplicate = std::any_of(keys.begin(), keys.begin() + i,
                    [&](const std::optional<SlotKey>& item) { return item.has_value() && *item == *keys[i]; });
                if (!duplicate)
                    dropSlot(*keys[i]);
            }
            keys = {};
        }
        mRetired.push_back(Retired{ pending(), std::move(retired) });
    }

    void GpuScene::Vk::pollRetired(GpuScene& scene)
    {
        const std::uint64_t completed = mDevice.mRing->completed();
        std::vector<Retired> released;
        std::erase_if(mRetired, [&](Retired& retired) {
            if (retired.mValue > completed)
                return false;
            released.push_back(std::move(retired));
            return true;
        });
        if (!released.empty())
        {
            const std::lock_guard<std::mutex> lock(scene.mMutex);
            for (const Retired& retired : released)
            {
                scene.mTextures->release(retired.mItem);
                // No frame or texture names the id any more.
                if (retired.mItem.mFinal && retired.mItem.mMaterial.mIndex != sInvalid)
                    scene.mFreeMaterials.push_back(retired.mItem.mMaterial.mIndex);
            }
        }
        // Composite map trees cost tens of milliseconds per batch.
        for (Retired& retired : released)
            mReleases.push(std::move(retired.mItem));
        mReleases.drain();
    }

    bool GpuScene::Vk::growReadback(Vulkan::BufferHandle& read, VkDeviceSize bytes, std::string_view name)
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::retireBuffer(*mDevice.mRing, device.allocator(), read, pending());
        const Vulkan::BufferOptions options{
            .mBytes = bytes, .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .mHost = Vulkan::HostAccess::Random
        };
        return Vulkan::createBuffer(device, options, name, read) == VK_SUCCESS;
    }

    void GpuScene::Vk::copyCounts(std::uint32_t views)
    {
        Readback& readback = mReadback[mSlotIndex];
        const VkDeviceSize counted = VkDeviceSize{ views } * mBatchCount * sizeof(std::uint32_t);
        const bool occluded = mOcclusionOffset != 0;
        const VkDeviceSize bytes = counted + (occluded ? sOcclusionWords * sizeof(std::uint32_t) : 0);
        if (counted == 0 || mCount.mBuffer == VK_NULL_HANDLE)
            return;
        if (readback.mBytes < bytes
            && !growReadback(readback, bytes, std::format("gpu counts readback {}", mSlotIndex)))
            return;

        const std::array regions{ Vulkan::bufferCopy(0, 0, counted),
            Vulkan::bufferCopy(VkDeviceSize{ mOcclusionOffset } * sizeof(std::uint32_t), counted,
                sOcclusionWords * sizeof(std::uint32_t)) };
        mDevice.mDevice->commands().copyBuffer(mDevice.mRing->commands(), mCount.mBuffer, readback.mBuffer,
            std::span<const VkBufferCopy2>(regions).first(occluded ? 2 : 1));
        readback.mViews = views;
        readback.mBatches = mBatchCount;
        readback.mPending = true;
        readback.mOccluded = occluded;
    }

    void GpuScene::Vk::copyPyramid()
    {
        PyramidRead& read = mPyramidRead;
        read.mPending = false;
        if (mPyramid.mImage == VK_NULL_HANDLE || mPyramid.mLevels == 0)
            return;
        std::array<VkBufferImageCopy2, sPyramidLevels> regions{};
        VkDeviceSize bytes = 0;
        std::uint32_t width = mPyramid.mWidth;
        std::uint32_t height = mPyramid.mHeight;
        for (std::uint32_t level = 0; level < mPyramid.mLevels; ++level)
        {
            regions[level]
                = Vulkan::bufferImageCopy(bytes, { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 }, {}, { width, height, 1 });
            bytes += VkDeviceSize{ width } * height * sizeof(float);
            width = std::max(width / 2, 1u);
            height = std::max(height / 2, 1u);
        }

        if (read.mBytes < bytes && !growReadback(read, bytes, "gpu pyramid readback"))
            return;

        const VkCommandBuffer commands = mDevice.mRing->commands();
        const std::array before{ makeImageBarrier(mPyramid.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT) };
        mDevice.mDevice->commands().barrier(commands, before);

        mDevice.mDevice->commands().copyImageToBuffer(commands, mPyramid.mImage, VK_IMAGE_LAYOUT_GENERAL, read.mBuffer,
            std::span<const VkBufferImageCopy2>(regions).first(mPyramid.mLevels));
        read.mWidth = mPyramid.mWidth;
        read.mHeight = mPyramid.mHeight;
        read.mLevels = mPyramid.mLevels;
        read.mPending = true;
    }

    bool GpuScene::Vk::cullReasons(
        const void* params, std::size_t bytes, std::uint32_t instances, std::uint32_t groups, std::uint32_t views)
    {
        if (mCaptureOffset == 0 || instances == 0 || mReasonPipeline == VK_NULL_HANDLE)
            return false;
        // A capture reasons every view, a trace the main view.
        if (!mTablesFrame && !(mTracing && mTally.mMainView == 0))
            return false;
        if (mTablesFrame)
        {
            const auto* const words = static_cast<const std::byte*>(params);
            mCullStaged.mParams.assign(words, words + bytes);
        }
        const VkCommandBuffer commands = mDevice.mRing->commands();
        mDevice.mRing->beginTimestamp("gpu.cull.reasons");
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mReasonPipeline);
        vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(),
            VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
            static_cast<std::uint32_t>(bytes), params);
        vkCmdDispatch(commands, groups, 1, 1);
        mDevice.mRing->endTimestamp();
        barrier();
        return true;
    }

    void GpuScene::Vk::copyReasons(std::uint32_t instances, std::uint32_t views)
    {
        if (mTablesFrame)
            copyCapture(instances, views);
        if (mTracing && mTally.mMainView == 0)
            copyTrace(instances);
    }

    void GpuScene::Vk::copyTrace(std::uint32_t instances)
    {
        TraceRead& read = mTraceReads[mSlotIndex];
        read.mPending = false;
        const VkDeviceSize bytes = VkDeviceSize{ instances } * sizeof(std::uint32_t);
        if (bytes == 0 || mCount.mBuffer == VK_NULL_HANDLE)
            return;
        if (read.mBytes < bytes && !growReadback(read, bytes, std::format("gpu trace readback {}", mSlotIndex)))
            return;

        // The main view is region zero.
        mDevice.mDevice->commands().copyBuffer(mDevice.mRing->commands(), mCount.mBuffer, read.mBuffer,
            Vulkan::bufferCopy(
                (VkDeviceSize{ mCaptureOffset } + VkDeviceSize{ instances } * sCaptureRowWords) * sizeof(std::uint32_t),
                0, bytes));
        read.mInstances = instances;
        read.mFrame = mTracedFrame;
        read.mPending = true;
    }

    void GpuScene::Vk::copyCapture(std::uint32_t instances, std::uint32_t views)
    {
        CaptureRead& read = mCaptureRead;
        read.mPending = false;
        const VkDeviceSize rows = VkDeviceSize{ instances } * (sCaptureRowWords + views) * sizeof(std::uint32_t);
        const std::uint32_t staticCommands = mSeedCommand + mCommandCount;
        const VkDeviceSize commandBytes = VkDeviceSize{ staticCommands } * sizeof(GpuCommand);
        // Replay reads the records the cull read.
        std::array<std::pair<const Arena*, VkDeviceSize>, 3> inputs{ {
            { &mInstance, VkDeviceSize{ instances } * sizeof(GpuInstance) },
            { &mOcclusion, VkDeviceSize{ instances } * sizeof(GpuOcclusion) },
            { &mBatch, VkDeviceSize{ mBatchCount } * sizeof(GpuBatch) },
        } };
        read.mInputs = std::all_of(inputs.begin(), inputs.end(), [](const auto& input) {
            return input.first->mBuffer != VK_NULL_HANDLE && input.first->mCapacity >= input.second;
        });
        VkDeviceSize bytes = rows + commandBytes;
        for (auto& [arena, size] : inputs)
            bytes += read.mInputs ? size : (size = 0);
        if (rows == 0 || mCount.mBuffer == VK_NULL_HANDLE || mCommand.mBuffer == VK_NULL_HANDLE)
            return;
        if (read.mBytes < bytes && !growReadback(read, bytes, "gpu tables readback"))
            return;

        const Vulkan::Commands& dispatch = mDevice.mDevice->commands();
        const VkCommandBuffer commands = mDevice.mRing->commands();
        dispatch.copyBuffer(commands, mCount.mBuffer, read.mBuffer,
            Vulkan::bufferCopy(VkDeviceSize{ mCaptureOffset } * sizeof(std::uint32_t), 0, rows));
        dispatch.copyBuffer(commands, mCommand.mBuffer, read.mBuffer, Vulkan::bufferCopy(0, rows, commandBytes));
        VkDeviceSize offset = rows + commandBytes;
        for (const auto& [arena, size] : inputs)
        {
            if (size != 0)
                dispatch.copyBuffer(commands, arena->mBuffer, read.mBuffer, Vulkan::bufferCopy(0, offset, size));
            offset += size;
        }
        read.mInstances = instances;
        read.mViews = views;
        read.mCommands = staticCommands;
        read.mBatches = mBatchCount;
        read.mPending = true;
        mDrawStaged.mStride = mCommandCount;
        mDrawStaged.mSplitCommand = mSplitCommand;
        mDrawStaged.mSeedCommand = mSeedCommand;
        mDrawStaged.mSeedView = mSeed.mView;
        mDrawStaged.mSeeded = mSeed.mSeeded;
    }

    void GpuScene::Vk::stageDraws(const std::vector<std::vector<DynamicInstance>>& dynamics,
        const std::vector<GpuInstance>& instances, std::span<const std::byte> commands,
        const std::vector<std::vector<OrderedItem>>& ordered)
    {
        static_assert(sizeof(DrawCapture::CommandWords) == sizeof(GpuCommand));
        const std::size_t total = commands.size() / sizeof(GpuCommand);
        DrawCapture& staged = mDrawStaged;
        staged.mInputs.assign(dynamics.size(), {});
        staged.mCommands.assign(dynamics.size(), {});
        staged.mInstances = instances;
        std::uint32_t firstCommand = 0;
        for (std::size_t view = 0; view < dynamics.size(); ++view)
        {
            for (const DynamicInstance& instance : dynamics[view])
                staged.mInputs[view].push_back(
                    DrawCapture::Input{ instance.mGeometry != nullptr ? instance.mGeometry->getName() : std::string(),
                        instance.mCenter, instance.mRadius, instance.mFade, instance.mMesh, instance.mBucket,
                        instance.mMaterial, instance.mGeneration, instance.mFadeGroup, instance.mPose.mCount,
                        instance.mKind, instance.mProducer });
            const std::uint32_t count = view < mDynamicViews.size() ? mDynamicViews[view].second : 0;
            std::vector<DrawCapture::Command>& listed = staged.mCommands[view];
            for (std::uint32_t command = firstCommand; command < firstCommand + count && command < total; ++command)
            {
                DrawCapture::Command& entry = listed.emplace_back();
                std::memcpy(entry.mCommand.data(), commands.data() + command * sizeof(GpuCommand), sizeof(GpuCommand));
            }
            // Ranges and ordered items name each command's bucket.
            for (Id bucket = 0; bucket < mDynamicBuckets; ++bucket)
                for (const DrawSource source : { DrawSource::Dynamic, DrawSource::Mutable })
                {
                    const auto [first, ranged] = dynamicRange(static_cast<std::uint32_t>(view), bucket, source);
                    for (std::uint32_t command = first; command < first + ranged; ++command)
                        if (command >= firstCommand && command - firstCommand < listed.size())
                        {
                            listed[command - firstCommand].mBucket = bucket;
                            listed[command - firstCommand].mSource = source;
                        }
                }
            if (view < ordered.size())
                for (const OrderedItem& item : ordered[view])
                    if (item.mSource != DrawSource::Static && item.mCommand >= firstCommand
                        && item.mCommand - firstCommand < listed.size())
                    {
                        DrawCapture::Command& entry = listed[item.mCommand - firstCommand];
                        entry.mBucket = item.mBucket;
                        entry.mSource = item.mSource;
                        entry.mOrdered = true;
                    }
            firstCommand += count;
        }
    }

    void GpuScene::wantPyramid()
    {
        mWantPyramid.store(true, std::memory_order_relaxed);
    }

    void GpuScene::wantTables()
    {
        if (mVk == nullptr)
            return;
        mVk->mWantLightTable = true;
        mWantTables.store(mVk->buildReasons(*this), std::memory_order_relaxed);
    }

    bool GpuScene::Vk::buildReasons(GpuScene& scene)
    {
        // The first capture or trace builds it.
        if (mReasonPipeline == VK_NULL_HANDLE && !mReasonFailed)
        {
            Shader::ShaderManager::DefineMap defines;
            defines["reverseZ"] = "1";
            defines["cullReason"] = "1";
            mReasonPipeline = buildCompute(scene, sCullPath, defines, "gpu cull reasons");
            mReasonFailed = mReasonPipeline == VK_NULL_HANDLE;
        }
        return mReasonPipeline != VK_NULL_HANDLE;
    }

    void GpuScene::traceVisibility(Diagnostics::TraceRecorder* recorder)
    {
        mTrace.store(recorder, std::memory_order_relaxed);
        // Waits for a record thread still using the recorder.
        const std::lock_guard lock(mTraceMutex);
    }

    void GpuScene::readTrace()
    {
        Vk::TraceRead& read = mVk->mTraceReads[mVk->mSlotIndex];
        if (!std::exchange(read.mPending, false))
            return;
        const std::lock_guard lock(mTraceMutex);
        Diagnostics::TraceRecorder* const recorder = mTrace.load(std::memory_order_relaxed);
        if (recorder == nullptr)
            return;
        std::vector<std::uint32_t> reasons = recorder->reasonBuffer();
        const auto* const words = static_cast<const std::uint32_t*>(read.mMapped);
        reasons.assign(words, words + read.mInstances);
        recorder->visibility(read.mFrame, std::move(reasons));
    }

    void GpuScene::readTables()
    {
        if (mVk == nullptr)
            return;
        Vk::CaptureRead& read = mVk->mCaptureRead;
        if (!read.mPending || read.mMapped == nullptr)
        {
            // Rows of an older capture would not match its image.
            const std::lock_guard<std::mutex> guard(mTableMutex);
            mTableInstances = 0;
            mTableViews = 0;
            mTableRows.clear();
            mTableReasons.clear();
            mVk->mDrawTable = {};
            mVk->mCullTable = {};
            return;
        }
        read.mPending = false;
        // Counts of the tables' frame, not an older slot.
        mVk->readCounts(mVk->mCounts);
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mVk->publishCounts(*this);
        }
        const std::size_t rows = std::size_t{ read.mInstances } * Vk::sCaptureRowWords;
        const std::size_t reasons = std::size_t{ read.mInstances } * read.mViews;
        const std::lock_guard<std::mutex> guard(mTableMutex);
        mTableInstances = read.mInstances;
        mTableViews = read.mViews;
        mTableRows.resize(rows);
        mTableReasons.resize(reasons);
        const auto* const source = static_cast<const std::uint32_t*>(read.mMapped);
        std::memcpy(mTableRows.data(), source, rows * sizeof(std::uint32_t));
        std::memcpy(mTableReasons.data(), source + rows, reasons * sizeof(std::uint32_t));
        Vk::DrawCapture& table = mVk->mDrawTable;
        table = std::move(mVk->mDrawStaged);
        mVk->mDrawStaged = {};
        table.mStatic.resize(read.mCommands);
        std::memcpy(table.mStatic.data(), source + rows + reasons, table.mStatic.size() * sizeof(GpuCommand));
        Vk::CullInputs& cull = mVk->mCullTable;
        cull = read.mInputs ? std::move(mVk->mCullStaged) : Vk::CullInputs();
        mVk->mCullStaged = {};
        if (!read.mInputs)
            return;
        const auto* next
            = reinterpret_cast<const std::byte*>(source + rows + reasons) + table.mStatic.size() * sizeof(GpuCommand);
        for (auto [target, size] : { std::pair{ &cull.mInstances, read.mInstances * sizeof(GpuInstance) },
                 std::pair{ &cull.mOcclusion, read.mInstances * sizeof(GpuOcclusion) },
                 std::pair{ &cull.mBatches, read.mBatches * sizeof(GpuBatch) } })
        {
            target->assign(next, next + size);
            next += size;
        }
    }

    void GpuScene::readPyramid()
    {
        if (mVk == nullptr)
            return;
        Vk::PyramidRead& read = mVk->mPyramidRead;
        if (!read.mPending || read.mMapped == nullptr)
        {
            const std::lock_guard<std::mutex> guard(mPyramidMutex);
            mPyramidLevels.clear();
            return;
        }
        read.mPending = false;
        const std::lock_guard<std::mutex> guard(mPyramidMutex);
        mPyramidLevels.clear();
        const auto* source = static_cast<const std::byte*>(read.mMapped);
        std::uint32_t width = read.mWidth;
        std::uint32_t height = read.mHeight;
        for (std::uint32_t level = 0; level < read.mLevels; ++level)
        {
            Clockwork::PyramidLevel& kept = mPyramidLevels.emplace_back();
            kept.mWidth = width;
            kept.mHeight = height;
            kept.mDepth.resize(std::size_t{ width } * height * sizeof(float));
            std::memcpy(kept.mDepth.data(), source, kept.mDepth.size());
            source += kept.mDepth.size();
            width = std::max(width / 2, 1u);
            height = std::max(height / 2, 1u);
        }
    }

    std::vector<Clockwork::PyramidLevel> GpuScene::takePyramid()
    {
        const std::lock_guard<std::mutex> guard(mPyramidMutex);
        return std::exchange(mPyramidLevels, {});
    }

    void GpuScene::wantSlotGrid()
    {
        if (mVk != nullptr)
            mVk->mWantSlotGrid.store(true, std::memory_order_relaxed);
    }

    void GpuScene::readSlotGrid()
    {
        if (mVk == nullptr)
            return;
        Vk::SlotGridRead& read = mVk->mSlotGridRead;
        const std::lock_guard<std::mutex> guard(mSlotGridMutex);
        mSlotGridWords.clear();
        if (!read.mPending || read.mMapped == nullptr)
            return;
        read.mPending = false;
        mSlotGridWords.resize(read.mWords);
        std::memcpy(mSlotGridWords.data(), read.mMapped, mSlotGridWords.size() * sizeof(std::uint32_t));
    }

    std::vector<std::uint32_t> GpuScene::slotGridWords() const
    {
        const std::lock_guard<std::mutex> guard(mSlotGridMutex);
        return mSlotGridWords;
    }

    void GpuScene::Vk::readCounts(std::vector<std::uint32_t>& counts)
    {
        Readback& readback = mReadback[mSlotIndex];
        mCountTally.mCounted = false;
        if (!readback.mPending || readback.mMapped == nullptr)
            return;
        readback.mPending = false;
        // The counts keep the copy's batch stride.
        mCountBatches = readback.mBatches;
        counts.resize(std::size_t{ readback.mViews } * readback.mBatches);
        std::memcpy(counts.data(), readback.mMapped, counts.size() * sizeof(std::uint32_t));
        std::swap(mCountTally, readback.mTally);
        mOccluded = {};
        mMainCounts.reset();
        if (!readback.mOccluded)
            return;
        std::array<std::uint32_t, sOcclusionWords> slots{};
        std::memcpy(slots.data(), static_cast<const std::uint32_t*>(readback.mMapped) + counts.size(), sizeof(slots));
        for (std::uint32_t kind = 0; kind < sOcclusionKinds; ++kind)
            for (std::uint32_t slot = 0; slot < sOcclusionSlots; ++slot)
                mOccluded[kind] += slots[kind * sOcclusionSlots + slot];
        // View zero is the main view.
        std::uint32_t drawn = 0;
        for (std::size_t batch = 0; batch < mCountBatches && batch < counts.size(); ++batch)
            drawn += counts[batch];
        OcclusionCounts& main = mMainCounts.emplace();
        main.mHidden = mOccluded[2];
        main.mDrawn = drawn;
        for (std::size_t cascade = 0; cascade < Vulkan::Bindings::sShadowCascades; ++cascade)
        {
            main.mCasters += mOccluded[3 + cascade];
            main.mCastersHidden += mOccluded[3 + Vulkan::Bindings::sShadowCascades + cascade];
        }
    }
}
